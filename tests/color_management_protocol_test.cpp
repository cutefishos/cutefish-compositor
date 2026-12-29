// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <color-management-v1-client-protocol.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <wayland-client.h>
#include <wayland-server-core.h>

#include <algorithm>
#include <cstring>
#include <thread>
#include <vector>

#include "compositor/compositor.h"
#include "compositor/output.h"
#include "compositor/surface.h"
#include "core/color_description.h"
#include "scene/scene.h"
#include "wayland/protocols/wl_compositor.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/protocols/wp_color_management.h"

using namespace cutefish;

namespace {

struct ManagerCaps {
    std::vector<uint32_t> intents;
    std::vector<uint32_t> features;
    std::vector<uint32_t> tfs;
    std::vector<uint32_t> primaries;
    bool done = false;
};

struct ImageDescState {
    bool ready = false;
    uint32_t identity = 0;
    bool failed = false;
    uint32_t failCause = 0;
    std::string failMessage;
};

struct ImageInfoState {
    int32_t rx = 0, ry = 0, gx = 0, gy = 0, bx = 0, by = 0, wx = 0, wy = 0;
    std::optional<uint32_t> primariesNamed;
    std::optional<uint32_t> tfNamed;
    std::optional<uint32_t> tfPower;
    uint32_t minLum = 0, maxLum = 0, refLum = 0;
    bool done = false;
};

const wp_color_manager_v1_listener kManagerListener = {
        [](void *d, wp_color_manager_v1 *, uint32_t intent) {
            static_cast<ManagerCaps *>(d)->intents.push_back(intent);
        },
        [](void *d, wp_color_manager_v1 *, uint32_t feature) {
            static_cast<ManagerCaps *>(d)->features.push_back(feature);
        },
        [](void *d, wp_color_manager_v1 *, uint32_t tf) {
            static_cast<ManagerCaps *>(d)->tfs.push_back(tf);
        },
        [](void *d, wp_color_manager_v1 *, uint32_t prim) {
            static_cast<ManagerCaps *>(d)->primaries.push_back(prim);
        },
        [](void *d, wp_color_manager_v1 *) { static_cast<ManagerCaps *>(d)->done = true; },
};

const wp_image_description_v1_listener kDescListener = {
        [](void *d, wp_image_description_v1 *, uint32_t cause, const char *msg) {
            auto *s = static_cast<ImageDescState *>(d);
            s->failed = true;
            s->failCause = cause;
            s->failMessage = msg ? msg : "";
        },
        [](void *d, wp_image_description_v1 *, uint32_t identity) {
            auto *s = static_cast<ImageDescState *>(d);
            s->ready = true;
            s->identity = identity;
        },
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
        nullptr,
#endif
};

const wp_image_description_info_v1_listener kInfoListener = {
        [](void *d, wp_image_description_info_v1 *) { static_cast<ImageInfoState *>(d)->done = true; },
        [](void *, wp_image_description_info_v1 *, int32_t, uint32_t) {},
        [](void *d, wp_image_description_info_v1 *, int32_t rx, int32_t ry, int32_t gx, int32_t gy,
           int32_t bx, int32_t by, int32_t wx, int32_t wy) {
            auto *s = static_cast<ImageInfoState *>(d);
            s->rx = rx;
            s->ry = ry;
            s->gx = gx;
            s->gy = gy;
            s->bx = bx;
            s->by = by;
            s->wx = wx;
            s->wy = wy;
        },
        [](void *d, wp_image_description_info_v1 *, uint32_t primaries) {
            static_cast<ImageInfoState *>(d)->primariesNamed = primaries;
        },
        [](void *d, wp_image_description_info_v1 *, uint32_t eexp) {
            static_cast<ImageInfoState *>(d)->tfPower = eexp;
        },
        [](void *d, wp_image_description_info_v1 *, uint32_t tf) {
            static_cast<ImageInfoState *>(d)->tfNamed = tf;
        },
        [](void *d, wp_image_description_info_v1 *, uint32_t minL, uint32_t maxL, uint32_t refL) {
            auto *s = static_cast<ImageInfoState *>(d);
            s->minLum = minL;
            s->maxLum = maxL;
            s->refLum = refL;
        },
        [](void *, wp_image_description_info_v1 *, int32_t, int32_t, int32_t, int32_t, int32_t,
           int32_t, int32_t, int32_t) {},
        [](void *, wp_image_description_info_v1 *, uint32_t, uint32_t) {},
        [](void *, wp_image_description_info_v1 *, uint32_t) {},
        [](void *, wp_image_description_info_v1 *, uint32_t) {},
};

class ColorManagementProtocolTest : public testing::Test
{
protected:
    scene::Scene scene;
    compositor::Compositor compositor {scene.root()};
    compositor::Output output;
    wl_display *server = nullptr;
    wl_global *outputGlobal = nullptr;
    wl_display *client = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *clientCompositor = nullptr;
    wl_output *clientOutput = nullptr;
    wp_color_manager_v1 *colorManager = nullptr;
    ManagerCaps caps;

