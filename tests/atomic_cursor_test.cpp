// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <vector>

#include "backend/drm/drm_cursor.h"
#include "backend/drm/drm_framebuffer.h"
#include "cursor/output_cursor_router.h"
#include "fake_drm_device.h"

using namespace cutefish;

TEST(AtomicCursor, UsesPremultipliedArgbAndTransparentPadding)
{
    cutefish::testing::FakeDrmDevice device;
    device.maxCursor = {8, 8};
    backend::AtomicDrmCursor cursor(&device);
    const std::array<uint8_t, 20> pixels {
        1, 2, 3, 4, 5, 6, 7, 8, 255, 255, 255, 255,
        9, 10, 11, 12, 13, 14, 15, 16
    };
    std::vector<uint8_t> uploaded;
    device.beforeUnmap = [&](const void *data) {
        const auto *bytes = static_cast<const uint8_t *>(data);
        uploaded.assign(bytes, bytes + 8 * 8 * 4);
    };

    auto plane = cursor.prepare({pixels.data(), {2, 2}, 12, {1, 1}}, {0, 0}, {100, 100});
    ASSERT_TRUE(plane);
    EXPECT_EQ(plane->sourceRect, base::Rect(0, 0, 8, 8));
    EXPECT_EQ(plane->displayRect, base::Rect(-1, -1, 8, 8));
    ASSERT_EQ(device.addFramebufferCalls.size(), 1u);
    EXPECT_EQ(device.addFramebufferCalls.front().format, uint32_t(DRM_FORMAT_ARGB8888));
    EXPECT_EQ(device.addFramebufferCalls.front().modifier, uint64_t(DRM_FORMAT_MOD_LINEAR));
    ASSERT_EQ(uploaded.size(), 8u * 8u * 4u);
    EXPECT_TRUE(std::equal(pixels.begin(), pixels.begin() + 8, uploaded.begin()));
    EXPECT_TRUE(std::equal(pixels.begin() + 12, pixels.end(), uploaded.begin() + 32));
    EXPECT_TRUE(std::all_of(uploaded.begin() + 8, uploaded.begin() + 32,
                            [](auto byte) { return byte == 0; }));
    EXPECT_TRUE(std::all_of(uploaded.begin() + 40, uploaded.end(),
                            [](auto byte) { return byte == 0; }));
    EXPECT_EQ(device.liveMappings, 0);
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    EXPECT_TRUE(device.commits.empty());
}

TEST(AtomicCursor, PositionAndHotspotChangesReuseExactlyTheSameFramebuffer)
{
    cutefish::testing::FakeDrmDevice device;
    backend::AtomicDrmCursor cursor(&device);
    const std::vector<uint8_t> pixels(24 * 24 * 4, 0xff);
    const render::CursorImage image {pixels.data(), {24, 24}, 24 * 4, {4, 5}};
    auto first = cursor.prepare(image, {10, 20}, {200, 200});
    ASSERT_TRUE(first);

    for (int x = 10; x < 100; ++x) {
        auto moved = cursor.prepare(image, {x, 20}, {200, 200});
        ASSERT_TRUE(moved);
        EXPECT_EQ(moved->framebuffer, first->framebuffer);
        EXPECT_EQ(moved->displayRect.topLeft(), base::Point(x - 4, 15));
    }
    auto hotspot = image;
    hotspot.hotspot = {7, 9};
    auto changed = cursor.prepare(hotspot, {10, 20}, {200, 200});
    ASSERT_TRUE(changed);
    EXPECT_EQ(changed->framebuffer, first->framebuffer);
    EXPECT_EQ(changed->displayRect.topLeft(), base::Point(3, 11));
    EXPECT_EQ(device.addFramebufferCalls.size(), 1u);
    EXPECT_EQ(device.liveDumbBuffers, 1);
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    EXPECT_TRUE(device.commits.empty());
}

