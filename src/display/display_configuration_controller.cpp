// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/display/resolution_notification_controller.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "display/display_configuration_controller.h"

#include <algorithm>
#include <chrono>

#include "base/auto_reset.h"
#include "base/uuid.h"
#include "core/main_loop.h"

namespace cutefish::display {
namespace {

const DisplaySnapshot *snapshotForId(const HardwareSnapshot &hardware, const DisplayId &id)
{
    for (const auto &display : hardware.displays) {
        if (display.sessionId == id)
            return &display;
    }
    return nullptr;
}

} // namespace

DisplayConfigurationController::DisplayConfigurationController(DisplayManager *manager,
                                                               NativeDisplayDelegate *delegate,
                                                               DisplayPreferences preferences)
    : m_manager(manager)
    , m_delegate(delegate)
    , m_configurator(delegate)
    , m_preferences(std::move(preferences))
    , m_previewTimer(core::mainLoop())
{
    m_previewTimer.setSingleShot(true);
    m_previewTimer.onTimeout = [this] {
        startRevert(DisplayErrorCode::Cancelled, "Display preview timed out");
    };
    m_hardwareInvalidated = m_delegate->hardwareInvalidated.connect(
            [this](uint64_t generation) { hardwareInvalidated(generation); });
}

std::string DisplayConfigurationController::nextToken(const char *prefix) const
{
    return std::string(prefix) + '-' + base::Uuid::generate().toString();
}

void DisplayConfigurationController::finish(const std::string &operationToken,
                                            ConfigurationResult result)
{
    m_operationActive = false;
    operationFinished(operationToken, std::move(result));
}

void DisplayConfigurationController::setPowerLayoutConfirmed(bool confirmed)
{
    if (m_powerLayoutConfirmed == confirmed)
        return;
    m_powerLayoutConfirmed = confirmed;
    powerAuthorityChanged();
}

bool DisplayConfigurationController::samePublishedLayout(const AppliedConfiguration &configuration) const
{
    const auto &current = m_manager->applied();
    return current && current->compositorInstanceId == configuration.compositorInstanceId
            && current->topologyGeneration == configuration.topologyGeneration
            && current->revision == configuration.revision;
}

std::string DisplayConfigurationController::test(const DisplayConfiguration &request)
{
    const std::string token = nextToken("test");
    if (m_operationActive || m_preview || m_manager->isPublishing() || m_topologyPending) {
        operationFinished(
                token,
                {false,
                 false,
                 {DisplayErrorCode::Busy, "A display preview is active", {}},
                 std::nullopt});
        return token;
    }
    if (!m_manager->hardware()) {
        finish(token,
               {false,
                false,
                {DisplayErrorCode::Unavailable, "No display hardware state", {}},
                std::nullopt});
        return token;
    }
    m_operationActive = true;
    const uint64_t revision = m_manager->applied() ? m_manager->applied()->revision : 0;
    auto exact = request;
    exact.allowModeFallback = false;
    m_configurator.test(*m_manager->hardware(), revision, exact,
                        [this, token](ConfigurationResult result) mutable {
                            finish(token, std::move(result));
                        });
    return token;
}

std::string DisplayConfigurationController::apply(const DisplayConfiguration &request,
                                              const std::string &owner, int timeoutMs)
{
    const std::string operationToken = nextToken("apply");
    if (m_operationActive || m_preview || m_manager->isPublishing()
        || (m_topologyPending && owner != "topology")) {
        operationFinished(
                operationToken,
                {false,
                 false,
                 {DisplayErrorCode::Busy, "A display transaction is active", {}},
                 std::nullopt});
        return operationToken;
    }
    if (!m_manager->hardware() || !m_manager->applied()) {
        finish(operationToken,
               {false,
                false,
                {DisplayErrorCode::Unavailable, "No applied display state", {}},
                std::nullopt});
        return operationToken;
    }
    const auto hardware = *m_manager->hardware();
    const auto previous = *m_manager->applied();
    auto exactRequest = request;
    exactRequest.allowModeFallback = owner == "topology" && timeoutMs < 0;
    const auto validated = DisplayConfigurationValidator::validateExtended(
            hardware, previous.revision, exactRequest);
    if (!validated.succeeded) {
        finish(operationToken, {false, false, validated.error, std::nullopt});
        return operationToken;
    }

    m_operationActive = true;
    const bool previousConfirmed = m_powerLayoutConfirmed;
    const auto epoch = m_hardwareEpoch;
    setPowerLayoutConfirmed(false);
    m_configurator.apply(
            hardware, previous.revision, validated.normalized,
            [this, operationToken, owner, hardware, previous, validated, timeoutMs,
             previousConfirmed, epoch](ConfigurationResult result) mutable {
                if (!result.succeeded) {
                    // Native test/preparation failure or a compensated commit
                    // keeps the exact prior layout. Stale/unavailable/failed
                    // compensation is not proof, even if it was once published.
                    const auto code = result.error.code;
                    const bool preserves = code == DisplayErrorCode::TestFailed
                            || code == DisplayErrorCode::CommitFailed
                            || code == DisplayErrorCode::ResourceExhausted
                            || code == DisplayErrorCode::UnsupportedMode;
                    if (preserves && previousConfirmed && epoch == m_hardwareEpoch
                        && samePublishedLayout(previous))
                        setPowerLayoutConfirmed(true);
                    finish(operationToken, std::move(result));
                    return;
                }
                const auto selected = result.selected
                        ? DisplayConfigurationValidator::validateExtended(
                                  hardware, previous.revision, *result.selected)
                        : validated;
                if (!selected.succeeded) {
                    finish(operationToken, {false, false, selected.error, std::nullopt});
                    return;
                }
                AppliedConfiguration applied = result.selected
                        ? makeApplied(hardware, selected, previous.revision + 1)
                        : result.applied.value_or(
                                  makeApplied(hardware, selected, previous.revision + 1));
                if (applied.revision <= previous.revision)
                    applied.revision = previous.revision + 1;
                if (timeoutMs < 0) {
                    DisplayError error;
                    if (!m_manager->installApplied(applied, &error))
                        finish(operationToken, {false, false, error, std::nullopt});
                    else {
                        result.applied = applied;
                        if (epoch != m_hardwareEpoch || !samePublishedLayout(applied)) {
                            result.succeeded = false;
                            result.error = {
                                    DisplayErrorCode::StaleConfiguration,
                                    "Hardware changed during recovery publication",
                                    {}};
                        } else {
                            setPowerLayoutConfirmed(true);
                        }
                        finish(operationToken, std::move(result));
                    }
                    return;
                }
                Preview preview;
                preview.token = nextToken("preview");
                preview.owner = owner;
                preview.requested = validated.normalized;
                preview.rollbackApplied = previous;
                preview.appliedRevision = applied.revision;
                preview.rollbackLayoutConfirmed = previousConfirmed;
                preview.rollbackRequest = makeRequest(hardware, previous);
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch());
                preview.deadlineMs = now.count() + std::max(1, timeoutMs);
                m_preview = std::move(preview);
                DisplayError error;
                if (!m_manager->installApplied(applied, &error)) {
                    m_operationActive = false;
                    startRevert(error.code, error.message, operationToken);
                    return;
                }
                if (epoch != m_hardwareEpoch) {
                    m_preview.reset();
                    finish(operationToken,
                           {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware changed during publication",
                             {}},
                            applied});
                    return;
                }
                if (timeoutMs == 0) {
                    if (!m_preferences.save(hardware, validated.normalized, &error)) {
                        m_operationActive = false;
                        startRevert(error.code, error.message, operationToken);
                        return;
                    }
                    m_preview.reset();
                    result.applied = applied;
                    if (epoch == m_hardwareEpoch && samePublishedLayout(applied))
                        setPowerLayoutConfirmed(true);
                    finish(operationToken, std::move(result));
                    return;
                }
                m_previewTimer.start(std::chrono::milliseconds(std::max(1, timeoutMs)));
                result.applied = applied;
                m_operationActive = false;
                previewChanged(m_preview->token, m_preview->deadlineMs);
                operationFinished(operationToken, std::move(result));
            });
    return operationToken;
}