    void SetUp() override
    {
        server = wl_display_create();
        ASSERT_TRUE(server);
        ASSERT_TRUE(wayland::createCompositorGlobal(server, &compositor));
        ASSERT_TRUE(wayland::createColorManagerGlobal(server, &compositor));

        output.name = "eDP-1";
        output.pixelSize = {2560, 1600};
        output.physicalSizeMm = {286, 179};
        output.refreshMilliHz = 60000;
        output.colorDescription = core::ColorDescription::displayP3();
        outputGlobal = wayland::createOutputGlobal(server, &output);
        ASSERT_TRUE(outputGlobal);
        compositor.setOutputViews(
                {{"disp-1", {0, 0, 2560, 1600}, output.scale, output.name, output.colorDescription}});

        int sockets[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), 0);
        ASSERT_TRUE(wl_client_create(server, sockets[0])) << std::strerror(errno);
        client = wl_display_connect_to_fd(sockets[1]);
        ASSERT_TRUE(client);

        registry = wl_display_get_registry(client);
        static const wl_registry_listener regListener = {
                [](void *data, wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
                    auto *self = static_cast<ColorManagementProtocolTest *>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        self->clientCompositor = static_cast<wl_compositor *>(
                                wl_registry_bind(reg, name, &wl_compositor_interface,
                                                 std::min(ver, 4u)));
                    } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
                        self->clientOutput = static_cast<wl_output *>(
                                wl_registry_bind(reg, name, &wl_output_interface,
                                                 std::min(ver, 4u)));
                    } else if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0) {
                        self->colorManager = static_cast<wp_color_manager_v1 *>(
                                wl_registry_bind(reg, name, &wp_color_manager_v1_interface, 1));
                        wp_color_manager_v1_add_listener(self->colorManager, &kManagerListener,
                                                         &self->caps);
                    }
                },
                [](void *, wl_registry *, uint32_t) {},
        };
        wl_registry_add_listener(registry, &regListener, this);
        pumpRoundtrip();
        pumpRoundtrip();
        ASSERT_TRUE(clientCompositor);
        ASSERT_TRUE(clientOutput);
        ASSERT_TRUE(colorManager);
    }

    void TearDown() override
    {
        if (colorManager)
            wp_color_manager_v1_destroy(colorManager);
        if (clientOutput)
            wl_output_destroy(clientOutput);
        if (clientCompositor)
            wl_compositor_destroy(clientCompositor);
        if (registry)
            wl_registry_destroy(registry);
        if (client)
            wl_display_disconnect(client);
        if (server) {
            wl_display_destroy_clients(server);
            wl_display_destroy(server);
        }
    }

    int pumpRoundtrip()
    {
        std::atomic<bool> finished {false};
        int result = 0;
        std::thread clientThread([&] {
            result = wl_display_roundtrip(client);
            finished = true;
        });
        wl_event_loop *loop = wl_display_get_event_loop(server);
        while (!finished.load()) {
            wl_event_loop_dispatch(loop, 5);
            wl_display_flush_clients(server);
        }
        clientThread.join();
        return result;
    }
};

