// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>

#include "base/dbus.h"
#include "core/main_loop.h"
#include "display/display_configuration_controller.h"
#include "display/display_manager.h"
#include "fake_native_display_delegate.h"
#include "ipc/display_config_service.h"
#include "loop_test_util.h"

using namespace cutefish;
namespace dbus = cutefish::base::dbus;

namespace {

constexpr const char *kService = "org.cutefish.DisplayConfig.ServiceTest";

struct NightLightCall {
    double strength;
    std::chrono::milliseconds duration;
};

struct PowerDelegate : test::FakeNativeDisplayDelegate {
    int powerCalls = 0;

    void setDisplayPower(const std::vector<display::DisplayId>& displays, PowerState state,
                         ConfigureCallback callback) override
    {
        ++powerCalls;
        FakeNativeDisplayDelegate::setDisplayPower(displays, state, std::move(callback));
    }
};

struct TrueToneCall {
    std::array<float, 9> matrix;
    bool enabled;
};

struct Service {
    bool active = false;
    display::DisplayManager manager;
    PowerDelegate delegate;
    display::DisplayConfigurationController controller {&manager, &delegate};
    display::ipc::DisplayConfigService service {&manager, &controller,
                                                dbus::Connection::session(core::mainLoop()),
                                                [this] { return active; }};
    std::optional<NightLightCall> nightLight;
    std::optional<TrueToneCall> trueTone;
    bool trueToneEnabled = false;

    Service()
    {
        service.setNightLightHandler([this](double strength, std::chrono::milliseconds duration) {
            nightLight = NightLightCall {strength, duration};
        });
        service.setTrueToneHandler([this](const std::array<float, 9> &matrix, bool enabled) {
            trueTone = TrueToneCall {matrix, enabled};
            trueToneEnabled = enabled;
        });
        service.setTrueToneEnabledGetter([this] { return trueToneEnabled; });
    }
};

class DisplayConfigServiceTest : public ::testing::Test
{
protected:
    void SetUp() override { ASSERT_NE(client, nullptr); }

    // Waits with the loops running: the service answers from this thread.
    template<typename... Args>
    dbus::Reply call(const char *method, const Args &...arguments)
    {
        dbus::Proxy proxy(client.get(), kService, "/org/cutefish/DisplayConfig1",
                          "org.cutefish.DisplayConfig1");
        std::optional<dbus::Reply> reply;
        auto pending = proxy.callAsync(
                method, [&reply](const dbus::Reply &result) { reply = result; }, arguments...);
        if (!test::runUntil([&reply] { return reply.has_value(); }))
            return {};
        return *reply;
    }

    std::unique_ptr<dbus::Connection> client =
            dbus::Connection::open(dbus::Connection::Bus::Session, core::mainLoop());
};

} // namespace

TEST_F(DisplayConfigServiceTest, NightLightReachesTheCompositorWhileTheSessionIsInactive)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply = call("SetNightLight", 0.5, uint32_t(1000));
    EXPECT_FALSE(reply.isError()) << reply.error().name;
    ASSERT_TRUE(service.nightLight);
    EXPECT_EQ(service.nightLight->strength, 0.5);
    EXPECT_EQ(service.nightLight->duration.count(), 1000);
}

TEST_F(DisplayConfigServiceTest, TheStrengthIsClampedToTheRange)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    call("SetNightLight", 2.5, uint32_t(0));
    ASSERT_TRUE(service.nightLight);
    EXPECT_EQ(service.nightLight->strength, 1.0);
    call("SetNightLight", -1.0, uint32_t(0));
    EXPECT_EQ(service.nightLight->strength, 0.0);
}

TEST_F(DisplayConfigServiceTest, AStrengthThatIsNotANumberIsRefused)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply =
            call("SetNightLight", std::numeric_limits<double>::quiet_NaN(), uint32_t(0));
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.nightLight);
}

TEST_F(DisplayConfigServiceTest, OtherWritesStillNeedTheSessionOnScreen)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply = call("RevertConfiguration", std::string());
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.cutefish.DisplayConfig1.Error.Unauthorized");
}

TEST_F(DisplayConfigServiceTest, DockedLidLeavesExternalOnlyDisplaysPoweredAsTheyWere)
{
    Service service;
    service.active = true;
    display::DisplaySnapshot output;
    output.sessionId = display::DisplayId("external");
    output.connectionType = display::DisplayConnectionType::External;
    output.persistentKey = "edid";
    output.portKey = "port";
    output.connectorName = "DP-1";
    output.devicePath = "/dev/dri/card0";
    output.physicalSizeMm = {600, 340};
    output.modes = {{{1920, 1080}, 60000, 148500, 2200, 1125, 0, "mode", true}};
    ASSERT_TRUE(service.manager.installHardware({"instance", "seat0", 1, {output}}));
    const auto id = output.sessionId;
    ASSERT_TRUE(service.manager.installApplied(
            {"instance", 1, 1, {output},
             {{id, {id}, "DP-1", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, {},
               display::DisplayRotation::Normal, true}}, {}}));
    ASSERT_TRUE(service.service.registerService(kService));

    dbus::Proxy proxy(client.get(), kService, "/org/cutefish/DisplayConfig1",
                      "org.cutefish.DisplayConfig1");
    std::string completed;
    bool succeeded = false;
    auto match = proxy.onSignal("OperationFinished", [&](const dbus::Message &message) {
        bool degraded;
        uint32_t code;
        std::string error;
        std::vector<std::string> affected;
        uint64_t generation, revision;
        EXPECT_TRUE(message.read(completed, succeeded, degraded, code, error, affected,
                                 generation, revision));
    });
    for (bool closed : {true, false}) {
        completed.clear();
        std::string token;
        ASSERT_TRUE(call("SetDockedLidClosed", closed).read(token));
        ASSERT_FALSE(token.empty());
        ASSERT_TRUE(test::runUntil([&] { return completed == token; }));
        EXPECT_TRUE(succeeded);
        EXPECT_EQ(service.delegate.powerCalls, 0);
    }

    EXPECT_FALSE(call("SetDisplayPower", std::vector<std::string>(), uint32_t(0)).isError());
    EXPECT_EQ(service.delegate.powerCalls, 1);
}