void DisplayConfigurationController::confirm(const std::string &token, const std::string &owner)
{
    const std::string operationToken = nextToken("confirm");
    if (!m_preview || m_preview->token != token || m_preview->owner != owner) {
        operationFinished(operationToken,
                               {false,
                                false,
                                {DisplayErrorCode::Cancelled,
                                 "The preview token is not owned by this client",
                                 {}},
                                std::nullopt});
        return;
    }
    if (m_operationActive) {
        operationFinished(operationToken,
                          {false,
                           false,
                           {DisplayErrorCode::Busy, "The display preview is being reverted", {}},
                           std::nullopt});
        return;
    }
    // Keep the same transaction guard until persistence and both authority
    // and preview notifications complete. After reset, a synchronous observer
    // must not begin another apply before finish() clears the guard.
    m_operationActive = true;
    const auto &published = m_manager->applied();
    const bool exact = published && m_manager->hardware()
            && published->compositorInstanceId == m_preview->rollbackApplied.compositorInstanceId
            && published->topologyGeneration == m_preview->rollbackApplied.topologyGeneration
            && published->revision == m_preview->appliedRevision
            && published->topologyGeneration == m_manager->hardware()->topologyGeneration;
    if (!exact) {
        finish(operationToken,
               {false, false, {DisplayErrorCode::StaleConfiguration,
                               "Published layout does not match the preview", {}}, std::nullopt});
        return;
    }
    DisplayError error;
    if (!m_preferences.save(*m_manager->hardware(), m_preview->requested, &error)) {
        finish(operationToken, {false, false, error, std::nullopt});
        return;
    }
    m_previewTimer.stop();
    m_preview.reset();
    setPowerLayoutConfirmed(true);
    previewChanged({}, 0);
    finish(operationToken, {true, false, {}, m_manager->applied()});
}