TEST_F(ColorManagementProtocolTest, AdvertisesSupportedCapabilitiesOnBind)
{
    EXPECT_TRUE(caps.done);
    EXPECT_NE(std::find(caps.intents.begin(), caps.intents.end(),
                        WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL),
              caps.intents.end());
    EXPECT_NE(std::find(caps.features.begin(), caps.features.end(),
                        WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC),
              caps.features.end());
    EXPECT_EQ(std::find(caps.features.begin(), caps.features.end(),
                        WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES),
              caps.features.end());
    EXPECT_NE(std::find(caps.primaries.begin(), caps.primaries.end(),
                        WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3),
              caps.primaries.end());
    EXPECT_NE(std::find(caps.tfs.begin(), caps.tfs.end(),
                        WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB),
              caps.tfs.end());
}

TEST_F(ColorManagementProtocolTest, OutputReportsDisplayP3ImageDescriptionAndInfo)
{
    auto *cmOut = wp_color_manager_v1_get_output(colorManager, clientOutput);
    auto *desc = wp_color_management_output_v1_get_image_description(cmOut);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(descState.ready);
    EXPECT_GT(descState.identity, 0u);

    auto *info = wp_image_description_v1_get_information(desc);
    ImageInfoState infoState;
    wp_image_description_info_v1_add_listener(info, &kInfoListener, &infoState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(infoState.done);
    EXPECT_EQ(infoState.rx, 680000);
    EXPECT_EQ(infoState.ry, 320000);
    EXPECT_EQ(infoState.primariesNamed, WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3);
    EXPECT_EQ(infoState.tfNamed, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);

    wp_image_description_info_v1_destroy(info);
    wp_image_description_v1_destroy(desc);
    wp_color_management_output_v1_destroy(cmOut);
}

TEST_F(ColorManagementProtocolTest, ParametricCreatorSetsSurfaceColorDoubleBufferedWithCopySemantics)
{
    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_EQ(compositor.surfaces().size(), 1u);
    compositor::Surface *model = compositor.surfaces().front();
    EXPECT_EQ(model->colorDescription(), core::ColorDescription::srgb());

    auto *cmSurf = wp_color_manager_v1_get_surface(colorManager, wlSurf);
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_image_description_creator_params_v1_set_primaries_named(
            creator, WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3);
    auto *desc = wp_image_description_creator_params_v1_create(creator);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(descState.ready);

    // Copy semantics: destroying desc before wl_surface.commit must still apply Display P3.
    wp_color_management_surface_v1_set_image_description(
            cmSurf, desc, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_image_description_v1_destroy(desc);
    ASSERT_GE(pumpRoundtrip(), 0);
    // Double-buffered: not applied before commit.
    EXPECT_EQ(model->colorDescription(), core::ColorDescription::srgb());

    wl_surface_commit(wlSurf);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), core::ColorDescription::displayP3());

    // Unset reverts to sRGB on next commit.
    wp_color_management_surface_v1_unset_image_description(cmSurf);
    wl_surface_commit(wlSurf);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), core::ColorDescription::srgb());

    wp_color_management_surface_v1_destroy(cmSurf);
    wl_surface_destroy(wlSurf);
}

TEST_F(ColorManagementProtocolTest, SurfaceFeedbackNotifiesPreferredChangedOnOutputUpdate)
{
    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    auto *fb = wp_color_manager_v1_get_surface_feedback(colorManager, wlSurf);
    std::vector<uint32_t> preferredIds;
    static const wp_color_management_surface_feedback_v1_listener fbListener = {
            [](void *d, wp_color_management_surface_feedback_v1 *, uint32_t id) {
                static_cast<std::vector<uint32_t> *>(d)->push_back(id);
            },
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
            nullptr,
#endif
    };
    wp_color_management_surface_feedback_v1_add_listener(fb, &fbListener, &preferredIds);

    auto *pref = wp_color_management_surface_feedback_v1_get_preferred(fb);
    ImageDescState prefState;
    wp_image_description_v1_add_listener(pref, &kDescListener, &prefState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(prefState.ready);

    // Switch output color space to sRGB -> must emit preferred_changed with a different identity.
    compositor.setOutputViews(
            {{"disp-1", {0, 0, 2560, 1600}, output.scale, output.name, core::ColorDescription::srgb()}});
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_EQ(preferredIds.size(), 1u);
    EXPECT_NE(preferredIds.front(), prefState.identity);

    wp_image_description_v1_destroy(pref);
    wp_color_management_surface_feedback_v1_destroy(fb);
    wl_surface_destroy(wlSurf);
}

TEST_F(ColorManagementProtocolTest, InvalidCustomPrimariesFailsGracefully)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    // Collinear invalid primaries.
    wp_image_description_creator_params_v1_set_primaries(
            creator, 200000, 200000, 400000, 400000, 600000, 600000, 312700, 329000);
    auto *desc = wp_image_description_creator_params_v1_create(creator);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_TRUE(descState.failed);
    EXPECT_EQ(descState.failCause, WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED);
    wp_image_description_v1_destroy(desc);
}

