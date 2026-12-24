// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "display/display_configuration_controller.h"
#include "display/display_configuration_validator.h"
#include "display/display_mode_switch.h"

using namespace cutefish;
using namespace cutefish::display;

namespace {

DisplayMode makeMode(base::Size size, int refreshMilliHz = 60000)
{
    return {size, refreshMilliHz, 148500, size.width() + 100, size.height() + 50, 0, "mode", true};
}

DisplaySnapshot makeDisplay(const char *id, const char *connector, const char *devicePath,
                            DisplayConnectionType type, base::Size size,
                            bool softwareMirror = true)
{
    DisplaySnapshot snap;
    snap.sessionId = DisplayId(id);
    snap.persistentKey = "edid:" + std::string(id);
    snap.portKey = std::string(devicePath) + "/" + connector;
    snap.connectorName = connector;
    snap.devicePath = devicePath;
    snap.physicalSizeMm = {520, 300};
    snap.connectionType = type;
    snap.capabilities = DisplayCapability::Scale | DisplayCapability::Rotation
            | DisplayCapability::Power
            | (softwareMirror ? DisplayCapabilities(DisplayCapability::SoftwareMirror)
                              : DisplayCapabilities());
    snap.modes = {makeMode(size)};
    snap.currentMode = snap.modes.front();
    snap.nativeMode = snap.modes.front();
    return snap;
}

AppliedConfiguration makeApplied(const HardwareSnapshot &hw,
                                 const DisplayConfiguration &config, uint64_t revision = 1)
{
    const auto validated = DisplayConfigurationValidator::validateExtended(hw, revision - 1, config);
    EXPECT_TRUE(validated.succeeded) << validated.error.message;
    AppliedConfiguration applied;
    applied.compositorInstanceId = hw.compositorInstanceId;
    applied.topologyGeneration = hw.topologyGeneration;
    applied.revision = revision;
    applied.physicalDisplays = hw.displays;
    applied.placements = validated.normalized.placements;
    for (const auto &request : validated.normalized.displays) {
        if (!request.enabled)
            continue;
        bool destinationOnly = false;
        std::vector<DisplayId> destinations {request.display};
        for (const auto &group : validated.normalized.mirrorGroups) {
            if (group.front() == request.display)
                destinations = group;
            else if (std::find(group.begin() + 1, group.end(), request.display) != group.end())
                destinationOnly = true;
        }
        if (destinationOnly)
            continue;
        const auto bounds = validated.logicalBounds.at(request.display);
        applied.logicalDisplays.push_back(
                {request.display, destinations, request.display.value(), bounds, bounds,
                 request.scale, request.rotation, request.display == validated.normalized.primary});
    }
    return applied;
}

HardwareSnapshot hybridTripleGpuHardware()
{
    return {"instance",
            "seat0",
            1,
            {makeDisplay("edp", "eDP-1", "/dev/dri/card0", DisplayConnectionType::Internal,
                         {1920, 1080}),
             makeDisplay("usbc", "DP-1", "/dev/dri/card0", DisplayConnectionType::External,
                         {2560, 1440}),
             makeDisplay("hdmi", "card1-HDMI-A-1", "/dev/dri/card1", DisplayConnectionType::External,
                         {1920, 1080})}};
}

AppliedConfiguration extendedTripleApplied(const HardwareSnapshot &hw)
{
    DisplayConfiguration config;
    config.base = {hw.compositorInstanceId, hw.topologyGeneration, 0};
    for (const auto &d : hw.displays)
        config.displays.push_back({d.sessionId, true, d.modes.front(), {}, DisplayRotation::Normal});
    config.primary = DisplayId("edp");
    config.placements = {{DisplayId("usbc"), DisplayId("edp"), LayoutEdge::Right, 0},
                         {DisplayId("hdmi"), DisplayId("usbc"), LayoutEdge::Right, 0}};
    return makeApplied(hw, config, 1);
}

} // namespace

TEST(DisplayModeSwitch, NameRoundTripAndCycleOrder)
{
    EXPECT_EQ(externalDisplayModeFromName("internal-only"), ExternalDisplayMode::InternalOnly);
    EXPECT_EQ(externalDisplayModeFromName("mirror"), ExternalDisplayMode::Mirror);
    EXPECT_EQ(externalDisplayModeFromName("extend"), ExternalDisplayMode::Extend);
    EXPECT_EQ(externalDisplayModeFromName("external-only"), ExternalDisplayMode::ExternalOnly);
    EXPECT_FALSE(externalDisplayModeFromName("invalid").has_value());

    EXPECT_EQ(nextExternalDisplayMode(ExternalDisplayMode::Extend), ExternalDisplayMode::Mirror);
    EXPECT_EQ(nextExternalDisplayMode(ExternalDisplayMode::Mirror),
              ExternalDisplayMode::ExternalOnly);
    EXPECT_EQ(nextExternalDisplayMode(ExternalDisplayMode::ExternalOnly),
              ExternalDisplayMode::InternalOnly);
    EXPECT_EQ(nextExternalDisplayMode(ExternalDisplayMode::InternalOnly),
              ExternalDisplayMode::Extend);
}