TEST(AtomicCursor, ImmutableSnapshotMovesReuseThePreparedImageUntilCacheRetirement)
{
    cutefish::testing::FakeDrmDevice device;
    backend::AtomicDrmCursor cursor(&device);
    const auto makeImage = [](std::vector<uint8_t> bytes) {
        return std::make_shared<const render::CursorImageStorage>(
                render::CursorImageStorage{std::move(bytes), {1, 1}, {}});
    };
    const auto first = makeImage({1, 2, 3, 4});
    auto accepted = cursor.prepareSnapshot(first, {1, 2}, {100, 100});
    ASSERT_TRUE(accepted);
    for (int x = 2; x < 100; ++x) {
        const auto moved = cursor.prepareSnapshot(first, {x, 4}, {100, 100});
        ASSERT_TRUE(moved);
        EXPECT_EQ(moved->framebuffer, accepted->framebuffer);
        EXPECT_EQ(moved->displayRect.topLeft(), base::Point(x, 4));
    }
    EXPECT_FALSE(cursor.prepareSnapshot(first, {100, 4}, {100, 100}));
    EXPECT_EQ(device.cursorSizeQueries, 1u);
    EXPECT_EQ(device.addFramebufferCalls.size(), 1u);
    EXPECT_FALSE(cursor.prepareSnapshot(makeImage({1}), {2, 4}, {100, 100}));

    auto next = cursor.prepareSnapshot(makeImage({4, 3, 2, 1}), {1, 2}, {100, 100});
    ASSERT_TRUE(next);
    EXPECT_NE(next->framebuffer, accepted->framebuffer);
    EXPECT_EQ(device.cursorSizeQueries, 2u);
    cursor.clearCache();
    auto revalidated = cursor.prepareSnapshot(first, {3, 4}, {100, 100});
    ASSERT_TRUE(revalidated);
    EXPECT_NE(revalidated->framebuffer, accepted->framebuffer);
    EXPECT_EQ(device.cursorSizeQueries, 3u);
    EXPECT_EQ(device.liveFramebuffers.size(), 3u); // Native owners remain independent.
}

TEST(AtomicCursor, CacheReplacementCannotOverwriteOrDestroyAcceptedImages)
{
    cutefish::testing::FakeDrmDevice device;
    backend::AtomicDrmCursor cursor(&device);
    std::array<uint8_t, 4> pixels {1, 2, 3, 4};
    auto accepted = cursor.prepare({pixels.data(), {1, 1}, 4, {}}, {10, 20}, {100, 100});
    ASSERT_TRUE(accepted);
    const auto firstId = accepted->framebuffer->id();

    // A second shape is prepared while the old FB may still be scanning out.
    pixels[0] ^= 1;
    auto pending = cursor.prepare({pixels.data(), {1, 1}, 4, {}}, {10, 20}, {100, 100});
    ASSERT_TRUE(pending);
    EXPECT_NE(pending->framebuffer->id(), firstId);
    EXPECT_EQ(device.liveFramebuffers.size(), 2u);
    EXPECT_EQ(device.liveDumbBuffers, 2);
    EXPECT_NE(device.addFramebufferCalls[0].handles[0], device.addFramebufferCalls[1].handles[0]);

    cursor.clearCache(); // authority loss, replacement or retiring output
    EXPECT_EQ(device.liveFramebuffers.size(), 2u);
    accepted.reset(); // Only the exact old accepted owner retired.
    EXPECT_EQ(device.liveFramebuffers.size(), 1u);
    EXPECT_EQ(device.liveFramebuffers.front(), pending->framebuffer->id());
    pending.reset();
    EXPECT_TRUE(device.liveFramebuffers.empty());
    EXPECT_EQ(device.liveDumbBuffers, 0);
}