TEST_F(DisplayConfigServiceTest, StateKeepsItsSignature)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply = call("GetState");
    ASSERT_FALSE(reply.isError()) << reply.error().name;
    EXPECT_EQ(reply.message().signature(),
              "sstta(sssssssasssiiuuua(iiiiiiubbs))a(ssasiiiiiiiiuub)a(ssui)st");
}

TEST_F(DisplayConfigServiceTest, IntrospectionNamesTheArguments)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    dbus::Proxy introspectable(client.get(), kService, "/org/cutefish/DisplayConfig1",
                               "org.freedesktop.DBus.Introspectable");
    std::optional<dbus::Reply> reply;
    auto pending = introspectable.callAsync(
            "Introspect", [&reply](const dbus::Reply &result) { reply = result; });
    ASSERT_TRUE(test::runUntil([&reply] { return reply.has_value(); }));
    std::string xml;
    ASSERT_TRUE(reply->read(xml)) << reply->error().name;
    for (const char *argument :
         {R"x(type="a(sb(iiiiiiubs)uu)" name="displays" direction="in")x",
          R"x(type="s" name="operationToken" direction="out")x",
          R"x(type="a(sssssssasssiiuuua(iiiiiiubbs))" name="physicalDisplays" direction="out")x",
          R"x(type="t" name="previewDeadlineMs" direction="out")x",
          R"x(type="d" name="strength" direction="in")x",
          R"x(type="as" name="affectedDisplayIds")x", R"x(type="t" name="deadlineMs")x"})
        EXPECT_NE(xml.find(argument), std::string::npos) << argument;
}

TEST_F(DisplayConfigServiceTest, TrueToneMatrixReachesCompositorAndReportsEnabled)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const std::vector<double> bradford = {
        1.0, -0.02, 0.01,
        0.0,  0.92, -0.01,
        0.0,  0.0,  0.80,
    };
    const auto reply = call("SetTrueToneMatrix", bradford, true);
    EXPECT_FALSE(reply.isError()) << reply.error().name;
    ASSERT_TRUE(service.trueTone);
    EXPECT_TRUE(service.trueTone->enabled);
    EXPECT_FLOAT_EQ(service.trueTone->matrix[1], -0.02f);
    EXPECT_FLOAT_EQ(service.trueTone->matrix[8], 0.80f);

    const auto enabledReply = call("GetTrueToneEnabled");
    ASSERT_FALSE(enabledReply.isError()) << enabledReply.error().name;
    bool enabled = false;
    ASSERT_TRUE(enabledReply.read(enabled));
    EXPECT_TRUE(enabled);

    // Disabling resets to identity even if an empty vector is supplied.
    const auto disableReply = call("SetTrueToneMatrix", std::vector<double>{}, false);
    EXPECT_FALSE(disableReply.isError()) << disableReply.error().name;
    EXPECT_FALSE(service.trueTone->enabled);
    EXPECT_FLOAT_EQ(service.trueTone->matrix[0], 1.0f);
    EXPECT_FLOAT_EQ(service.trueTone->matrix[4], 1.0f);
    EXPECT_FLOAT_EQ(service.trueTone->matrix[8], 1.0f);
    EXPECT_FLOAT_EQ(service.trueTone->matrix[1], 0.0f);

    const auto disabledReply = call("GetTrueToneEnabled");
    ASSERT_FALSE(disabledReply.isError()) << disabledReply.error().name;
    ASSERT_TRUE(disabledReply.read(enabled));
    EXPECT_FALSE(enabled);
}

TEST_F(DisplayConfigServiceTest, TrueToneMatrixRejectsInvalidInputs)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    // Wrong size
    auto reply = call("SetTrueToneMatrix", std::vector<double>{1.0, 0.0, 0.0}, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);

    // NaN
    std::vector<double> withNan = {1, 0, 0, 0, std::numeric_limits<double>::quiet_NaN(), 0, 0, 0, 1};
    reply = call("SetTrueToneMatrix", withNan, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);

    // Inf
    std::vector<double> withInf = {1, 0, 0, 0, std::numeric_limits<double>::infinity(), 0, 0, 0, 1};
    reply = call("SetTrueToneMatrix", withInf, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);

    // Out of [-4.0, 4.0]
    std::vector<double> outOfRange = {4.5, 0, 0, 0, 1, 0, 0, 0, 1};
    reply = call("SetTrueToneMatrix", outOfRange, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);

    // All rows dark
    std::vector<double> tooDark = {0.005, 0, 0, 0, 0.005, 0, 0, 0, 0.005};
    reply = call("SetTrueToneMatrix", tooDark, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);

    // Single collapsed channel row (< 0.05) must also be rejected
    std::vector<double> collapsedBlue = {1.0, 0, 0, 0, 1.0, 0, 0, 0, 0.01};
    reply = call("SetTrueToneMatrix", collapsedBlue, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);

    // Negative row sum with positive elements must be rejected
    std::vector<double> negativeRow = {1.0, 0, 0, 0, 1.0, 0, -0.5, 0, 0.4};
    reply = call("SetTrueToneMatrix", negativeRow, true);
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.trueTone);
}