TEST_F(ColorManagementProtocolTest, DuplicateGetSurfaceRaisesProtocolError)
{
    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    auto *cmSurf1 = wp_color_manager_v1_get_surface(colorManager, wlSurf);
    auto *cmSurf2 = wp_color_manager_v1_get_surface(colorManager, wlSurf);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    const uint32_t code = wl_display_get_protocol_error(client, &iface, &id);
    EXPECT_EQ(code, uint32_t(WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS));
    wp_color_management_surface_v1_destroy(cmSurf2);
    wp_color_management_surface_v1_destroy(cmSurf1);
    wl_surface_destroy(wlSurf);
}

TEST_F(ColorManagementProtocolTest, ClientCreatedImageDescriptionForbidsGetInformation)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
    wp_image_description_creator_params_v1_set_primaries_named(
            creator, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    auto *desc = wp_image_description_creator_params_v1_create(creator);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(descState.ready);

    auto *info = wp_image_description_v1_get_information(desc);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    const uint32_t code = wl_display_get_protocol_error(client, &iface, &id);
    EXPECT_EQ(code, uint32_t(WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION));
    wp_image_description_info_v1_destroy(info);
    wp_image_description_v1_destroy(desc);
}

TEST_F(ColorManagementProtocolTest, CustomPrimariesAndPowerTransferFunctionApplyOnCommit)
{
    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_EQ(compositor.surfaces().size(), 1u);
    compositor::Surface *model = compositor.surfaces().front();

    auto *cmSurf = wp_color_manager_v1_get_surface(colorManager, wlSurf);
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_power(creator, 24000);
    wp_image_description_creator_params_v1_set_primaries(
            creator, 708000, 292000, 170000, 797000, 131000, 46000, 312700, 329000);
    auto *desc = wp_image_description_creator_params_v1_create(creator);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(descState.ready);

    wp_color_management_surface_v1_set_image_description(
            cmSurf, desc, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);
    wl_surface_commit(wlSurf);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(model->colorDescription().transferFunction, core::TransferFunction::Power);
    EXPECT_NEAR(model->colorDescription().transferPower, 2.4f, 1e-4f);
    EXPECT_NEAR(model->colorDescription().primaries.red.x, 0.708f, 1e-4f);

    wp_image_description_v1_destroy(desc);
    wp_color_management_surface_v1_destroy(cmSurf);
    wl_surface_destroy(wlSurf);
}

TEST_F(ColorManagementProtocolTest, InertSurfaceRaisesProtocolError)
{
    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    auto *cmSurf = wp_color_manager_v1_get_surface(colorManager, wlSurf);
    wl_surface_destroy(wlSurf);
    wp_color_management_surface_v1_unset_image_description(cmSurf);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT));
    wp_color_management_surface_v1_destroy(cmSurf);
}

TEST_F(ColorManagementProtocolTest, IncompleteParamsRaisesProtocolError)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    auto *desc = wp_image_description_creator_params_v1_create(creator);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET));
    wp_image_description_v1_destroy(desc);
}

TEST_F(ColorManagementProtocolTest, SetLuminancesRaisesUnsupportedFeature)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_luminances(creator, 2000, 100, 80);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE));
    wp_image_description_creator_params_v1_destroy(creator);
}