TEST(AtomicCursor, RejectedAllocationKeepsThePreviousImmutableOwner)
{
    cutefish::testing::FakeDrmDevice device;
    backend::AtomicDrmCursor cursor(&device);
    std::array<uint8_t, 4> first {1, 2, 3, 4}, replacement {5, 6, 7, 8};
    auto accepted = cursor.prepare({first.data(), {1, 1}, 4, {}}, {2, 3}, {100, 100});
    ASSERT_TRUE(accepted);

    device.addFramebufferFails = true;
    EXPECT_FALSE(cursor.prepare({replacement.data(), {1, 1}, 4, {}}, {2, 3}, {100, 100}));
    EXPECT_EQ(device.liveDumbBuffers, 1);
    EXPECT_EQ(device.liveFramebuffers.size(), 1u);

    auto moved = cursor.prepare({first.data(), {1, 1}, 4, {}}, {4, 5}, {100, 100});
    ASSERT_TRUE(moved);
    EXPECT_EQ(moved->framebuffer, accepted->framebuffer);
    EXPECT_EQ(device.addFramebufferCalls.size(), 2u);
}

TEST(AtomicCursor, RejectsMalformedOversizedAndWhollyOffscreenImages)
{
    cutefish::testing::FakeDrmDevice device;
    backend::AtomicDrmCursor cursor(&device);
    std::array<uint8_t, 16> pixels {};
    EXPECT_FALSE(cursor.prepare({pixels.data(), {100, 100}, 400, {}}, {1, 1}, {100, 100}));
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 4, {}}, {1, 1}, {100, 100}));
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 8, {-1, 0}}, {1, 1}, {100, 100}));
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 8, {0, 2}}, {1, 1}, {100, 100}));
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 8, {}}, {-3, 1}, {100, 100}));
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 8, {}},
                                 {std::numeric_limits<int>::min(), 1}, {100, 100}));
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 8, {}}, {1, 1}, {}));
    device.maxCursor = {};
    EXPECT_FALSE(cursor.prepare({pixels.data(), {2, 2}, 8, {}}, {1, 1}, {100, 100}));
    EXPECT_EQ(device.addFramebufferCalls.size(), 0u);
    EXPECT_EQ(device.liveDumbBuffers, 0);
}

namespace {

render::CursorSnapshot sharedEdgeCursor()
{
    auto image = std::make_shared<render::CursorImageStorage>();
    image->size = {6, 6};
    image->hotspot = {3, 2};
    image->pixels.resize(6 * 6 * 4, 0xff);
    return {image, {101, 50}, {98, 48, 6, 6}, 1.0};
}

render::OutputRenderContext outputAt(int x)
{
    return {"test", {x, 0, 100, 100}, {100, 100}, 1.0, 0, 0, {0, 0, 100, 100}};
}

} // namespace

TEST(AtomicCursorRouting, SplitImageCanIndependentlyUseNativeAndSoftwareOnAdjacentOutputs)
{
    const auto cursor = sharedEdgeCursor();
    const auto left = cursor::planOutputCursor(cursor, outputAt(0), true);
    const auto right = cursor::planOutputCursor(cursor, outputAt(100), true);
    EXPECT_EQ(left.disposition, cursor::CursorDisposition::PlaneCandidate);
    EXPECT_EQ(right.disposition, cursor::CursorDisposition::PlaneCandidate);
    EXPECT_EQ(left.nativeHotspot, base::Point(101, 50)); // hotspot is on the other output
    EXPECT_EQ(right.nativeHotspot, base::Point(1, 50));
    EXPECT_EQ(left.logicalDamage, base::Rect(98, 48, 2, 6));
    EXPECT_EQ(right.logicalDamage, base::Rect(100, 48, 4, 6));
    EXPECT_EQ(left.image, right.image);

    auto failed = right.softwareFallback(); // TEST_ONLY rejection affects only this output.
    EXPECT_EQ(failed.disposition, cursor::CursorDisposition::Software);
    EXPECT_EQ(cursor::cursorTransitionDamage(left, left), base::Rect());
    EXPECT_EQ(cursor::cursorTransitionDamage(right, failed), right.logicalDamage);
    EXPECT_EQ(cursor::cursorTransitionDamage(failed, right), right.logicalDamage);

    EXPECT_EQ(cursor::planOutputCursor(cursor, outputAt(200), true).disposition,
              cursor::CursorDisposition::Hidden);
}

