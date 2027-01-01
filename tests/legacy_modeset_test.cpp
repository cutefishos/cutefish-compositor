// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <drm_fourcc.h>

#include <cerrno>
#include <set>

#include "backend/drm/drm_output.h"
#include "backend/drm/legacy_modeset.h"
#include "backend/drm/scanout_controller.h"
#include "fake_drm_device.h"

using namespace cutefish;
using namespace cutefish::backend;

namespace {

constexpr uint32_t kMode = 900;
constexpr uint32_t kModeset = DRM_MODE_ATOMIC_ALLOW_MODESET;

class FakeKms final : public LegacyKms
{
public:
    struct Call {
        char kind = 0; // 's'et, 'o'ff, 'f'lip or 'w'ait
        uint32_t crtcId = 0;
        uint32_t framebufferId = 0;

        bool operator==(const Call &) const = default;
    };

    bool setCrtc(uint32_t crtcId, uint32_t framebufferId, const base::Point &,
                 std::vector<uint32_t> connectorIds, const drmModeModeInfo *mode) override
    {
        EXPECT_EQ(framebufferId != 0, mode != nullptr);
        EXPECT_EQ(framebufferId != 0, !connectorIds.empty());
        calls.push_back({framebufferId ? 's' : 'o', crtcId, framebufferId});
        connectors = std::move(connectorIds);
        if (mode)
            width = mode->hdisplay;
        errno = error;
        return !failing.contains(framebufferId);
    }

    bool pageFlip(uint32_t crtcId, uint32_t framebufferId, void *userData) override
    {
        calls.push_back({'f', crtcId, framebufferId});
        event = userData;
        errno = EBUSY;
        return !flipFails;
    }

    bool readMode(uint32_t blobId, drmModeModeInfo *mode) override
    {
        mode->hdisplay = 1920;
        return blobId == kMode;
    }

    bool waitForFlip() override
    {
        calls.push_back({'w', waiting.empty() ? 0 : waiting.front(), 0});
        if (waiting.empty())
            return false;
        legacy->flipDone(waiting.front());
        waiting.erase(waiting.begin());
        return true;
    }

    std::vector<Call> calls;
    // CRTCs whose flip events are still to come, in order.
    std::vector<uint32_t> waiting;
    LegacyModeset *legacy = nullptr;
    int error = ENOSPC;
    std::vector<uint32_t> connectors;
    std::set<uint32_t> failing;
    bool flipFails = false;
    int width = 0;
    void *event = nullptr;
};

using Calls = std::vector<FakeKms::Call>;

// Sends a ScanoutController's requests the way DrmDevice does.
struct Head {
    Head(uint32_t crtcId, int crtcIndex)
    {
        config.crtcId = crtcId;
        config.crtcIndex = crtcIndex;
        config.connectorId = crtcId + 10;
        config.modeSize = base::Size(1920, 1080);
        config.crtcProperties = LegacyModeset::properties({}, DRM_MODE_OBJECT_CRTC);
        config.connectorProperties = LegacyModeset::properties({}, DRM_MODE_OBJECT_CONNECTOR);
        for (const uint32_t type : {DRM_PLANE_TYPE_PRIMARY, DRM_PLANE_TYPE_CURSOR}) {
            DrmPropertyMap kernel;
            kernel.insert("type", 7, type);
            DrmPlane plane;
            plane.id = crtcId + 20 + type;
            plane.type = type;
            plane.possibleCrtcs = 1u << crtcIndex;
            plane.formats[DRM_FORMAT_XRGB8888] = {};
            plane.properties = LegacyModeset::properties(kernel, DRM_MODE_OBJECT_PLANE);
            config.planes.push_back(plane);
        }
        controller = std::make_unique<ScanoutController>(&device, config);
    }

    AtomicRequest show(uint32_t framebufferId, bool modeset)
    {
        PlaneContent content;
        content.planeId = config.planes.front().id;
        content.framebufferId = framebufferId;
        content.format = DRM_FORMAT_XRGB8888;
        content.displayRect = content.sourceRect = base::Rect(config.modeSize);
        EXPECT_TRUE(controller->commit({content}, modeset, nullptr, kMode, nullptr));
        return device.commits.back().request;
    }

    AtomicRequest off()
    {
        EXPECT_TRUE(controller->disable());
        return device.commits.back().request;
    }