TEST_F(ColorManagementProtocolTest, FeedbackNotifiesOnSameScaleCrossOutputMove)
{
    compositor.setOutputViews({
            {"disp-1", {0, 0, 1920, 1080}, output.scale, "DP-1", core::ColorDescription::srgb()},
            {"disp-2", {1920, 0, 1920, 1080}, output.scale, "DP-2",
             core::ColorDescription::displayP3()},
    });

    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_EQ(compositor.surfaces().size(), 1u);
    auto *model = compositor.surfaces().front();
    ASSERT_TRUE(model->node());
    model->node()->setGeometry({100, 100, 400, 300});

    auto *fb = wp_color_manager_v1_get_surface_feedback(colorManager, wlSurf);
    int changedCount = 0;
    uint32_t lastIdentity = 0;
    static const wp_color_management_surface_feedback_v1_listener fbListener = {
            [](void *d, wp_color_management_surface_feedback_v1 *, uint32_t id) {
                auto *pair = static_cast<std::pair<int *, uint32_t *> *>(d);
                ++(*pair->first);
                *pair->second = id;
            },
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
            nullptr,
#endif
    };
    std::pair<int *, uint32_t *> cbData {&changedCount, &lastIdentity};
    wp_color_management_surface_feedback_v1_add_listener(fb, &fbListener, &cbData);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(changedCount, 0);

    // Move the surface onto the Display P3 output (same scale) without committing.
    model->node()->setGeometry({2020, 100, 400, 300});
    model->notifyOutputPlacementChanged();
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(changedCount, 1);
    EXPECT_NE(lastIdentity, 0u);

    wp_color_management_surface_feedback_v1_destroy(fb);
    wl_surface_destroy(wlSurf);
}

TEST_F(ColorManagementProtocolTest, PinnedOutputAndSrgbIdentitiesSurviveCacheChurn)
{
    auto *wlSurf = wl_compositor_create_surface(clientCompositor);
    auto *fb = wp_color_manager_v1_get_surface_feedback(colorManager, wlSurf);
    int changedCount = 0;
    static const wp_color_management_surface_feedback_v1_listener fbListener = {
            [](void *d, wp_color_management_surface_feedback_v1 *, uint32_t) {
                ++(*static_cast<int *>(d));
            },
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
            nullptr,
#endif
    };
    wp_color_management_surface_feedback_v1_add_listener(fb, &fbListener, &changedCount);

    auto *initialPref = wp_color_management_surface_feedback_v1_get_preferred(fb);
    ImageDescState initialState;
    wp_image_description_v1_add_listener(initialPref, &kDescListener, &initialState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(initialState.ready);
    wp_image_description_v1_destroy(initialPref);

    // Flood >256 unique custom parametric image descriptions to trigger cache eviction.
    for (int i = 0; i < 270; ++i) {
        auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
        wp_image_description_creator_params_v1_set_tf_power(creator, 10000 + i * 10);
        wp_image_description_creator_params_v1_set_primaries_named(
                creator, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
        auto *desc = wp_image_description_creator_params_v1_create(creator);
        wp_image_description_v1_destroy(desc);
    }
    wl_surface_commit(wlSurf);
    ASSERT_GE(pumpRoundtrip(), 0);

    // Active output identity must stay pinned: no spurious preferred_changed, same ID.
    EXPECT_EQ(changedCount, 0);
    auto *afterPref = wp_color_management_surface_feedback_v1_get_preferred(fb);
    ImageDescState afterState;
    wp_image_description_v1_add_listener(afterPref, &kDescListener, &afterState);
    ASSERT_GE(pumpRoundtrip(), 0);
    ASSERT_TRUE(afterState.ready);
    EXPECT_EQ(afterState.identity, initialState.identity);

    wp_image_description_v1_destroy(afterPref);
    wp_color_management_surface_feedback_v1_destroy(fb);
    wl_surface_destroy(wlSurf);
}

TEST_F(ColorManagementProtocolTest, RemovedOutputStaysPermanentlyInertAfterConnectorReuse)
{
    auto *cmOut = wp_color_manager_v1_get_output(colorManager, clientOutput);
    int changedCount = 0;
    static const wp_color_management_output_v1_listener outListener = {
            [](void *d, wp_color_management_output_v1 *) { ++(*static_cast<int *>(d)); },
    };
    wp_color_management_output_v1_add_listener(cmOut, &outListener, &changedCount);
    ASSERT_GE(pumpRoundtrip(), 0);

    // Unplug eDP-1 (both view and wl_output global).
    compositor.setOutputViews({});
    wayland::removeOutputGlobal(outputGlobal);
    outputGlobal = nullptr;
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(changedCount, 1);

    // Hotplug a new monitor onto the same connector name "eDP-1".
    compositor.setOutputViews(
            {{"disp-2", {0, 0, 2560, 1600}, output.scale, "eDP-1", core::ColorDescription::bt2020()}});
    ASSERT_GE(pumpRoundtrip(), 0);
    // Must stay permanently inert: no resurrection event and get_image_description fails NO_OUTPUT.
    EXPECT_EQ(changedCount, 1);

    auto *desc = wp_color_management_output_v1_get_image_description(cmOut);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_TRUE(descState.failed);
    EXPECT_EQ(descState.failCause, uint32_t(WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT));

    wp_image_description_v1_destroy(desc);
    wp_color_management_output_v1_destroy(cmOut);
}

TEST_F(ColorManagementProtocolTest, OutOfRangeTfPowerRaisesProtocolError)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_power(creator, 5000);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF));
    wp_image_description_creator_params_v1_destroy(creator);
}

