// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/display_mode_switch.h"

#include <algorithm>
#include <set>
#include <vector>

#include "display/display_configuration_validator.h"
#include "display/recommended_scale.h"

namespace cutefish::display {

namespace {

bool isInternalDisplay(const DisplaySnapshot &display)
{
    return display.connectionType == DisplayConnectionType::Internal;
}

bool isExternalDisplay(const DisplaySnapshot &display)
{
    return display.connectionType == DisplayConnectionType::External;
}

const DisplaySnapshot *findPhysical(const HardwareSnapshot &hardware, const DisplayId &id)
{
    for (const auto &display : hardware.displays) {
        if (display.sessionId == id)
            return &display;
    }
    return nullptr;
}

const DisplaySnapshot *findAppliedPhysical(const AppliedConfiguration &applied, const DisplayId &id)
{
    for (const auto &display : applied.physicalDisplays) {
        if (display.sessionId == id)
            return &display;
    }
    return nullptr;
}

const LogicalDisplay *findLogicalForDestination(const AppliedConfiguration &applied,
                                                const DisplayId &id)
{
    for (const auto &logical : applied.logicalDisplays) {
        if (logical.hasDestination(id))
            return &logical;
    }
    return nullptr;
}

std::optional<DisplayMode> pickMode(const DisplaySnapshot &physical,
                                    const AppliedConfiguration &applied)
{
    if (const auto *previous = findAppliedPhysical(applied, physical.sessionId);
        previous && previous->currentMode) {
        const std::string key = previous->currentMode->stableKey();
        for (const auto &candidate : physical.modes) {
            if (candidate.stableKey() == key)
                return candidate;
        }
    }
    if (physical.nativeMode)
        return physical.nativeMode;
    if (physical.currentMode)
        return physical.currentMode;
    if (!physical.modes.empty())
        return physical.modes.front();
    return std::nullopt;
}

} // namespace

const char *externalDisplayModeName(ExternalDisplayMode mode)
{
    switch (mode) {
    case ExternalDisplayMode::InternalOnly:
        return "internal-only";
    case ExternalDisplayMode::Mirror:
        return "mirror";
    case ExternalDisplayMode::Extend:
        return "extend";
    case ExternalDisplayMode::ExternalOnly:
        return "external-only";
    }
    return "extend";
}

std::optional<ExternalDisplayMode> externalDisplayModeFromName(std::string_view name)
{
    if (name == "internal-only")
        return ExternalDisplayMode::InternalOnly;
    if (name == "mirror")
        return ExternalDisplayMode::Mirror;
    if (name == "extend")
        return ExternalDisplayMode::Extend;
    if (name == "external-only")
        return ExternalDisplayMode::ExternalOnly;
    return std::nullopt;
}

ExternalDisplayMode nextExternalDisplayMode(ExternalDisplayMode current)
{
    switch (current) {
    case ExternalDisplayMode::Extend:
        return ExternalDisplayMode::Mirror;
    case ExternalDisplayMode::Mirror:
        return ExternalDisplayMode::ExternalOnly;
    case ExternalDisplayMode::ExternalOnly:
        return ExternalDisplayMode::InternalOnly;
    case ExternalDisplayMode::InternalOnly:
        return ExternalDisplayMode::Extend;
    }
    return ExternalDisplayMode::Extend;
}

bool hasInternalAndExternalDisplays(const HardwareSnapshot &hardware)
{
    bool hasInternal = false;
    bool hasExternal = false;
    for (const auto &display : hardware.displays) {
        hasInternal |= isInternalDisplay(display);
        hasExternal |= isExternalDisplay(display);
    }
    return hasInternal && hasExternal;
}

std::optional<ExternalDisplayMode>
currentExternalDisplayMode(const HardwareSnapshot &hardware, const AppliedConfiguration &applied)
{
    if (!hasInternalAndExternalDisplays(hardware))
        return std::nullopt;

    bool anyInternalEnabled = false;
    bool anyExternalEnabled = false;
    int enabledCount = 0;
    for (const auto &display : hardware.displays) {
        if (!findLogicalForDestination(applied, display.sessionId))
            continue;
        ++enabledCount;
        if (isInternalDisplay(display))
            anyInternalEnabled = true;
        else if (isExternalDisplay(display))
            anyExternalEnabled = true;
    }

    if (enabledCount == 0)
        return std::nullopt;
    if (anyInternalEnabled && !anyExternalEnabled)
        return ExternalDisplayMode::InternalOnly;
    if (!anyInternalEnabled && anyExternalEnabled)
        return ExternalDisplayMode::ExternalOnly;
    if (anyInternalEnabled && anyExternalEnabled) {
        if (applied.logicalDisplays.size() == 1
            && int(applied.logicalDisplays.front().destinations.size()) == enabledCount) {
            return ExternalDisplayMode::Mirror;
        }
        if (int(applied.logicalDisplays.size()) == enabledCount)
            return ExternalDisplayMode::Extend;
    }
    return std::nullopt;
}

std::optional<DisplayConfiguration>
buildExternalDisplayConfiguration(const HardwareSnapshot &hardware,
                                  const AppliedConfiguration &applied,
                                  ExternalDisplayMode mode)
{
    if (!hardware.isValid() || !hasInternalAndExternalDisplays(hardware))
        return std::nullopt;

    DisplayConfiguration config;
    config.base = {hardware.compositorInstanceId, hardware.topologyGeneration, applied.revision};

    std::vector<DisplayId> enabledIds;
    std::vector<DisplayId> internalIds;
    std::vector<DisplayId> externalIds;
    for (const auto &physical : hardware.displays) {
        const bool isInternal = isInternalDisplay(physical);
        const bool isExternal = isExternalDisplay(physical);
        bool enabled = false;
        switch (mode) {
        case ExternalDisplayMode::InternalOnly:
            enabled = isInternal;
            break;
        case ExternalDisplayMode::ExternalOnly:
            enabled = isExternal;
            break;
        case ExternalDisplayMode::Mirror:
        case ExternalDisplayMode::Extend:
            enabled = isInternal || isExternal;
            break;
        }

        const auto selectedMode = pickMode(physical, applied);
        if (!selectedMode)
            return std::nullopt;

        if (mode == ExternalDisplayMode::Mirror && enabled
            && !physical.capabilities.testFlag(DisplayCapability::SoftwareMirror)) {
            return std::nullopt;
        }

        const LogicalDisplay *previous = findLogicalForDestination(applied, physical.sessionId);
        const compositor::OutputScale scale = previous && previous->scale.numerator() > 0
                ? previous->scale
                : recommendedScale(physical);
        const DisplayRotation rotation = previous ? previous->rotation : DisplayRotation::Normal;

        config.displays.push_back({physical.sessionId, enabled, *selectedMode, scale, rotation});
        if (enabled) {
            enabledIds.push_back(physical.sessionId);
            if (isInternal)
                internalIds.push_back(physical.sessionId);
            else if (isExternal)
                externalIds.push_back(physical.sessionId);
        }
    }

    if (enabledIds.empty())
        return std::nullopt;

    // Pick a sensible primary display matching Windows/macOS behavior:
    // keep the current primary if it stays enabled; otherwise prefer internal
    // (or external for ExternalOnly).
    for (const auto &logical : applied.logicalDisplays) {
        if (logical.primary && std::ranges::find(enabledIds, logical.id) != enabledIds.end()) {
            config.primary = logical.id;
            break;
        }
    }
    if (!config.primary.isValid()) {
        if (mode == ExternalDisplayMode::ExternalOnly && !externalIds.empty())
            config.primary = externalIds.front();
        else if (!internalIds.empty())
            config.primary = internalIds.front();
        else
            config.primary = enabledIds.front();
    }

    if (mode == ExternalDisplayMode::Mirror && enabledIds.size() > 1) {
        std::vector<DisplayId> group;
        group.push_back(config.primary);
        for (const auto &id : enabledIds) {
            if (id != config.primary)
                group.push_back(id);
        }
        config.mirrorGroups.push_back(std::move(group));
    } else if (enabledIds.size() > 1) {
        std::set<DisplayId> enabledSet(enabledIds.begin(), enabledIds.end());
        std::vector<DisplayPlacement> keptPlacements;
        for (const auto &placement : applied.placements) {
            if (enabledSet.contains(placement.display) && enabledSet.contains(placement.parent))
                keptPlacements.push_back(placement);
        }
        // Preserve existing arrangement only when every enabled display already
        // has its own logical view and placement edge.
        if (keptPlacements.size() == enabledIds.size() - 1) {
            config.placements = std::move(keptPlacements);
            if (DisplayConfigurationValidator::validateExtended(hardware, applied.revision, config)
                        .succeeded) {
                return config;
            }
            config.placements.clear();
        }
        DisplayId parent = config.primary;
        // Chain internal displays first (if any), then external displays to the right.
        std::vector<DisplayId> ordered;
        for (const auto &id : internalIds) {
            if (id != config.primary)
                ordered.push_back(id);
        }
        for (const auto &id : externalIds) {
            if (id != config.primary)
                ordered.push_back(id);
        }
        for (const auto &id : enabledIds) {
            if (id != config.primary && std::ranges::find(ordered, id) == ordered.end())
                ordered.push_back(id);
        }
        for (const auto &id : ordered) {
            config.placements.push_back({id, parent, LayoutEdge::Right, 0});
            parent = id;
        }
    }

    // Sanity check the generated configuration so callers get a clear failure
    // instead of a surprising validator error later.
    for (const auto &id : enabledIds) {
        if (!findPhysical(hardware, id))
            return std::nullopt;
    }
    if (!DisplayConfigurationValidator::validateExtended(hardware, applied.revision, config)
                 .succeeded) {
        return std::nullopt;
    }
    return config;
}

} // namespace cutefish::display