    cutefish::testing::FakeDrmDevice device;
    ScanoutController::Config config;
    std::unique_ptr<ScanoutController> controller;
};

AtomicRequest merge(AtomicRequest first, const AtomicRequest &second)
{
    first.properties.insert(first.properties.end(), second.properties.begin(),
                            second.properties.end());
    return first;
}

} // namespace

TEST(LegacyModeset, SuppliesEveryPropertyAnOutputNeeds)
{
    Head head(40, 0);
    EXPECT_TRUE(head.config.crtcProperties.missing(DrmOutput::requiredCrtcProperties()).empty());
    EXPECT_TRUE(head.config.connectorProperties.missing(DrmOutput::requiredConnectorProperties())
                        .empty());
    for (const DrmPlane &plane : head.config.planes)
        EXPECT_TRUE(plane.properties.missing(DrmPlane::requiredProperties()).empty());
}

TEST(LegacyModeset, LeavesColourToTheRenderer)
{
    DrmPropertyMap kernel;
    kernel.insert("CTM", 5, 0);
    kernel.insert("GAMMA_LUT", 6, 0);
    kernel.insert("GAMMA_LUT_SIZE", 8, 256);
    Head head(40, 0);
    head.config.crtcProperties = LegacyModeset::properties(kernel, DRM_MODE_OBJECT_CRTC);
    const ScanoutController controller(&head.device, head.config);
    EXPECT_FALSE(controller.supportsColorTransform());
}

TEST(LegacyModeset, AModesetSetsTheCrtcThenFlipsForItsEvent)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    int token = 0;

    ASSERT_TRUE(legacy.commit(head.show(100, true), kModeset | DRM_MODE_PAGE_FLIP_EVENT, &token));
    EXPECT_EQ(kms.calls, (Calls {{'s', 40, 100}, {'f', 40, 100}}));
    EXPECT_EQ(kms.connectors, std::vector<uint32_t> {50});
    EXPECT_EQ(kms.width, 1920);
    EXPECT_EQ(kms.event, &token);
}

TEST(LegacyModeset, AModesetWithoutAnEventDoesNotFlip)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    ASSERT_TRUE(legacy.commit(head.show(100, true), kModeset, nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'s', 40, 100}}));
}

TEST(LegacyModeset, AModeThatIsSetSurvivesARefusedFlip)
{
    FakeKms kms;
    kms.flipFails = true;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    int token = 0;
    EXPECT_TRUE(legacy.commit(head.show(100, true), kModeset | DRM_MODE_PAGE_FLIP_EVENT, &token));
}

TEST(LegacyModeset, AFrameIsOneFlip)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    int token = 0;
    const uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK;

    ASSERT_TRUE(legacy.commit(head.show(101, false), flags, &token));
    EXPECT_EQ(kms.calls, (Calls {{'f', 40, 101}}));
    EXPECT_EQ(kms.event, &token);

    kms.flipFails = true;
    EXPECT_FALSE(legacy.commit(head.show(102, false), flags, &token));
    EXPECT_EQ(errno, EBUSY);
}

TEST(LegacyModeset, AFlipNeedsAFramebuffer)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    EXPECT_FALSE(legacy.commit(head.show(0, false), DRM_MODE_PAGE_FLIP_EVENT, nullptr));
    EXPECT_TRUE(kms.calls.empty());
}

TEST(LegacyModeset, TurnsACrtcOff)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    ASSERT_TRUE(legacy.commit(head.off(), kModeset, nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'o', 40, 0}}));
}

TEST(LegacyModeset, ATestTouchesNothing)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    EXPECT_TRUE(legacy.commit(head.show(100, true), kModeset | DRM_MODE_ATOMIC_TEST_ONLY, nullptr));
    // Without a framebuffer there is no legacy modeset to make.
    EXPECT_FALSE(legacy.commit(head.show(0, true),
                               kModeset | DRM_MODE_ATOMIC_TEST_ONLY, nullptr));
    // A plane test decides on direct scanout, which stays off.
    EXPECT_FALSE(legacy.commit(head.show(100, false), DRM_MODE_ATOMIC_TEST_ONLY, nullptr));
    EXPECT_TRUE(kms.calls.empty());
}

TEST(LegacyModeset, CrtcsGoOffBeforeOthersComeOn)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head first(40, 0), second(41, 1);
    ASSERT_TRUE(legacy.commit(merge(first.show(100, true), second.off()), kModeset, nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'o', 41, 0}, {'s', 40, 100}}));
}