TEST_F(ColorManagementProtocolTest, DuplicateTfRaisesAlreadySet)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_image_description_creator_params_v1_set_tf_named(
            creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET));
    wp_image_description_creator_params_v1_destroy(creator);
}

TEST_F(ColorManagementProtocolTest, TransientEmptyOutputViewsKeepsOutputActive)
{
    auto *cmOut = wp_color_manager_v1_get_output(colorManager, clientOutput);
    int changedCount = 0;
    static const wp_color_management_output_v1_listener outListener = {
            [](void *d, wp_color_management_output_v1 *) { ++(*static_cast<int *>(d)); },
    };
    wp_color_management_output_v1_add_listener(cmOut, &outListener, &changedCount);
    ASSERT_GE(pumpRoundtrip(), 0);

    // Transient clear while the wl_output global remains alive must not make it inert.
    compositor.setOutputViews({});
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(changedCount, 0);

    compositor.setOutputViews(
            {{"disp-1", {0, 0, 2560, 1600}, output.scale, "eDP-1", core::ColorDescription::bt2020()}});
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_EQ(changedCount, 1);

    auto *desc = wp_color_management_output_v1_get_image_description(cmOut);
    ImageDescState descState;
    wp_image_description_v1_add_listener(desc, &kDescListener, &descState);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_TRUE(descState.ready);

    wp_image_description_v1_destroy(desc);
    wp_color_management_output_v1_destroy(cmOut);
}

TEST_F(ColorManagementProtocolTest, MaxCllAndMaxFallAreValidatedOnCreate)
{
    // Valid: max_fall <= max_cll.
    auto *okCreator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            okCreator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_image_description_creator_params_v1_set_primaries_named(
            okCreator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_image_description_creator_params_v1_set_max_cll(okCreator, 1000);
    wp_image_description_creator_params_v1_set_max_fall(okCreator, 400);
    auto *okDesc = wp_image_description_creator_params_v1_create(okCreator);
    ImageDescState okState;
    wp_image_description_v1_add_listener(okDesc, &kDescListener, &okState);
    ASSERT_GE(pumpRoundtrip(), 0);
    EXPECT_TRUE(okState.ready);
    wp_image_description_v1_destroy(okDesc);

    // Invalid: max_fall > max_cll raises invalid_luminance.
    auto *badCreator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(
            badCreator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_image_description_creator_params_v1_set_primaries_named(
            badCreator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_image_description_creator_params_v1_set_max_cll(badCreator, 300);
    wp_image_description_creator_params_v1_set_max_fall(badCreator, 500);
    auto *badDesc = wp_image_description_creator_params_v1_create(badCreator);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE));
    wp_image_description_v1_destroy(badDesc);
}

TEST_F(ColorManagementProtocolTest, DuplicateMaxCllRaisesAlreadySet)
{
    auto *creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_max_cll(creator, 1000);
    wp_image_description_creator_params_v1_set_max_cll(creator, 800);
    EXPECT_LT(pumpRoundtrip(), 0);
    uint32_t id = 0;
    const wl_interface *iface = nullptr;
    EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id),
              uint32_t(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET));
    wp_image_description_creator_params_v1_destroy(creator);
}

} // namespace