TEST(DisplayModeSwitch, SingleDisplayCannotSwitch)
{
    HardwareSnapshot hw {"instance",
                         "seat0",
                         1,
                         {makeDisplay("edp", "eDP-1", "/dev/dri/card0",
                                      DisplayConnectionType::Internal, {1920, 1080})}};
    DisplayConfiguration config;
    config.base = {"instance", 1, 0};
    config.displays.push_back({DisplayId("edp"), true, hw.displays.front().modes.front(), {},
                               DisplayRotation::Normal});
    config.primary = DisplayId("edp");
    const auto applied = makeApplied(hw, config, 1);

    EXPECT_FALSE(hasInternalAndExternalDisplays(hw));
    EXPECT_FALSE(currentExternalDisplayMode(hw, applied).has_value());
    EXPECT_FALSE(buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::Mirror));
}

TEST(DisplayModeSwitch, SwitchesAllModesAcrossHybridIgpuAndDgpuOutputs)
{
    const HardwareSnapshot hw = hybridTripleGpuHardware();
    EXPECT_TRUE(hasInternalAndExternalDisplays(hw));

    AppliedConfiguration applied = extendedTripleApplied(hw);
    EXPECT_EQ(currentExternalDisplayMode(hw, applied), ExternalDisplayMode::Extend);

    // Extend -> Mirror across iGPU (eDP-1, DP-1) and dGPU (card1-HDMI-A-1)
    const auto mirrorCfg =
            buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::Mirror);
    ASSERT_TRUE(mirrorCfg);
    EXPECT_EQ(mirrorCfg->primary, DisplayId("edp"));
    ASSERT_EQ(mirrorCfg->mirrorGroups.size(), 1u);
    EXPECT_EQ(mirrorCfg->mirrorGroups.front().size(), 3u);
    EXPECT_EQ(mirrorCfg->mirrorGroups.front().front(), DisplayId("edp"));
    applied = makeApplied(hw, *mirrorCfg, 2);
    EXPECT_EQ(currentExternalDisplayMode(hw, applied), ExternalDisplayMode::Mirror);

    // Mirror -> ExternalOnly (both USB-C on iGPU and HDMI on dGPU stay enabled, eDP disabled)
    const auto externalCfg =
            buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::ExternalOnly);
    ASSERT_TRUE(externalCfg);
    EXPECT_TRUE(externalCfg->mirrorGroups.empty());
    EXPECT_NE(externalCfg->primary, DisplayId("edp"));
    for (const auto &req : externalCfg->displays) {
        if (req.display == DisplayId("edp"))
            EXPECT_FALSE(req.enabled);
        else
            EXPECT_TRUE(req.enabled);
    }
    applied = makeApplied(hw, *externalCfg, 3);
    EXPECT_EQ(currentExternalDisplayMode(hw, applied), ExternalDisplayMode::ExternalOnly);

    // ExternalOnly -> InternalOnly (only eDP-1 enabled, both externals disabled)
    const auto internalCfg =
            buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::InternalOnly);
    ASSERT_TRUE(internalCfg);
    EXPECT_EQ(internalCfg->primary, DisplayId("edp"));
    for (const auto &req : internalCfg->displays)
        EXPECT_EQ(req.enabled, req.display == DisplayId("edp"));
    applied = makeApplied(hw, *internalCfg, 4);
    EXPECT_EQ(currentExternalDisplayMode(hw, applied), ExternalDisplayMode::InternalOnly);

    // InternalOnly -> Extend (all 3 displays enabled again)
    const auto extendCfg =
            buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::Extend);
    ASSERT_TRUE(extendCfg);
    EXPECT_TRUE(extendCfg->mirrorGroups.empty());
    EXPECT_EQ(extendCfg->primary, DisplayId("edp"));
    EXPECT_EQ(extendCfg->placements.size(), 2u);
    for (const auto &req : extendCfg->displays)
        EXPECT_TRUE(req.enabled);
    applied = makeApplied(hw, *extendCfg, 5);
    EXPECT_EQ(currentExternalDisplayMode(hw, applied), ExternalDisplayMode::Extend);
}

TEST(DisplayModeSwitch, RefusesMirrorWhenOutputLacksCapability)
{
    HardwareSnapshot hw {
            "instance",
            "seat0",
            1,
            {makeDisplay("edp", "eDP-1", "/dev/dri/card0", DisplayConnectionType::Internal,
                         {1920, 1080}, true),
             makeDisplay("hdmi", "card1-HDMI-A-1", "/dev/dri/card1",
                         DisplayConnectionType::External, {1920, 1080}, false)}};
    DisplayConfiguration config;
    config.base = {"instance", 1, 0};
    for (const auto &d : hw.displays)
        config.displays.push_back({d.sessionId, true, d.modes.front(), {}, DisplayRotation::Normal});
    config.primary = DisplayId("edp");
    config.placements = {{DisplayId("hdmi"), DisplayId("edp"), LayoutEdge::Right, 0}};
    const auto applied = makeApplied(hw, config, 1);

    EXPECT_FALSE(buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::Mirror));
    EXPECT_TRUE(buildExternalDisplayConfiguration(hw, applied, ExternalDisplayMode::ExternalOnly));
}