void DisplayConfigurationController::revert(const std::string &token, const std::string &owner)
{
    if (!m_preview || m_preview->token != token || m_preview->owner != owner) {
        operationFinished(nextToken("revert"),
                               {false,
                                false,
                                {DisplayErrorCode::Cancelled,
                                 "The preview token is not owned by this client",
                                 {}},
                                std::nullopt});
        return;
    }
    startRevert(DisplayErrorCode::Cancelled, "Display preview reverted");
}

void DisplayConfigurationController::startRevert(DisplayErrorCode reason, std::string message,
                                                 std::string failedOperation)
{
    if (!m_preview || m_operationActive)
        return;
    m_previewTimer.stop();
    const std::string operationToken =
            failedOperation.empty() ? nextToken("revert") : failedOperation;
    Preview preview = *m_preview;
    m_operationActive = true;
    const auto hardware = m_manager->hardware();
    if (!hardware || hardware->topologyGeneration != preview.rollbackApplied.topologyGeneration) {
        m_preview.reset();
        previewChanged({}, 0);
        finish(operationToken,
               {false,
                false,
                {DisplayErrorCode::RevertFailed,
                 "Display topology changed during preview",
                 {}},
                std::nullopt});
        return;
    }
    const uint64_t revision = m_manager->applied() ? m_manager->applied()->revision : 0;
    preview.rollbackRequest.base.appliedRevision = revision;
    m_configurator.apply(
            *hardware, revision, preview.rollbackRequest,
            [this, operationToken, preview, reason, failedOperation, epoch = m_hardwareEpoch,
             message = std::move(message)](ConfigurationResult result) mutable {
                m_preview.reset();
                previewChanged({}, 0);
                if (!result.succeeded) {
                    result.error.code = DisplayErrorCode::RevertFailed;
                    finish(operationToken, std::move(result));
                    return;
                }
                AppliedConfiguration restored = preview.rollbackApplied;
                restored.revision = m_manager->applied() ? m_manager->applied()->revision + 1
                                                         : restored.revision + 1;
                DisplayError publishError;
                if (!m_manager->installApplied(restored, &publishError)) {
                    finish(operationToken, {false, false, publishError, std::nullopt});
                    return;
                }
                if (preview.rollbackLayoutConfirmed && epoch == m_hardwareEpoch
                    && samePublishedLayout(restored))
                    setPowerLayoutConfirmed(true);
                finish(operationToken,
                       {failedOperation.empty(), false, {reason, message, {}}, restored});
            });
}

