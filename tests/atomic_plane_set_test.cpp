// SPDX-License-Identifier: BSD-3-Clause

#include <array>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>
#include <xf86drmMode.h>

#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/scanout_controller.h"
#include "fake_drm_device.h"

namespace cutefish {
namespace {

using backend::PlaneContent;
using backend::PlaneRole;
using backend::PlaneSet;
using Controller = backend::ScanoutController;
using Result = Controller::CommitResult;
using Commit = testing::FakeDrmDevice::Commit;

constexpr uint32_t crtc = 7, primary = 10, overlay = 20, cursor = 30;
constexpr uint32_t fb = 1, outFence = 50, vrr = 51, ctm = 52;
constexpr base::Size outputSize {64, 64};
constexpr render::ColorTransform warm {1.0f, 0.75f, 0.5f};
constexpr render::ColorTransform warmer {1.0f, 0.5f, 0.25f};

uint64_t value(const Commit &commit, uint32_t object, uint32_t property)
{
    for (const auto &entry : commit.request.properties)
        if (entry.objectId == object && entry.propertyId == property)
            return entry.value;
    ADD_FAILURE() << "Missing object/property " << object << '/' << property;
    return 0;
}

backend::DrmPlane makePlane(uint32_t id, uint32_t type)
{
    backend::DrmPlane plane;
    plane.id = id;
    plane.type = type;
    plane.possibleCrtcs = 1;
    plane.formats = {{DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
                     {DRM_FORMAT_ARGB8888, {DRM_FORMAT_MOD_LINEAR}}};
    uint32_t prop = fb;
    for (const auto &name : {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
                            "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "IN_FENCE_FD"})
        plane.properties.insert(name, prop++, 0);
    plane.properties.insert("type", 12, type);
    plane.properties.insert("zpos", 13, id);
    return plane;
}

Controller::Config makeConfig()
{
    Controller::Config config;
    config.crtcId = crtc;
    config.crtcIndex = 0;
    config.connectorId = 3;
    config.modeSize = outputSize;
    config.planes = {makePlane(primary, DRM_PLANE_TYPE_PRIMARY),
                     makePlane(overlay, DRM_PLANE_TYPE_OVERLAY),
                     makePlane(cursor, DRM_PLANE_TYPE_CURSOR)};
    config.crtcProperties.insert("MODE_ID", 40, 0);
    config.crtcProperties.insert("ACTIVE", 41, 0);
    config.crtcProperties.insert("OUT_FENCE_PTR", outFence, 0);
    config.crtcProperties.insert("VRR_ENABLED", vrr, 0);
    config.crtcProperties.insert("CTM", ctm, 0);
    config.connectorProperties.insert("CRTC_ID", 42, 0);
    config.connectorProperties.insert("vrr_capable", 43, 1);
    return config;
}

class ClientBuffer final : public render::ScanoutBuffer
{
public:
    explicit ClientBuffer(base::Size size)
    {
        m_attributes.size = size;
        m_attributes.format = DRM_FORMAT_XRGB8888;
        m_attributes.modifier = DRM_FORMAT_MOD_LINEAR;
        int fds[2] = {-1, -1};
        EXPECT_EQ(pipe2(fds, O_CLOEXEC), 0);
        close(fds[1]);
        m_attributes.planes.push_back({ScopedFd(fds[0]), 0, uint32_t(size.width() * 4)});
    }
    const render::DmaBufAttributes &scanoutAttributes() const override { return m_attributes; }
private:
    render::DmaBufAttributes m_attributes;
};

class AtomicPlaneSetTest : public ::testing::Test
{
protected:
    testing::FakeDrmDevice device;
    Controller controller {&device, makeConfig()};
    int token = 0;
    bool current = true;

    PlaneSet composited() const
    {
        PlaneSet set;
        set.primary.planeId = primary;
        set.primary.framebufferId = 999;
        set.primary.format = DRM_FORMAT_XRGB8888;
        set.primary.modifier = DRM_FORMAT_MOD_LINEAR;
        set.primary.sourceRect = set.primary.displayRect = base::Rect(outputSize);
        return set;
    }

    PlaneContent client(uint32_t plane, const base::Rect &bounds)
    {
        PlaneContent content;
        content.planeId = plane;
        content.buffer = std::make_shared<ClientBuffer>(bounds.size());
        content.framebufferId = controller.framebufferFor(*content.buffer, &content.format, &content.modifier);
        content.sourceRect = base::Rect(bounds.size());
        content.displayRect = bounds;
        return content;
    }

    static PlaneContent cursorContent(testing::FakeDrmDevice &owner)
    {
        std::array<uint8_t, 16 * 16 * 4> pixels {};
        auto image = backend::DrmFramebuffer::fromPixels(&owner, {16, 16}, pixels.data(), 64,
                                                        DRM_FORMAT_ARGB8888);
        EXPECT_TRUE(image);
        PlaneContent content;
        if (!image)
            return content;
        content.planeId = cursor;
        content.framebufferId = image->id();
        content.format = image->format();
        content.modifier = image->modifier();
        content.cursorFramebuffer = std::move(image);
        content.sourceRect = {0, 0, 16, 16};
        content.displayRect = {4, 4, 16, 16};
        return content;
    }

    Result submit(const PlaneSet &set, std::optional<bool> hint = std::nullopt,
                  bool modeset = false, render::SyncFence *fence = nullptr)
    {
        return controller.commitFrame(set, modeset, &token, 42, fence, false, hint,
                                      [&] { return current; });
    }

    void expectExactPair(size_t before)
    {
        ASSERT_EQ(device.commits.size(), before + 2);
        const auto &test = device.commits[before];
        const auto &real = device.commits[before + 1];
        EXPECT_TRUE(test.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        EXPECT_FALSE(test.hadUserData);
        EXPECT_FALSE(real.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        EXPECT_TRUE(real.hadUserData);
        auto props = real.request.properties;
        std::erase_if(props, [](const auto &p) { return p.objectId == crtc && p.propertyId == outFence; });
        ASSERT_EQ(props.size(), test.request.properties.size());
        for (size_t i = 0; i < props.size(); ++i) {
            EXPECT_EQ(props[i].objectId, test.request.properties[i].objectId);
            EXPECT_EQ(props[i].propertyId, test.request.properties[i].propertyId);
            EXPECT_EQ(props[i].value, test.request.properties[i].value);
        }
    }
};

TEST_F(AtomicPlaneSetTest, NativeRolesDoNotDependOnVectorPositionOrCount)
{
    auto p = composited().primary;
    const auto o = client(overlay, {0, 0, 8, 8});
    const auto c = cursorContent(device);
    const auto set = controller.planeSet({c, o, p});
    ASSERT_TRUE(set);
    EXPECT_EQ(set->primary.role, PlaneRole::Primary);
    EXPECT_EQ(set->overlays.front().role, PlaneRole::Overlay);
    EXPECT_EQ(set->cursor->role, PlaneRole::Cursor);
    EXPECT_FALSE(controller.planeSet({o, c}));
    EXPECT_FALSE(controller.planeSet({p, o, o}));
    p.role = PlaneRole::Cursor;
    EXPECT_FALSE(controller.planeSet({p, o, c}));
    auto invalid = *set;
    invalid.primary = p;
    EXPECT_EQ(submit(invalid), Result::InvalidPlaneSet);
    EXPECT_TRUE(device.commits.empty());
}

TEST_F(AtomicPlaneSetTest, CursorUpdatesRetainDirectAndOverlayPlanesUnderVrr)
{
    ASSERT_EQ(submit(composited(), std::nullopt, true), Result::Accepted);
    ASSERT_EQ(controller.acceptedVrrHint(), false);
    PlaneSet set;
    set.primary = client(primary, base::Rect(outputSize));
    set.overlays.push_back(client(overlay, {8, 8, 16, 16}));
    set.cursor = cursorContent(device);
    size_t before = device.commits.size();
    ASSERT_EQ(controller.commitFrame(set, false, &token, 42, nullptr, false, true,
                                    [] { return true; }), Result::Accepted);
    expectExactPair(before);
    EXPECT_EQ(controller.acceptedVrrHint(), true);
    EXPECT_EQ(value(device.commits.back(), crtc, vrr), 1u);

    set.cursor->displayRect = {6, 7, 16, 16};
    render::SyncFence fence;
    before = device.commits.size();
    ASSERT_EQ(submit(set, std::nullopt, false, &fence), Result::Accepted);
    expectExactPair(before);
    EXPECT_EQ(value(device.commits.back(), primary, fb), set.primary.framebufferId);
    EXPECT_EQ(value(device.commits.back(), overlay, fb), set.overlays.front().framebufferId);
    EXPECT_EQ(value(device.commits.back(), cursor, fb), set.cursor->framebufferId);
    EXPECT_NE(value(device.commits.back(), crtc, outFence), 0u);

    set.cursor.reset();
    before = device.commits.size();
    ASSERT_EQ(submit(set), Result::Accepted);
    expectExactPair(before);
    EXPECT_EQ(value(device.commits.back(), primary, fb), set.primary.framebufferId);
    EXPECT_EQ(value(device.commits.back(), overlay, fb), set.overlays.front().framebufferId);
    EXPECT_EQ(value(device.commits.back(), cursor, fb), 0u);
}

TEST_F(AtomicPlaneSetTest, CursorMustHaveARealLeaseOnThisDevice)
{
    testing::FakeDrmDevice other;
    auto set = composited();
    EXPECT_EQ(controller.cursorPlane(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR), cursor);
    set.cursor = cursorContent(other);
    EXPECT_EQ(submit(set), Result::InvalidPlaneSet);
    set.cursor = cursorContent(device);
    set.cursor->cursorFramebuffer.reset();
    EXPECT_EQ(submit(set), Result::InvalidPlaneSet);
    set.cursor = cursorContent(device);
    controller.setHardwareCursor(true);
    EXPECT_FALSE(controller.cursorPlane(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
    EXPECT_EQ(submit(set), Result::InvalidPlaneSet);
    EXPECT_TRUE(device.commits.empty());
}

TEST_F(AtomicPlaneSetTest, ProgrammableCursorBlendUsesDriverNamedPremultiplication)
{
    auto config = makeConfig();
    constexpr uint32_t blend = 81, rotation = 82, alpha = 83;
    config.planes.back().properties.insert("pixel blend mode", blend, 9);
    config.planes.back().properties.insert("rotation", rotation, DRM_MODE_REFLECT_X);
    config.planes.back().properties.insert("alpha", alpha, 500);
    Controller unknown(&device, config);
    auto set = composited();
    set.cursor = cursorContent(device);
    EXPECT_FALSE(unknown.cursorPlane(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
    EXPECT_EQ(unknown.commitFrame(set, false, &token, 42, nullptr, false, {}, [] { return true; }),
              Result::InvalidPlaneSet);
    EXPECT_TRUE(device.commits.empty());

    config.planes.back().properties.insertEnum("pixel blend mode", "Pre-multiplied", 7);
    Controller known(&device, config);
    ASSERT_EQ(known.cursorPlane(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR), cursor);
    ASSERT_EQ(known.commitFrame(set, false, &token, 42, nullptr, false, {}, [] { return true; }),
              Result::Accepted);
    expectExactPair(0);
    EXPECT_EQ(value(device.commits.back(), cursor, blend), 7u);
    EXPECT_EQ(value(device.commits.back(), cursor, rotation), uint64_t(DRM_MODE_ROTATE_0));
    EXPECT_EQ(value(device.commits.back(), cursor, alpha), 0xffffu);
}

TEST_F(AtomicPlaneSetTest, TestAndRealRejectionRetainPreviousNativeState)
{
    ASSERT_EQ(submit(composited(), std::nullopt, true), Result::Accepted);
    auto set = composited();
    set.overlays.push_back(client(overlay, {8, 8, 16, 16}));
    device.commitFilter = [](const Commit &) { return false; };
    auto before = device.commits.size();
    EXPECT_EQ(submit(set, true), Result::TestRejected);
    ASSERT_EQ(device.commits.size(), before + 1);
    EXPECT_FALSE(controller.acceptedVrrHint().value());
    device.commitFilter = [](const Commit &commit) { return commit.flags & DRM_MODE_ATOMIC_TEST_ONLY; };
    before = device.commits.size();
    EXPECT_EQ(submit(set, true), Result::CommitRejected);
    expectExactPair(before);
    EXPECT_FALSE(controller.acceptedVrrHint().value());
    device.commitFilter = {};
    ASSERT_EQ(submit(composited()), Result::Accepted);
    // The rejected overlay was never active and is not part of a cleanup request.
    EXPECT_FALSE(std::ranges::any_of(device.commits.back().request.properties,
                                   [](const auto &p) { return p.objectId == overlay; }));
}

TEST_F(AtomicPlaneSetTest, InvalidationBeforeIoctlVersusDuringAcceptedIoctl)
{
    ASSERT_EQ(submit(composited(), std::nullopt, true), Result::Accepted);
    auto before = device.commits.size();
    device.commitFilter = [&](const Commit &) { current = false; return true; };
    EXPECT_EQ(submit(composited(), true), Result::Invalidated);
    EXPECT_EQ(device.commits.size(), before + 1);
    EXPECT_FALSE(controller.acceptedVrrHint().value());
    current = true;
    device.commitFilter = [&](const Commit &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            current = false;
        return true;
    };
    before = device.commits.size();
    EXPECT_EQ(submit(composited(), true), Result::Accepted);
    expectExactPair(before);
    EXPECT_FALSE(current);
    EXPECT_TRUE(controller.acceptedVrrHint().value());
}

TEST_F(AtomicPlaneSetTest, AlternativeColourTestNeverSubmitsUntintedClientImage)
{
    PlaneSet set;
    set.primary = client(primary, base::Rect(outputSize));
    ASSERT_TRUE(controller.setColorTransform(warm));
    device.commitFilter = [](const Commit &commit) { return value(commit, crtc, ctm) == 0; };
    EXPECT_EQ(submit(set), Result::ColorRepaintRequired);
    EXPECT_EQ(device.testCommitCount(), 2u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_FALSE(controller.supportsColorTransform());
    EXPECT_EQ(submit(set), Result::ColorRepaintRequired); // same old pixels not a repaint
    EXPECT_EQ(device.commits.size(), 2u);
    ASSERT_EQ(submit(composited()), Result::Accepted);
    EXPECT_EQ(value(device.commits.back(), crtc, ctm), 0u);
}

TEST_F(AtomicPlaneSetTest, LegacyPromotedColourRejectionDoesNotRetryRealUntintedCommit)
{
    PlaneSet set;
    set.primary = client(primary, base::Rect(outputSize));
    ASSERT_TRUE(controller.setColorTransform(warm));
    device.commitFilter = [](const Commit &commit) { return value(commit, crtc, ctm) == 0; };
    EXPECT_FALSE(controller.commit(set.contents(), false, &token, 42, nullptr));
    ASSERT_EQ(device.commits.size(), 2u);
    EXPECT_NE(value(device.commits.front(), crtc, ctm), 0u);
    EXPECT_FALSE(device.commits.front().flags & DRM_MODE_ATOMIC_TEST_ONLY);
    EXPECT_EQ(value(device.commits.back(), crtc, ctm), 0u);
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_ATOMIC_TEST_ONLY);
    EXPECT_FALSE(controller.supportsColorTransform());
}

TEST_F(AtomicPlaneSetTest, ColourMutationDuringTestInvalidatesExactRequest)
{
    ASSERT_TRUE(controller.setColorTransform(warm));
    device.commitFilter = [&](const Commit &) {
        EXPECT_TRUE(controller.setColorTransform(warmer));
        return true;
    };
    EXPECT_EQ(submit(composited()), Result::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
}

TEST_F(AtomicPlaneSetTest, ColourMutationDuringAcceptedIoctlRemainsPending)
{
    ASSERT_TRUE(controller.setColorTransform(warm));
    device.commitFilter = [&](const Commit &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            EXPECT_TRUE(controller.setColorTransform(warmer));
        return true;
    };
    ASSERT_EQ(submit(composited()), Result::Accepted);
    const auto old = value(device.commits.back(), crtc, ctm);
    device.commitFilter = {};
    ASSERT_EQ(submit(composited()), Result::Accepted);
    EXPECT_NE(value(device.commits.back(), crtc, ctm), old);
    EXPECT_NE(value(device.commits.back(), crtc, ctm), 0u);
}

} // namespace
} // namespace cutefish