TEST(LegacyModeset, AFailedModesetRestoresTheCrtcsItChanged)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head first(40, 0), second(41, 1);
    ASSERT_TRUE(legacy.commit(first.show(100, true), kModeset, nullptr));
    ASSERT_TRUE(legacy.commit(first.show(101, false), DRM_MODE_PAGE_FLIP_EVENT, nullptr));
    legacy.flipDone(40);
    kms.calls.clear();

    kms.failing = {200};
    EXPECT_FALSE(legacy.commit(merge(first.show(102, true), second.show(200, true)), kModeset,
                               nullptr));
    EXPECT_EQ(errno, ENOSPC);
    EXPECT_EQ(kms.calls, (Calls {{'s', 40, 102}, {'s', 41, 200}, {'s', 40, 101}}));
}

TEST(LegacyModeset, AFailedModesetLeavesOnWhatItCannotRestore)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head first(40, 0), second(41, 1);
    kms.failing = {200};
    EXPECT_FALSE(legacy.commit(merge(first.show(100, true), second.show(200, true)), kModeset,
                               nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'s', 40, 100}, {'s', 41, 200}}));
}

TEST(LegacyModeset, ARefusedModesetFailsItsTestUntilForgotten)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head first(40, 0), second(41, 1);
    constexpr uint32_t test = kModeset | DRM_MODE_ATOMIC_TEST_ONLY;
    kms.failing = {200};
    ASSERT_FALSE(legacy.commit(merge(first.show(100, true), second.show(200, true)), kModeset,
                               nullptr));

    // Another buffer makes no difference; another set of displays does.
    EXPECT_FALSE(legacy.commit(merge(first.show(101, true), second.show(201, true)), test,
                               nullptr));
    EXPECT_TRUE(legacy.commit(merge(first.show(101, true), second.off()), test, nullptr));
    legacy.forgetRefusals();
    EXPECT_TRUE(legacy.commit(merge(first.show(101, true), second.show(201, true)), test,
                              nullptr));
}

TEST(LegacyModeset, AModesetThatWorkedBeforeIsNotRefusedForFailingOnce)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    ASSERT_TRUE(legacy.commit(head.show(100, true), kModeset, nullptr));
    ASSERT_TRUE(legacy.commit(head.off(), kModeset, nullptr));

    kms.failing = {101};
    ASSERT_FALSE(legacy.commit(head.show(101, true), kModeset, nullptr));
    EXPECT_TRUE(legacy.commit(head.show(102, true), kModeset | DRM_MODE_ATOMIC_TEST_ONLY,
                              nullptr));
    EXPECT_TRUE(legacy.commit(head.show(102, true), kModeset, nullptr));
}

TEST(LegacyModeset, LosingTheDisplayIsNotARefusal)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    kms.failing = {100};
    kms.error = EACCES;
    ASSERT_FALSE(legacy.commit(head.show(100, true), kModeset, nullptr));
    EXPECT_EQ(errno, EACCES);
    EXPECT_TRUE(legacy.commit(head.show(100, true), kModeset | DRM_MODE_ATOMIC_TEST_ONLY, nullptr));
}

TEST(LegacyModeset, AModesetWaitsForTheFlipInProgress)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    kms.legacy = &legacy;
    Head first(40, 0), second(41, 1);
    ASSERT_TRUE(legacy.commit(first.show(100, false), DRM_MODE_PAGE_FLIP_EVENT, nullptr));
    ASSERT_TRUE(legacy.commit(second.show(200, false), DRM_MODE_PAGE_FLIP_EVENT, nullptr));
    kms.calls.clear();

    // The other CRTC's event may come first.
    kms.waiting = {41, 40};
    ASSERT_TRUE(legacy.commit(first.show(101, true), kModeset, nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'w', 41, 0}, {'w', 40, 0}, {'s', 40, 101}}));

    kms.calls.clear();
    ASSERT_TRUE(legacy.commit(second.off(), kModeset, nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'o', 41, 0}}));
}

TEST(LegacyModeset, AModesetGoesAheadWhenTheFlipNeverEnds)
{
    FakeKms kms;
    LegacyModeset legacy(&kms);
    Head head(40, 0);
    ASSERT_TRUE(legacy.commit(head.show(100, false), DRM_MODE_PAGE_FLIP_EVENT, nullptr));
    kms.calls.clear();
    ASSERT_TRUE(legacy.commit(head.off(), kModeset, nullptr));
    EXPECT_EQ(kms.calls, (Calls {{'w', 0, 0}, {'o', 40, 0}}));
}