TEST(AtomicCursorRouting, UnprovedLayoutOrPolicyStaysSoftware)
{
    const auto cursor = sharedEdgeCursor();
    auto context = outputAt(100);
    EXPECT_EQ(cursor::planOutputCursor(cursor, context, false).disposition,
              cursor::CursorDisposition::Software);
    context.transform = 1;
    EXPECT_EQ(cursor::planOutputCursor(cursor, context, true).disposition,
              cursor::CursorDisposition::Software);
    context.transform = 0;
    context.nativeContentRect = {10, 0, 90, 100};
    EXPECT_EQ(cursor::planOutputCursor(cursor, context, true).disposition,
              cursor::CursorDisposition::Software);
    context = outputAt(100);
    context.scale = 2;
    context.nativeTargetSize = {200, 200};
    context.nativeContentRect = {0, 0, 200, 200};
    EXPECT_EQ(cursor::planOutputCursor(cursor, context, true).disposition,
              cursor::CursorDisposition::Software);
    context = outputAt(100);
    auto missingPixels = cursor;
    missingPixels.image.reset();
    EXPECT_EQ(cursor::planOutputCursor(missingPixels, context, true).disposition,
              cursor::CursorDisposition::Software);
    EXPECT_EQ(cursor::planOutputCursor({}, context, true).disposition,
              cursor::CursorDisposition::Hidden);
}

TEST(AtomicCursorRouting, SoftwareDamageOnlyCoversChangedOldAndNewFootprints)
{
    auto cursor = sharedEdgeCursor();
    const auto before = cursor::planOutputCursor(cursor, outputAt(100), false);
    EXPECT_TRUE(cursor::cursorTransitionDamage(before, before).isEmpty());

    cursor.logicalPosition = {110, 50};
    cursor.logicalBounds = {107, 48, 6, 6};
    const auto moved = cursor::planOutputCursor(cursor, outputAt(100), false);
    EXPECT_EQ(cursor::cursorTransitionDamage(before, moved), base::Rect(100, 48, 13, 6));
    EXPECT_EQ(cursor::cursorTransitionDamage(moved, {}), moved.logicalDamage);

    // A plane-only update does not dirty the composited primary image.
    const auto native = cursor::planOutputCursor(cursor, outputAt(100), true);
    cursor.logicalPosition = {111, 50};
    cursor.logicalBounds = {108, 48, 6, 6};
    const auto nativeMoved = cursor::planOutputCursor(cursor, outputAt(100), true);
    EXPECT_TRUE(cursor::cursorTransitionDamage(native, nativeMoved).isEmpty());
}

TEST(AtomicCursorRouting, OutputMappingScalesTheHotspotOnce)
{
    auto cursor = sharedEdgeCursor();
    cursor.scale = 2;
    auto context = outputAt(100);
    context.scale = 2;
    context.nativeTargetSize = {200, 200};
    context.nativeContentRect = {0, 0, 200, 200};
    const auto plan = cursor::planOutputCursor(cursor, context, true);
    EXPECT_EQ(plan.disposition, cursor::CursorDisposition::PlaneCandidate);
    EXPECT_EQ(plan.nativeHotspot, base::Point(2, 100));
}

TEST(AtomicCursorRouting, FractionalViewportKeepsTheNativeHotspotAtTheClippedEdge)
{
    auto cursor = sharedEdgeCursor();
    cursor.scale = 1.75;
    cursor.logicalPosition = {1196, 684};
    cursor.logicalBounds = {1194, 682, 4, 4};
    auto context = outputAt(100);
    context.scale = 1.75;
    context.logicalViewport = {100, 0, 1098, 686};
    context.nativeTargetSize = {1920, 1200};
    context.nativeContentRect = base::Rect(context.nativeTargetSize);
    const auto plan = cursor::planOutputCursor(cursor, context, true);
    ASSERT_EQ(plan.disposition, cursor::CursorDisposition::PlaneCandidate);
    EXPECT_EQ(plan.nativeHotspot, base::Point(1918, 1197));
    context.logicalViewport = {100, 0, 1097, 686}; // incomplete native coverage
    EXPECT_EQ(cursor::planOutputCursor(cursor, context, true).disposition,
              cursor::CursorDisposition::Software);
}