std::string DisplayConfigurationController::setPower(const std::vector<DisplayId> &displays,
                                                 NativeDisplayDelegate::PowerState state)
{
    const std::string token = nextToken("power");
    if (m_operationActive || m_preview || m_manager->isPublishing() || m_topologyPending) {
        operationFinished(
                token,
                {false,
                 false,
                 {DisplayErrorCode::Busy, "A display transaction is active", {}},
                 std::nullopt});
        return token;
    }
    m_operationActive = true;
    m_delegate->setDisplayPower(displays, state, [this, token](ConfigurationResult result) mutable {
        finish(token, std::move(result));
    });
    return token;
}

std::optional<ConfigurationResult> DisplayConfigurationController::tryInternalPower(
        const std::function<ConfigurationResult()> &operation)
{
    if (!operation || m_operationActive || m_preview || m_manager->isPublishing() || !powerLayoutStable()
        || !m_manager->applied() || m_manager->applied()->logicalDisplays.empty())
        return std::nullopt;
    base::AutoReset<bool> active(m_operationActive, true);
    return operation();
}

void DisplayConfigurationController::ownerDisconnected(const std::string &owner)
{
    if (m_preview && m_preview->owner == owner)
        startRevert(DisplayErrorCode::Cancelled, "Display client disconnected");
}

void DisplayConfigurationController::hardwareInvalidated(uint64_t)
{
    ++m_hardwareEpoch;
    setPowerLayoutConfirmed(false);
    m_previewTimer.stop();
    if (m_preview) {
        m_preview.reset();
        previewChanged({}, 0);
    }
}

std::string DisplayConfigurationController::previewToken() const
{
    return m_preview ? m_preview->token : std::string();
}

AppliedConfiguration
DisplayConfigurationController::makeApplied(const HardwareSnapshot &hardware,
                                            const DisplayConfigurationValidator::Result &validated,
                                            uint64_t revision)
{
    AppliedConfiguration applied;
    applied.compositorInstanceId = hardware.compositorInstanceId;
    applied.topologyGeneration = hardware.topologyGeneration;
    applied.revision = revision;
    applied.physicalDisplays = hardware.displays;
    for (auto &physical : applied.physicalDisplays) {
        for (const auto &request : validated.normalized.displays) {
            if (request.display == physical.sessionId)
                physical.currentMode = request.enabled ? std::optional(request.mode) : std::nullopt;
        }
    }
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
        const auto found = validated.logicalBounds.find(request.display);
        const base::Rect bounds =
                found == validated.logicalBounds.end() ? base::Rect() : found->second;
        const auto *physical = snapshotForId(hardware, request.display);
        applied.logicalDisplays.push_back(
                {request.display, destinations,
                 physical ? physical->connectorName : request.display.value(), bounds, bounds,
                 request.scale, request.rotation, request.display == validated.normalized.primary});
    }
    return applied;
}

DisplayConfiguration
DisplayConfigurationController::makeRequest(const HardwareSnapshot &hardware,
                                            const AppliedConfiguration &applied)
{
    DisplayConfiguration result;
    result.base = {hardware.compositorInstanceId, hardware.topologyGeneration, applied.revision};
    for (const auto &physical : applied.physicalDisplays) {
        const LogicalDisplay *logical = nullptr;
        for (const auto &candidate : applied.logicalDisplays) {
            if (candidate.hasDestination(physical.sessionId)) {
                logical = &candidate;
                break;
            }
        }
        const auto mode = physical.currentMode ? physical.currentMode : physical.nativeMode;
        if (!mode)
            continue;
        result.displays.push_back({physical.sessionId, logical != nullptr, *mode,
                                   logical ? logical->scale : compositor::OutputScale(),
                                   logical ? logical->rotation : DisplayRotation::Normal});
        if (logical && logical->primary)
            result.primary = logical->destinations.front();
    }
    result.placements = applied.placements;
    for (const auto &logical : applied.logicalDisplays) {
        if (logical.destinations.size() > 1)
            result.mirrorGroups.push_back(logical.destinations);
    }
    return result;
}

} // namespace cutefish::display
