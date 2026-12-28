// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/display_runtime.h"
#include "backend/drm/drm_backend.h"
#include "backend/drm/drm_mode_fallback_planner.h"
#include "backend/drm/drm_output.h"
#include "backend/drm/drm_selection.h"
#include "backend/session/session.h"
#include "base/strings.h"
#include "compositor/compositor.h"
#include "compositor/output.h"
#include "compositor/surface.h"
#include "core/logging.h"
#include "cursor/cursor.h"
#include "cursor/output_cursor_router.h"
#include "display/display_configuration_validator.h"
#include "display/display_manager.h"
#include "display/display_preferences.h"
#include "display/startup_refresh_trial.h"
#include "display/edid.h"
#include "display/mirror_transform.h"
#include "input/input_manager.h"
#include "render/egl_renderer.h"
#include "render/cursor_sink.h"
#include "render/renderer.h"
#include "scene/scene.h"
#include "scene/screen_transition_node.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/server_util.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <format>

namespace cutefish::display {

namespace {

cutefish::base::Rect logicalBounds(const cutefish::compositor::Output &model)
{
    return cutefish::base::Rect(model.position, model.logicalSize());
}

cutefish::render::OutputRenderContext renderContext(const cutefish::compositor::Output &model,
                                                    uint64_t frame)
{
    return {model.name, logicalBounds(model), model.pixelSize, model.renderScale,
            static_cast<uint32_t>(model.transform), frame, model.nativeContentRect};
}

DisplayMode displayModeFromNative(const drmModeModeInfo &nativeMode)
{
    cutefish::display::DisplayMode mode;
    mode.pixelSize = base::Size(nativeMode.hdisplay, nativeMode.vdisplay);
    mode.refreshMilliHz = static_cast<int>(
            std::lround(cutefish::backend::refreshRate(nativeMode) * 1000.0));
    mode.pixelClockKHz = nativeMode.clock;
    mode.horizontalTotal = nativeMode.htotal;
    mode.verticalTotal = nativeMode.vtotal;
    mode.flags = nativeMode.flags;
    mode.name = base::strings::latin1ToUtf8(std::string_view(
            nativeMode.name, strnlen(nativeMode.name, sizeof(nativeMode.name))));
    mode.preferred = nativeMode.type & DRM_MODE_TYPE_PREFERRED;
    return mode;
}

// Every newly private CRTC needs an authoritative native layout. An
// omitted connector, especially a newly discovered inherited route, is
// not evidence that its CRTC will be disabled by this modeset. Once the
// complete layout is known, each enabled, unblanked, never-lit route may
// be considered independently, including one explicitly left dark at
// startup. Native allocation and cursor-plane ownership are still checked
// by DrmOutput before an actual commit.
bool completeNativePlan(backend::DrmBackend &nativeBackend,
                        const std::vector<backend::DrmOutput::Configuration> &changes)
{
    const auto outputs = nativeBackend.allOutputs();
    return changes.size() == outputs.size() && nativeBackend.allOutputs(true).empty()
            && std::ranges::all_of(outputs, [&changes](const auto *output) {
                   return std::ranges::any_of(changes, [output](const auto &change) {
                       return change.output == output;
                   });
               });
}

bool freshPrivateRoute(const backend::DrmOutput::Configuration &change)
{
    // Use native ownership history, not the modeset counter: an accepted
    // Off may advance the epoch without ever accepting an ordinary image.
    // Existing lifetime-private outputs need no new reservation.
    return change.enabled && !change.blanked
            && change.output->hasPristinePrivateVrrAllocation();
}

bool matchesNativeMode(const DisplayMode &mode, const drmModeModeInfo &native)
{
    return base::Size(native.hdisplay, native.vdisplay) == mode.pixelSize
            && native.clock == mode.pixelClockKHz
            && native.htotal == mode.horizontalTotal && native.vtotal == mode.verticalTotal
            && native.flags == mode.flags;
}

bool vrrMapping(const DisplayRequest &request, const base::Rect &logical,
                const drmModeModeInfo &native)
{
    // Match allowsVrrMapping for the validated prospective layout, before
    // any native ownership is installed. The compositor clips the final
    // logical pixel to this native target; adaptive timing does not stretch it.
    const base::Size pixels(native.hdisplay, native.vdisplay);
    return request.enabled && request.rotation == DisplayRotation::Normal
            && !logical.isEmpty() && request.mode.pixelSize == pixels
            && logical.size() == request.scale.logicalSize(pixels);
}

bool directMapping(const DisplayRequest &request, const base::Rect &logical,
                   const drmModeModeInfo &native)
{
    // Client-plane projection still requires an exact extent.
    return vrrMapping(request, logical, native)
            && int64_t(logical.width()) * request.scale.numerator()
                    == int64_t(native.hdisplay) * compositor::OutputScale::denominator
            && int64_t(logical.height()) * request.scale.numerator()
                    == int64_t(native.vdisplay) * compositor::OutputScale::denominator;
}

bool isMirrorMember(const DisplayConfiguration &configuration, const DisplayId &destination)
{
    return std::ranges::any_of(configuration.mirrorGroups, [&destination](const auto &group) {
        return std::ranges::find(group, destination) != group.end();
    });
}

bool hasCurrentAppliedLayout(const AppliedConfiguration &applied, const HardwareSnapshot &hardware)
{
    return applied.topologyGeneration == hardware.topologyGeneration
            && applied.compositorInstanceId == hardware.compositorInstanceId;
}

bool hasPrivateOwner(const std::vector<backend::DrmOutput *> &outputs)
{
    return std::ranges::any_of(outputs, [](const auto *output) {
        return output->usesPrivateCursorPolicy();
    });
}

void requireSoftwarePeers(const std::vector<backend::DrmOutput *> &outputs,
                          std::vector<backend::DrmOutput::Configuration> &changes)
{
    if (!hasPrivateOwner(outputs))
        return;
    // A private allocation retains software-cursor policy through DPMS Off.
    // Every lit ordinary peer must explicitly detach its inherited/owned
    // native cursor in the same validated transaction, before publication.
    for (auto &change : changes)
        if (change.enabled && !change.output->usesPrivateCursorPolicy())
            change.requireSoftwareCursor = true;
}

bool nativeChangeNeeded(const backend::DrmOutput::Configuration &change)
{
    const auto *output = change.output;
    return change.enabled != output->isEnabled() || change.blanked != output->isBlanked()
            || !backend::sameNativeTiming(change.mode, output->mode()) || change.reservePrivateVrr
            || (change.requireSoftwareCursor && !output->ordinarySoftwareCursorReady())
            || (!change.enabled && output->hasUnconfirmedPrivateScanout());
}

// Validate the complete prospective layout before calling this. Each
// unchanged, already-proved route retains its native epoch and timing
// phase, including when another output enters or leaves DPMS. First-time
// admission may need native detach proof for an ordinary peer, so include
// it even if its mode does not change. Never omit a fresh inherited CRTC.
template<typename Keep>
void filterIndependentNativeChanges(const std::vector<backend::DrmOutput *> &outputs,
                                    std::vector<backend::DrmOutput::Configuration> &changes,
                                    Keep keep)
{
    const bool existingPrivate = hasPrivateOwner(outputs);
    const bool prospectivePrivate = std::ranges::any_of(changes, [](const auto &change) {
        return change.reservePrivateVrr;
    });
    if (!existingPrivate && !prospectivePrivate)
        return; // Preserve the ordinary native batch path.
    std::erase_if(changes, [&](const auto &change) {
        return change.output->nativeEpoch() != 0 && !nativeChangeNeeded(change) && !keep(change)
                && !(prospectivePrivate && !existingPrivate && change.enabled);
    });
}

// An asynchronous local recovery cannot start a native modeset inside a
// display transaction, including a speculative TEST_ONLY.
class NativeTransactionScope
{
public:
    NativeTransactionScope(unsigned &depth, std::function<void()> settled)
        : depth(depth), settled(std::move(settled)) { ++depth; }
    ~NativeTransactionScope() { if (--depth == 0) settled(); }
private:
    unsigned &depth;
    std::function<void()> settled;
};

// During native recovery a mixture of an unchecked peer and a verified
// private output cannot safely share Cursor's global hardware/software bit.
// Suppress the scene cursor until *all* live native cursors are proved clear,
// without issuing any legacy cursor-plane operations.
class SuppressedCursorSink final : public render::CursorSink
{
public:
    bool setCursorImage(const render::CursorImage &) override { return true; }
    void hideCursor() override {}
    void moveCursor(const base::PointF &) override {}
};

SuppressedCursorSink suppressedCursor;

// How long the outgoing frame may wait for the shell to redraw.
constexpr std::chrono::milliseconds kScreenTransitionTimeout(1000);

// How long the startup cover waits for the desktop's wallpaper.
constexpr std::chrono::milliseconds kStartupCoverTimeout(5000);

} // namespace

DisplayRuntime::DisplayRuntime(DisplayManager &manager, backend::DrmBackend *nativeBackend,
                               std::vector<compositor::Output *> models,
                               std::vector<wl_global *> &globals, wl_global *&primaryGlobal,
                               wl_display *display, compositor::Compositor &compositor,
                               input::InputManager &input, wm::WindowManager &wm,
                               scene::Scene &scene, cursor::Cursor &cursor,
                               cursor::OutputCursorRouter *router, bool &updating)
    : displayManager(manager)
    , backend(nativeBackend)
    , outputModels(std::move(models))
    , outputGlobals(globals)
    , outputGlobal(primaryGlobal)
    , waylandDisplay(display)
    , compositor(compositor)
    , fifoPacing(compositor)
    , inputManager(input)
    , windowManager(wm)
    , scene(scene)
    , cursor(cursor)
    , cursorRouter(router)
    , updatingOutput(updating)
{
    activityConnection = inputManager.userActivity.connect([this] {
        if (idleActivityHandler) {
            idleActivityHandler();
            return;
        }
        if (wakeOnInput.empty())
            return;
        const auto targets = autoWakeDestinations();
        if (targets.empty())
            return;
        const auto result = setPower(targets, NativeDisplayDelegate::PowerState::On);
        if (!result.succeeded)
            CF_WARNING(base::LogCategory::defaultCategory())
                    << "Unable to wake displays:" << result.error.message;
    });
    identity.seed(displayManager.hardware()->displays);
    transitionDeadline.setSingleShot(true);
    transitionDeadline.onTimeout = [this] {
        if (screenTransition)
            screenTransition->notifyChanged();
    };
    startupCoverDeadline.setSingleShot(true);
    startupCoverDeadline.onTimeout = [this] {
        if (startupCover)
            startupCover->notifyChanged();
    };
    bindFrames();
    displayManager.setPublisher([this] {
        publish();
    });
    inputManager.setDisplayManager(&displayManager);
    publish();
}

DisplayRuntime::~DisplayRuntime()
{
    cancelStartupLowRefresh();
    activityConnection.reset();
    fifoPacing.publish({});
    for (auto &[output, binding] : boundOutputs) {
        if (binding.sceneAcceptance)
            scene.clearScanout(binding.scanoutOutputId);
        binding.sceneAcceptance.reset();
    }
    if (backend) {
        const auto detach = [](const auto &outputs) {
            for (const auto &output : outputs) {
                output->presentationSubmitted = {};
                output->setSecureContentCheck({});
                output->setBeginFrameCallback({});
                output->setPrepareCallback({});
                output->setRenderCallback({});
                output->setScanoutPlanner({});
                output->setCursorPlanQuery({});
                output->setAcceptedSceneFactory({});
                output->setModeReuseVeto({});
                output->setVrrRouteQuery({}, false);
                output->setVrrLocalResumeQuery({});
                output->setFullRepaintQuery({});
            }
        };
        detach(backend->allOutputs());
        detach(backend->allOutputs(true));
    }
    for (auto &[output, binding] : boundOutputs)
        binding.repaint.reset();
    boundOutputs.clear();
    cursor.setSink(nullptr);
    displayManager.setPublisher({});
    inputManager.setDisplayManager(nullptr);
    // The readiness check refers to this runtime.
    if (screenTransition)
        screenTransition->releaseRenderResources();
}

HardwareSnapshot DisplayRuntime::discover(backend::DrmBackend *backend,
                                          const std::vector<compositor::Output *> &models,
                                          const std::string &instance, uint64_t generation,
                                          DisplayIdentity &identity)
{
    std::vector<cutefish::display::DisplaySnapshot> physicalDisplays;
    for (size_t index = 0; index < models.size(); ++index) {
        const auto *model = models[index];
        auto *nativeBackend = backend && index < backend->allOutputs().size()
                ? backend->allOutputs()[index]->backend()
                : nullptr;
        cutefish::display::DisplayMode mode;
        std::vector<cutefish::display::DisplayMode> modes;
        if (backend && index < backend->allOutputs().size()) {
            const auto *drmOutput = backend->allOutputs()[index];
            mode = displayModeFromNative(drmOutput->mode());
            for (const auto &nativeMode : drmOutput->modes())
                modes.push_back(displayModeFromNative(nativeMode));
        } else {
            mode.pixelSize = model->pixelSize;
            mode.refreshMilliHz = model->refreshMilliHz;
            mode.pixelClockKHz = model->pixelSize.width() * model->pixelSize.height() * 60 / 1000;
            mode.horizontalTotal = model->pixelSize.width();
            mode.verticalTotal = model->pixelSize.height();
            mode.name = std::format("{}x{}@{}", mode.pixelSize.width(), mode.pixelSize.height(),
                                    mode.refreshMilliHz);
            mode.preferred = model->preferred;
            modes = {mode};
            for (const base::Size size : {base::Size(1600, 900), base::Size(1280, 720)}) {
                auto alternative = mode;
                alternative.pixelSize = size;
                alternative.pixelClockKHz = size.width() * size.height() * 60 / 1000;
                alternative.horizontalTotal = size.width();
                alternative.verticalTotal = size.height();
                alternative.name = std::format("{}x{}@60000", size.width(), size.height());
                alternative.preferred = false;
                if (alternative.stableKey() != mode.stableKey())
                    modes.push_back(alternative);
            }
        }
        cutefish::display::DisplaySnapshot physical;
        EdidInfo edid;
        const std::string modelName = model->model;
        const std::string outputName = model->name;
        physical.persistentKey = "session:" + modelName;
        physical.portKey = (nativeBackend ? nativeBackend->deviceKey() : std::string("virtual"))
                + '/' + outputName;
        if (backend && index < backend->allOutputs().size()) {
            physical.portKey =
                    nativeBackend->deviceKey() + '/' + backend->allOutputs()[index]->portPath();
            edid = parseEdid(backend->allOutputs()[index]->edid());
            physical.edidKey = edid.key;
        }
        const std::string route = backend && index < backend->allOutputs().size()
                ? backend->allOutputs()[index]->portPath()
                : outputName;
        using base::strings::CaseSensitivity;
        const std::vector<std::string> connectorPath = base::strings::split(route, '-');
        physical.baseConnectorKey =
                base::strings::equalsIgnoreAsciiCase(connectorPath.front(), "DP")
                        && connectorPath.size() > 2
                ? connectorPath[0] + '-' + connectorPath[1]
                : route;
        physical.pathTopology = connectorPath;
        physical.connectorName = outputName;
        physical.devicePath = nativeBackend ? nativeBackend->devicePath() : std::string("virtual");
        physical.make = edid.make.empty() ? model->make : edid.make;
        physical.model = edid.model.empty() ? modelName : edid.model;
        physical.physicalSizeMm = model->physicalSizeMm;
        const std::string connector =
                nativeBackend ? backend->allOutputs()[index]->name() : outputName;
        const std::string &driver = nativeBackend ? nativeBackend->driverName() : std::string();
        physical.connectionType =
                (!nativeBackend || driver == "virtio_gpu" || driver == "vmwgfx" || driver == "qxl"
                 || driver == "vkms")
                ? cutefish::display::DisplayConnectionType::Virtual
                : (base::strings::startsWith(connector, "eDP", CaseSensitivity::Insensitive)
                   || base::strings::startsWith(connector, "LVDS", CaseSensitivity::Insensitive)
                   || base::strings::startsWith(connector, "DSI", CaseSensitivity::Insensitive))
                ? cutefish::display::DisplayConnectionType::Internal
                : cutefish::display::DisplayConnectionType::External;
        physical.capabilities = cutefish::display::DisplayCapability::Scale
                | cutefish::display::DisplayCapability::Rotation
                | cutefish::display::DisplayCapability::SoftwareMirror
                | cutefish::display::DisplayCapability::Power;
        if (backend && index < backend->allOutputs().size())
            physical.capabilities |= cutefish::display::DisplayCapability::ColorTransform;
        physical.modes = modes;
        physical.currentMode = mode;
        physical.nativeMode = mode;
        for (const auto &candidate : modes) {
            if (candidate.preferred) {
                physical.nativeMode = candidate;
                break;
            }
        }
        physicalDisplays.push_back(std::move(physical));
    }
    identity.assign(physicalDisplays);
    for (auto *model : models) {
        for (const auto &physical : physicalDisplays) {
            if (physical.connectorName == model->name)
                model->displayId = physical.sessionId.value();
        }
    }
    return {instance, "seat0", generation, physicalDisplays};
}

void DisplayRuntime::initialize(DisplayManager &displayManager, backend::DrmBackend *backend,
                                const std::vector<compositor::Output *> &outputModels,
                                const std::string &compositorInstanceId,
                                compositor::Compositor &compositor,
                                input::InputManager &inputManager)
{
    const auto &models = outputModels;
    DisplayIdentity identity;
    identity.rememberPersistentKeys(DisplayPreferences().persistentKeys());
    const auto snapshot = discover(backend, models, compositorInstanceId, 1, identity);
    if (!displayManager.installHardware(snapshot))
        return;

    std::vector<cutefish::display::LogicalDisplay> logicalDisplays;
    std::vector<cutefish::compositor::Compositor::OutputView> views;
    std::vector<base::Rect> topology;
    for (size_t index = 0; index < models.size(); ++index) {
        const auto *model = models[index];
        const cutefish::display::DisplayId id(model->displayId);
        cutefish::display::LogicalDisplay logical;
        logical.id = id;
        logical.destinations = {id};
        logical.waylandName = model->name;
        logical.bounds = base::Rect(model->position, model->logicalSize());
        logical.workArea = logical.bounds;
        logical.scale = model->scale;
        logical.primary = index == 0;
        logicalDisplays.push_back(logical);
        views.push_back({model->displayId, logical.bounds, logical.scale, model->name});
        topology.push_back(logical.bounds);
    }
    cutefish::display::AppliedConfiguration applied;
    applied.compositorInstanceId = compositorInstanceId;
    applied.topologyGeneration = 1;
    applied.revision = displayManager.applied() ? displayManager.applied()->revision + 1 : 1;
    applied.physicalDisplays = displayManager.hardware()->displays;
    applied.logicalDisplays = std::move(logicalDisplays);
    for (size_t index = 1; index < applied.logicalDisplays.size(); ++index)
        applied.placements.push_back({applied.logicalDisplays[index].id,
                                   applied.logicalDisplays[index - 1].id,
                                   cutefish::display::LayoutEdge::Right, 0});
    displayManager.installApplied(std::move(applied));
    compositor.setOutputViews(std::move(views));
    inputManager.setTopology(topology, topology.empty() ? base::Rect() : topology.front());
}

void DisplayRuntime::replaceOutputs(std::vector<compositor::Output *> models)
{
    fifoPacing.publish({});
    invalidateVrrResumeAuthorities();
    const bool privateOwner = backend && (hasPrivateOwner(backend->allOutputs())
            || hasPrivateOwner(backend->allOutputs(true)));
    cursor.setSink(privateOwner ? &suppressedCursor : nullptr);
    if (cursorRouter) {
        if (privateOwner)
            cursorRouter->setTargetsWhileDetached({});
        else
            cursorRouter->setTargets({});
    }
    // A connector that is still there keeps its wl_output global; re-announcing
    // an unchanged output is a hotplug that some clients cannot survive.
    std::vector<wl_global *> kept(models.size(), nullptr);
    for (int index = 0; index < outputModels.size() && index < int(outputGlobals.size());
         ++index) {
        auto *global = outputGlobals[index];
        if (!global)
            continue;
        int next = -1;
        for (int candidate = 0; candidate < models.size() && next < 0; ++candidate) {
            if (models.at(candidate)->name == outputModels.at(index)->name && !kept[candidate])
                next = candidate;
        }
        if (next < 0)
            wayland::removeOutputGlobal(global);
        else
            kept[next] = global;
    }
    outputGlobal = nullptr;
    outputGlobals = std::move(kept);
    outputModels = std::move(models);
    bindFrames();
}

std::optional<HardwareSnapshot> DisplayRuntime::reprobe()
{
    if (!backend || !backend->canReprobe())
        return std::nullopt;
    invalidateVrrResumeAuthorities();
    const bool privateOwner = hasPrivateOwner(backend->allOutputs())
            || hasPrivateOwner(backend->allOutputs(true));
    cursor.setSink(privateOwner ? &suppressedCursor : nullptr);
    if (cursorRouter) {
        if (privateOwner)
            cursorRouter->setTargetsWhileDetached({});
        else
            cursorRouter->setTargets({});
    }
    if (!backend->reprobe())
        return std::nullopt;
    std::vector<std::unique_ptr<compositor::Output>> replacement;
    std::vector<compositor::Output *> models;
    for (const auto &output : backend->allOutputs()) {
        auto model = std::make_unique<compositor::Output>();
        model->name = output->publicName();
        model->model = output->name();
        model->pixelSize = output->size();
        model->physicalSizeMm = output->physicalSizeMm();
        model->subpixel = output->subpixel();
        models.push_back(model.get());
        replacement.push_back(std::move(model));
    }
    const auto hardware = discover(backend, models, displayManager.hardware()->compositorInstanceId,
                                   displayManager.hardware()->topologyGeneration + 1, identity);
    replaceOutputs(models);
    ownedModels = std::move(replacement);
    // A display that went away takes its power state along, or every later
    // input event would try to power it on.
    std::set<DisplayId> present;
    for (const auto &display : hardware.displays)
        present.insert(display.sessionId);
    std::erase_if(powerStates, [&](const auto &entry) { return !present.contains(entry.first); });
    std::erase_if(wakeOnInput, [&](const auto &id) { return !present.contains(id); });
    return hardware;
}

void DisplayRuntime::setSecureScanout(bool secure)
{
    if (secureScanout == secure)
        return;
    secureScanout = secure;
    invalidateVrrResumeAuthorities();
    if (secure)
        fifoPacing.setBlocked(true);
    if (!backend)
        return;
    for (const auto &output : backend->allOutputs())
        output->setSecureScanout(secure);
    if (!secure) {
        refreshVrrRouteAuthorities();
        for (const auto &output : backend->allOutputs())
            output->revalidateVrrRoute();
        fifoPacing.setBlocked(false);
    }
}

void DisplayRuntime::withdrawSecurePresentation()
{
    if (!backend)
        return;
    for (const auto &output : backend->allOutputs())
        output->withdrawSecurePresentation();
}

void DisplayRuntime::setColorTransform(const render::ColorTransform &transform)
{
    colorTransform = transform;
    if (!backend)
        return;
    for (const auto &output : backend->allOutputs())
        output->setColorTransform(transform);
}

void DisplayRuntime::setScreenTransition(scene::ScreenTransitionNode *transition,
                                         std::vector<scene::Node *> layers)
{
    screenTransition = transition;
    transitionLayers = std::move(layers);
}

std::map<std::string, std::unique_ptr<render::Texture>>
DisplayRuntime::captureOutputs(const std::function<void(render::Renderer &)> &paint)
{
    std::map<std::string, std::unique_ptr<render::Texture>> frames;
    if (!backend)
        return frames;
    const auto outputs = backend->allOutputs();
    for (int index = 0; index < outputModels.size() && index < int(outputs.size()); ++index) {
        auto *model = outputModels.at(index);
        if (model->logicalExtent.isEmpty())
            continue;
        auto texture = outputs[index]->renderOffscreen(
                renderContext(*model, 0), paint);
        if (texture)
            frames[model->name] = std::move(texture);
    }
    return frames;
}

void DisplayRuntime::captureOutgoingFrames()
{
    if (!screenTransition || !backend)
        return;
    screenTransition->stopAnimating();
    const auto &applied = *displayManager.applied();
    const auto paintOutgoing = [this](render::Renderer &renderer) {
        renderer.clear(scene.background());
        for (auto *layer : transitionLayers)
            layer->render(renderer);
        screenTransition->render(renderer);
    };

    scene::ScreenTransitionNode::Outputs rotated;
    std::vector<base::Rect> outgoing;
    std::vector<base::Rect> covers;
    for (int index = 0; index < outputModels.size() && index < int(backend->allOutputs().size());
         ++index) {
        auto *model = outputModels.at(index);
        // Only a published model has a frame on screen to hold.
        if (model->logicalExtent.isEmpty())
            continue;
        const DisplayId destination(model->displayId);
        const LogicalDisplay *logical = nullptr;
        for (const auto &candidate : applied.logicalDisplays) {
            if (candidate.hasDestination(destination)) {
                logical = &candidate;
                break;
            }
        }
        const int quarterTurns = logical ? int(logical->rotation) - int(model->transform) : 0;
        if (quarterTurns == 0)
            continue;
        const base::Rect outgoingBounds = logicalBounds(*model);
        auto texture = backend->allOutputs()[index]->renderOffscreen(
                renderContext(*model, 0), paintOutgoing);
        if (!texture)
            continue;
        // Renderer transforms turn logical content by -90 degrees per step.
        static constexpr int kDegrees[] = {0, 90, -180, -90};
        rotated[model->name] = {std::move(texture), kDegrees[(quarterTurns % 4 + 4) % 4]};
        outgoing.push_back(outgoingBounds);
        covers.push_back(logical->bounds);
    }
    if (rotated.empty())
        return;

    struct TrackedSurface {
        uint64_t window;
        uint64_t revision;
    };

    std::vector<TrackedSurface> tracked;
    bool hasDesktop = false;
    for (auto *window : windowManager.windows()) {
        const auto role = window->role();
        if (role != wm::WindowRole::Desktop && role != wm::WindowRole::Panel
            && role != wm::WindowRole::Dock)
            continue;
        const auto *node = window->rootSurface() ? window->rootSurface()->node() : nullptr;
        if (!node || !node->isEffectivelyVisible())
            continue;
        hasDesktop |= role == wm::WindowRole::Desktop;
        if (std::any_of(outgoing.begin(), outgoing.end(), [&](const base::Rect &bounds) {
                return node->absoluteGeometry().intersects(bounds);
            }))
            tracked.push_back({window->id(), node->contentRevision()});
    }
    if (!hasDesktop)
        covers.clear();
    const auto ready = [this, tracked = std::move(tracked), covers = std::move(covers)] {
        if (backgroundReady && !backgroundReady())
            return false;
        for (const auto &surface : tracked) {
            auto *window = windowManager.windowById(surface.window);
            const auto *node =
                    window && window->rootSurface() ? window->rootSurface()->node() : nullptr;
            if (node && node->isEffectivelyVisible() && node->contentRevision() == surface.revision)
                return false;
        }
        for (const base::Rect &bounds : covers) {
            const auto &windows = windowManager.windows();
            if (std::none_of(windows.begin(), windows.end(), [&](const wm::Window *window) {
                    const auto *node =
                            window->rootSurface() ? window->rootSurface()->node() : nullptr;
                    return window->role() == wm::WindowRole::Desktop && node
                            && node->isEffectivelyVisible()
                            && node->absoluteGeometry().contains(bounds);
                }))
                return false;
        }
        return true;
    };
    screenTransition->start(
            std::move(rotated),
            [this](render::Renderer &renderer) {
                renderer.clear(scene.background());
                for (auto *layer : transitionLayers)
                    layer->render(renderer);
            },
            ready, int(kScreenTransitionTimeout.count()));
    transitionDeadline.start(kScreenTransitionTimeout);
}

void DisplayRuntime::setStartupCover(scene::ScreenTransitionNode *cover,
                                     std::vector<scene::Node *> layers,
                                     std::function<bool()> ready)
{
    startupCover = cover;
    startupCoverLayers = std::move(layers);
    startupCoverReady = std::move(ready);
    startupCoverPending = cover != nullptr;
    if (!backend)
        return;
    for (auto *output : backend->allOutputs())
        output->setKeepCarriedFrame(startupCoverPending);
}

bool DisplayRuntime::isStartupCoverShowing() const
{
    return startupCover && backend && (startupCoverPending || startupCover->isActive());
}

void DisplayRuntime::startStartupCover()
{
    const auto &applied = *displayManager.applied();
    // Only the first real layout has carried frames and gets the cover; an
    // empty layout is published before every configure.
    if (!startupCoverPending || !startupCover || !backend || applied.logicalDisplays.empty())
        return;
    startupCoverPending = false;
    const auto outputs = backend->allOutputs();
    scene::ScreenTransitionNode::Outputs carried;
    std::vector<base::Rect> covers;
    for (int index = 0; index < int(outputs.size()); ++index) {
        outputs[index]->setKeepCarriedFrame(false);
        auto frame = outputs[index]->takeCarriedFrame();
        if (!frame || index >= outputModels.size())
            continue;
        const auto *model = outputModels.at(index);
        const DisplayId destination(model->displayId);
        const auto logical = std::find_if(applied.logicalDisplays.begin(),
                                          applied.logicalDisplays.end(), [&](const auto &candidate) {
                                              return candidate.hasDestination(destination);
                                          });
        if (logical == applied.logicalDisplays.end())
            continue;
        // The carried framebuffer is the panel's, unturned.
        static constexpr int kDegrees[] = {0, 90, -180, -90};
        carried[model->name] = {std::move(frame), kDegrees[int(logical->rotation) % 4]};
        covers.push_back(logical->bounds);
    }
    if (carried.empty())
        return;
    auto desktopsCover = [this, covers = std::move(covers)] {
        const auto &windows = windowManager.windows();
        return std::all_of(covers.begin(), covers.end(), [&](const base::Rect &bounds) {
            return std::any_of(windows.begin(), windows.end(), [&](const wm::Window *window) {
                const auto *node = window->rootSurface() ? window->rootSurface()->node() : nullptr;
                return window->role() == wm::WindowRole::Desktop && node
                        && node->isEffectivelyVisible()
                        && node->absoluteGeometry().contains(bounds);
            });
        });
    };
    startupCover->start(
            std::move(carried),
            [this](render::Renderer &renderer) {
                renderer.clear(scene.background());
                for (auto *layer : startupCoverLayers)
                    layer->render(renderer);
            },
            startupCoverReady ? startupCoverReady : std::function<bool()>(std::move(desktopsCover)),
            int(kStartupCoverTimeout.count()));
    startupCoverDeadline.start(kStartupCoverTimeout);
}

std::optional<DisplayRuntime::DesiredVrrDestination>
DisplayRuntime::desiredVrrDestination(const backend::DrmOutput &output,
                                      const compositor::Output &model) const
{
    const auto &applied = displayManager.applied();
    const auto &hardware = displayManager.hardware();
    const DisplayId destination(model.displayId);
    if (!backend || !applied || !hardware || applied->logicalDisplays.empty()
        || !hasCurrentAppliedLayout(*applied, *hardware)
        || !backend->allOutputs(true).empty() || isPoweredOff(destination) || secureScanout)
        return std::nullopt;
    const auto outputs = backend->allOutputs();
    const auto current = std::ranges::find(outputs, &output);
    if (current == outputs.end() || outputs.size() != outputModels.size()
        || outputModels.at(current - outputs.begin()) != &model)
        return std::nullopt;
    // Publication must describe this exact native mode, not merely
    // another mode with the same pixel extent. Independent CRTCs do not
    // alter this destination's own timing eligibility.
    const auto physical = std::ranges::find_if(applied->physicalDisplays,
            [&destination](const auto &candidate) { return candidate.sessionId == destination; });
    const auto mapping = displayManager.mappingFor(destination);
    if (!mapping || physical == applied->physicalDisplays.end() || !physical->currentMode
        || !matchesNativeMode(*physical->currentMode, output.mode()))
        return std::nullopt;
    return DesiredVrrDestination {destination, applied->compositorInstanceId,
                                  applied->topologyGeneration, backend->topologyEpoch(),
                                  *physical->currentMode, mapping->logicalBounds,
                                  mapping->nativeContent, mapping->renderScale, mapping->rotation};
}

std::optional<DisplayRuntime::VrrRouteAuthority>
DisplayRuntime::vrrRouteAuthority(const backend::DrmOutput &output,
                                  const compositor::Output &model) const
{
    if (!output.isEnabled() || output.isBlanked()
        || !displayManager.allowsVrrMapping(DisplayId(model.displayId), output.size()))
        return std::nullopt;
    auto desired = desiredVrrDestination(output, model);
    if (!desired)
        return std::nullopt;
    return VrrRouteAuthority {*desired, output.nativeEpoch()};
}

void DisplayRuntime::refreshVrrRouteAuthorities()
{
    // A configuration preview or TEST_ONLY on another output does not
    // revoke an existing, unchanged live CRTC. Never grant a new authority
    // during that preview: match the last confirmed mode/placement/native
    // epoch until the controller declares the layout stable again.
    if (!hasAuthoritativePowerLayout() || !backend)
        return;
    const auto outputs = backend->allOutputs();
    if (outputs.size() != outputModels.size())
        return;
    for (size_t index = 0; index < outputs.size(); ++index) {
        const auto binding = boundOutputs.find(outputs[index]);
        if (binding == boundOutputs.end())
            continue;
        binding->second.trustedVrrRoute =
                vrrRouteAuthority(*outputs[index], *outputModels.at(index));
        // The desired recovery route excludes nativeEpoch: its verified
        // blocking Off necessarily creates a new native epoch. Unchanged
        // peer-only publications do not revoke its fixed-resume grant.
        auto desired = desiredVrrDestination(*outputs[index], *outputModels.at(index));
        if (desired != binding->second.confirmedVrrDestination) {
            const auto &previous = binding->second.confirmedVrrDestination;
            // A fault may have established verified Off while a geometry
            // preview was unsettled. On confirmation, a still-mapped,
            // powered-On destination with the exact same native route and
            // mode has fresh authority to render in its new viewport.
            // A disabled/unmapped or replaced route must never be revived.
            const bool sameNativeDestination = previous && desired
                    && previous->destination == desired->destination
                    && previous->compositorInstanceId == desired->compositorInstanceId
                    && previous->topologyGeneration == desired->topologyGeneration
                    && previous->topologyEpoch == desired->topologyEpoch
                    && previous->mode == desired->mode;
            const auto previousGeneration = binding->second.resumeGeneration;
            const auto confirmedGeneration = ++nextResumeGeneration;
            binding->second.resumeGeneration = confirmedGeneration;
            binding->second.confirmedVrrDestination = std::move(desired);
            // Do not create a new recovery attempt or reuse the old
            // generation. Native ownership validates the existing pending
            // ticket, then rechecks the new desired authority before its
            // one bounded fixed modeset.
            if (sameNativeDestination && outputs[index]->hasPendingVrrLocalResume())
                outputs[index]->retargetVrrLocalResume(previousGeneration, confirmedGeneration);
        }
    }
}

void DisplayRuntime::invalidateVrrResumeAuthorities()
{
    for (auto &[output, binding] : boundOutputs) {
        binding.resumeGeneration = ++nextResumeGeneration;
        binding.confirmedVrrDestination.reset();
    }
}

void DisplayRuntime::reevaluateVrrLocalResumes()
{
    if (!backend || nativeTransactionDepth || !hasAuthoritativePowerLayout())
        return;
    // The native route keeps its own guarded one-shot ticket. This only
    // posts reevaluation; no modeset is performed inside publication.
    for (auto *output : backend->allOutputs())
        if (output->hasPendingVrrLocalResume())
            output->reevaluateVrrLocalResume();
}

void DisplayRuntime::scheduleSceneChange(const scene::WakeHint &hint, bool critical,
                                         bool compositorChange)
{
    if (!backend)
        return;
    const auto outputs = backend->allOutputs();
    const auto &applied = displayManager.applied();
    const auto &hardware = displayManager.hardware();
    // Never scope an unknown request or an unproven output publication.
    // During lock, capture, layout/transition, or retirement the older
    // global scheduling path remains authoritative.
    const bool hasScope = hint.bounded || (hint.interactiveArea && !hint.interactiveArea->isEmpty());
    bool mapped = hasScope && !updatingOutput && !nativeTransactionDepth
            && !secureScanout && !carryOverWhileSecure && !isStartupCoverShowing()
            && (!screenTransition || !screenTransition->isActive())
            && hasAuthoritativePowerLayout() && applied && hardware
            && hasCurrentAppliedLayout(*applied, *hardware)
            && backend->allOutputs(true).empty()
            && outputs.size() == outputModels.size();
    std::vector<const backend::DrmOutput *> inactive;
    if (mapped) {
        for (size_t index = 0; index < outputs.size(); ++index) {
            const auto *output = outputs[index];
            const auto *model = outputModels[index];
            const auto binding = boundOutputs.find(outputs[index]);
            if (!model || binding == boundOutputs.end() || !binding->second.sceneAcceptance
                || binding->second.scanoutOutputId != model->name
                || (capturePending && capturePending(model->name))) {
                mapped = false;
                break;
            }
            const DisplayId id(model->displayId);
            const auto mapping = displayManager.mappingFor(id);
            if (!mapping) {
                // A connected but explicitly disabled destination owns no
                // logical viewport. Its absence must not poison the live
                // routes. Missing/stale publication, DPMS and dark recovery
                // are not proof of disablement.
                const auto current = std::ranges::find(hardware->displays, id,
                                                       &DisplaySnapshot::sessionId);
                const auto physical = std::ranges::find(applied->physicalDisplays, id,
                                                        &DisplaySnapshot::sessionId);
                const bool disabled = current != hardware->displays.end()
                        && physical != applied->physicalDisplays.end()
                        && std::ranges::count(applied->physicalDisplays, id,
                                              &DisplaySnapshot::sessionId) == 1
                        && current->connectorName == model->name
                        && physical->connectorName == current->connectorName
                        && physical->portKey == current->portKey
                        && physical->persistentKey == current->persistentKey
                        && !physical->currentMode
                        && std::ranges::none_of(applied->logicalDisplays, [&id](const auto &logical) {
                               return logical.hasDestination(id);
                           })
                        && !output->isEnabled() && !output->isBlanked()
                        && !output->nativeFrameTransactionActive()
                        && !output->hasPendingVrrLocalResume() && !output->hasFailedVrrLocalResume()
                        && !output->hasUnconfirmedNativeScanout();
                if (!disabled) {
                    mapped = false;
                    break;
                }
                inactive.push_back(output);
                continue;
            }
            if (mapping->logicalBounds != logicalBounds(*model)
                || mapping->logicalBounds.isEmpty() || model->pixelSize != output->size()
                || !std::isfinite(model->renderScale) || model->renderScale < 1) {
                mapped = false;
                break;
            }
        }
    }
    for (size_t index = 0; index < outputs.size(); ++index) {
        // Inactive routes have no pixels to wake; an eventual enable forces
        // a fresh image. Preserve the old broadcast if any route was unknown.
        if (mapped && std::ranges::find(inactive, outputs[index]) != inactive.end())
            continue;
        // A mirrored destination has its own entry with the shared logical
        // viewport. Both are selected; the move between disjoint outputs
        // likewise queues both old and new footprints without touching a
        // third output in between.
        // Without an authoritative mapping use the existing conservative
        // broadcast for both wake and urgency. Never use cadence to skip work.
        const auto viewport = mapped ? logicalBounds(*outputModels[index]) : base::Rect{};
        if (!hint.intersects(viewport))
            continue;
        if (compositorChange)
            outputs[index]->noteCompositorChange();
        const auto reason = hint.interactiveOn(viewport) ? backend::DrmOutput::Reason::InteractiveAnimation
                                                         : backend::DrmOutput::Reason::Scene;
        outputs[index]->scheduleFrame(reason, critical);
    }
}

void DisplayRuntime::bindFrames()
{
    if (!backend)
        return;
    for (int index = 0; index < int(backend->allOutputs().size()); ++index) {
        auto *output = backend->allOutputs()[index];
        if (boundOutputs.contains(output))
            continue;
        auto &binding = boundOutputs[output];
        auto *model = outputModels.at(index);
        binding.scanoutOutputId = model->name;
        // A retired output with the same name can be destroyed after this
        // replacement has already accepted an image. Invalidate its hooks
        // and stop treating its history as this native destination's image.
        for (auto &[other, old] : boundOutputs) {
            if (other != output && old.scanoutOutputId == binding.scanoutOutputId)
                old.sceneAcceptance.reset();
        }
        scene.clearScanout(binding.scanoutOutputId);
        binding.sceneAcceptance = std::make_shared<bool>(true);
        binding.resumeGeneration = ++nextResumeGeneration;
        fifoPacing.bind(*output);
        binding.subscriptions.push_back(output->destroyed.connect([this, output] {
            auto &binding = boundOutputs.at(output);
            if (binding.sceneAcceptance)
                scene.clearScanout(binding.scanoutOutputId);
            binding.sceneAcceptance.reset();
            binding.repaint.reset();
            boundOutputs.erase(output);
        }));
        output->setAcceptedSceneFactory(
                [scene = &scene, outputId = binding.scanoutOutputId,
                 alive = std::weak_ptr<bool>(binding.sceneAcceptance)](
                        const render::OutputRenderContext &context, bool direct)
                        -> std::function<void()> {
            if (alive.expired())
                return {};
            if (!direct || context.outputId != outputId)
                return [scene, outputId, alive] {
                    if (!alive.expired())
                        scene->clearScanout(outputId);
                };
            // Use the actual prepared output context, not the mutable model
            // at a later callback. The closure may be queued but acceptance
            // always acknowledges exactly this selected image.
            auto snapshot = std::make_shared<scene::Scene::ScanoutSnapshot>(
                    scene->snapshotScanout(context));
            return [scene, snapshot = std::move(snapshot), alive] {
                if (!alive.expired())
                    scene->acceptScanout(std::move(*snapshot));
            };
        });
        auto tokens = std::make_shared<std::unordered_map<uint64_t, uint64_t>>();
        output->presentationOutput = model->presentation;
        // publish() enables eligible native destinations after installing their mapping.
        output->setDirectScanoutEnabled(false);
        output->setSecureScanout(secureScanout);
        output->setSecureContentCheck([this](double frameTime) {
            return !secureContentSettled || secureContentSettled(frameTime);
        });
        output->setKeepCarriedFrame(startupCoverPending);
        output->setCarryOverWhileSecure(carryOverWhileSecure);
        // Before its first modeset, which carries it.
        output->setColorTransform(colorTransform);
        output->setModeReuseVeto([this, model] {
            return capturePending && capturePending(model->name);
        });
        output->setVrrRouteQuery([this, model, output] {
            const auto binding = boundOutputs.find(output);
            const auto authority = vrrRouteAuthority(*output, *model);
            return authority && binding != boundOutputs.end()
                    && authority == binding->second.trustedVrrRoute
                    && !(startupCover && (startupCoverPending
                                         || startupCover->hasFrameFor(model->name)))
                    && !(screenTransition && screenTransition->hasFrameFor(model->name))
                    && !(capturePending && capturePending(model->name));
        }, false); // Binding a route query is not a native modeset or reservation.
        output->setVrrLocalResumeQuery([this, model, output]()
                -> std::optional<backend::DrmOutput::VrrLocalResumeAuthority> {
            const auto binding = boundOutputs.find(output);
            if (!backend || binding == boundOutputs.end() || secureScanout
                || isPoweredOff(DisplayId(model->displayId))
                || !binding->second.confirmedVrrDestination)
                return std::nullopt;
            const auto &confirmed = *binding->second.confirmedVrrDestination;
            if (confirmed.topologyEpoch != backend->topologyEpoch()
                || confirmed.destination != DisplayId(model->displayId))
                return std::nullopt;
            const auto generation = binding->second.resumeGeneration;
            if (nativeTransactionDepth || !hasAuthoritativePowerLayout()) {
                // Do not issue power-changing work inside an unconfirmed
                // preview or native transaction. Retain exactly this old
                // confirmed route's ticket until authority settles.
                return backend::DrmOutput::VrrLocalResumeAuthority {generation, false};
            }
            const auto desired = desiredVrrDestination(*output, *model);
            if (!desired || *desired != confirmed)
                return std::nullopt;
            // Fixed private composition can resume under capture, effects,
            // rotation or mirroring; these only inhibit adaptive timing.
            return backend::DrmOutput::VrrLocalResumeAuthority {generation, true};
        });
        output->setScanoutPlannerWithCursor([this, model](const base::Size &size, size_t maxOverlays,
                                                           uint64_t nativeCursorNode) {
            // A mode switch can precede publication of the new logical coordinates.
            if (size != model->pixelSize || (capturePending && capturePending(model->name)))
                return scene::OverlayPlan();
            return scene::proposeOverlays(*scene.root(), size, maxOverlays, model->renderScale,
                                          logicalBounds(*model), nativeCursorNode);
        });
        output->setCursorPlanQuery([this, model](const render::OutputRenderContext &context) {
            // The private route already proves its confirmed mapping and
            // native authority. Only its verified, globally available scene
            // cursor may be selected here. Never assume the artwork can be
            // transformed or scaled independently of that output's geometry.
            const bool allowHardware = !cursor.isHardware() && !secureScanout
                    && context.outputId == model->name
                    && context.logicalViewport == logicalBounds(*model)
                    && context.nativeTargetSize == model->pixelSize
                    && displayManager.allowsVrrMapping(DisplayId(model->displayId), model->pixelSize)
                    && !(capturePending && capturePending(model->name));
            return backend::DrmOutput::CursorSelection {
                    cursor::planOutputCursor(cursor.snapshot(), context, allowHardware),
                    cursor.systemNode()->damageId()};
        });
        output->setBeginFrameCallback([this, model, output](double frameTime) {
            compositor.beginOutputFrame(frameTime);
            auto context = renderContext(*model, 0);
            bool cursorOnly = false;
            const bool cursorChanged = output->cursorFrameDemand(context, &cursorOnly);
            if ((capturePending && capturePending(model->name)) || scene.hasDamage(context))
                return render::FrameDemand::Draw;
            const auto contentDemand = compositor.frameDemand(base::Rect(model->position, model->logicalSize()));
            if (contentDemand == render::FrameDemand::Draw)
                return contentDemand;
            if (cursorChanged) {
                if (!cursorOnly)
                    return render::FrameDemand::Draw;
                return contentDemand == render::FrameDemand::CallbacksOnly
                        ? render::FrameDemand::CursorOnlyWithCallbacks
                        : render::FrameDemand::CursorOnly;
            }
            return contentDemand;
        });
        binding.subscriptions.push_back(output->frameCallbacksDue.connect([this, model] {
            compositor.finishIdleFrameCallbacks(base::Rect(model->position, model->logicalSize()),
                                                wayland::nowInMilliseconds(), ++nextFrameToken);
        }));
        const auto frameToken = [this, tokens](uint64_t generation) {
            const auto [entry, inserted] = tokens->try_emplace(generation, 0);
            if (inserted)
                entry->second = ++nextFrameToken;
            return entry->second;
        };
        output->setPrepareCallback([this, model, frameToken, output](render::Renderer &renderer,
                                                                   uint64_t generation) {
            // A stale selection may require fresh texture preparation for
            // this same native frame. Keep its first logical token so any
            // frame callbacks already moved in-flight are still completed.
            const auto token = frameToken(generation);
            const auto lease = output->permitsFifoRoute()
                    ? fifoPacing.imageLease(*output, generation) : 0;
            renderer.setOutputContext(renderContext(*model, token));
            if (renderer.frameTime >= 0)
                renderer.frameTime = compositor.sharedFrameTime(renderer.frameTime);
            compositor.updateTextures(renderer);
            if (lease)
                fifoPacing.imagePrepared(*output, generation, lease);
            compositor.frameSubmittedForOutput(base::Rect(model->position, model->logicalSize()),
                                               token);
        });
        output->setScanoutMetadataCallback([this, model, frameToken, output,
                                             alive = std::weak_ptr<bool>(binding.sceneAcceptance)](
                                                     uint64_t generation)
                -> std::optional<render::OutputRenderContext> {
            if (alive.expired() || (capturePending && capturePending(model->name)))
                return std::nullopt;
            const auto lease = output->permitsFifoRoute()
                    ? fifoPacing.imageLease(*output, generation) : 0;
            if (!compositor.prepareScanoutMetadata() || alive.expired())
                return std::nullopt;
            // Same logical submission token and FIFO preparation as the GL
            // route, but this context never touches the shared EGL renderer.
            const auto token = frameToken(generation);
            auto context = renderContext(*model, token);
            if (lease)
                fifoPacing.imagePrepared(*output, generation, lease);
            if (alive.expired())
                return std::nullopt;
            compositor.frameSubmittedForOutput(context.logicalViewport, token);
            return context;
        });
        output->setRenderCallback([this](render::Renderer &renderer, uint64_t) {
            // A hardware-plane rejection can repaint the same logical
            // frame. Capture must only retain the pixels of its latest paint.
            renderer.setCaptureAttempt(++nextCaptureAttempt);
            scene.render(renderer);
            compositor.outputRendered(renderer);
        });
        output->presentationSubmitted = [this, model](const auto &submission) {
            compositor.abandonUnsubmittedPresentation(
                    base::Rect(model->position, model->logicalSize()), submission);
        };
        binding.subscriptions.push_back(output->imagePresented.connect(
                [this, tokens](uint64_t generation, uint64_t timeNs) {
                    if (tokens->contains(generation))
                        compositor.outputPresented(tokens->at(generation), timeNs);
                }));
        // wl_surface.frame completes when the frame is drawn, not presented:
        // paced by flips, a client behind a queued frame draws every other
        // refresh.
        binding.subscriptions.push_back(output->frameDrawn.connect(
                [this, tokens, alive = std::weak_ptr<bool>(binding.sceneAcceptance)](
                        uint64_t generation, uint64_t aimedNs) {
                    const auto entry = tokens->find(generation);
                    if (entry == tokens->end() || alive.expired())
                        return;
                    const auto token = entry->second;
                    compositor.frameDrawn(wayland::nowInMilliseconds(), token);
                    // Client callbacks can retire this image or its binding.
                    // Never re-read an erased mapping or signal capture for the
                    // replacement generation after a nested discard.
                    const auto current = tokens->find(generation);
                    if (!alive.expired() && current != tokens->end() && current->second == token)
                        compositor.outputDrawn(token, aimedNs);
                }));
        binding.subscriptions.push_back(output->framePresented.connect(
                [this, tokens, model, output](uint32_t, uint64_t generation) {
                    if (!tokens->erase(generation))
                        return;
                    if (securelyPresented && output->lastPresentedFrameWasSecure())
                        securelyPresented(model->displayId);
                }));
        binding.subscriptions.push_back(
                output->frameDiscarded.connect([this, tokens](uint64_t generation) {
                    if (const auto token = tokens->extract(generation))
                        compositor.frameDiscarded(token.mapped());
                }));
        output->setFullRepaintQuery([this, model] {
            return scene.requiresFullRepaint(logicalBounds(*model));
        });
        binding.repaint = compositor.repaintNeeded.connect([output](bool decoration) {
            output->scheduleFrame(decoration ? backend::DrmOutput::Reason::Decoration
                                             : backend::DrmOutput::Reason::Surface);
        });
    }
    for (auto *output : backend->allOutputs())
        output->revalidateVrrRoute();
}

void DisplayRuntime::cancelStartupLowRefresh()
{
    // A nested native TEST_ONLY can call back into topology invalidation while
    // configure() temporarily holds the trial outside this member.
    if (startupRefreshAuthority)
        *startupRefreshAuthority = false;
    startupRefreshAuthority.reset();
    startupRefresh.reset();
}

void DisplayRuntime::prepareStartupLowRefresh(const HardwareSnapshot &hardware,
                                              const DisplayConfiguration &original,
                                              const DisplayPreferences &preferences,
                                              const std::string &proof,
                                              std::function<bool()> saver)
{
    if (std::exchange(startupRefreshConsidered, true))
        return;
    // Snapshot actual resolved Saver at selection, not when the CLI was read.
    if (!saver || !saver() || preferences.pristineStartupProof() != proof
        || !backend || nativeConfigure || secureScanout || carryOverWhileSecure
        || !backend->session() || !backend->session()->isActive()
        || hardware.displays.size() != 1 || original.displays.size() != 1
        || outputModels.size() != 1 || !original.placements.empty()
        || !original.mirrorGroups.empty())
        return;
    const auto &physical = hardware.displays.front();
    const auto &request = original.displays.front();
    const auto outputs = backend->allOutputs();
    if (outputs.size() != 1 || outputs.front()->backend() != backend
        || !outputs.front()->permitsStartupLowRefresh()
        || backend->usesForeignRenderer() || backend->driverName().empty()
        || physical.connectionType != DisplayConnectionType::Internal
        || physical.edidKey.empty() || physical.physicalSizeMm.isEmpty()
        || outputs.front()->hasTiledTopology() || physical.pathTopology.size() != 2 || physical.baseConnectorKey != outputs.front()->portPath()
        || physical.sessionId != request.display || original.primary != request.display
        || outputModels.front()->displayId != request.display.value()
        || !request.enabled || request.rotation != DisplayRotation::Normal
        || isPoweredOff(request.display) || !physical.nativeMode
        || request.mode != *physical.nativeMode
        || outputModels.front()->transform != compositor::Output::Transform::Normal
        || outputModels.front()->pixelSize != request.mode.pixelSize
        || (!outputModels.front()->nativeContentRect.isEmpty()
            && outputModels.front()->nativeContentRect != base::Rect(request.mode.pixelSize)))
        return;

    auto *output = outputs.front();
    const drmModeModeInfo originalNative = output->mode();
    // The exact lookup used by configureExact must identify the same original
    // enumerated mode. The public signature alone omits vscan and sync fields.
    if (displayModeFromNative(originalNative) != request.mode)
        return;
    const auto lowerNative = backend::startupLowerRefreshMode(output->modes(), originalNative);
    if (!lowerNative)
        return;
    auto lower = original;
    lower.displays.front().mode = displayModeFromNative(*lowerNative);
    if (std::ranges::count(physical.modes, lower.displays.front().mode) != 1)
        return;

    const auto epoch = backend->topologyEpoch();
    const auto nativeEpoch = output->nativeEpoch();
    startupRefreshAuthority = std::make_shared<bool>(true);
    const auto stillCurrent = [this, alive = std::weak_ptr<bool>(startupRefreshAuthority),
                               saver = std::move(saver), preferences, proof,
                               weakOutput = output->weakPtr(), epoch,
                               nativeEpoch, originalNative, lowerNative = *lowerNative,
                               originalPublic = request.mode,
                               lowerPublic = lower.displays.front().mode,
                               base = original.base, id = request.display,
                               persistentKey = physical.persistentKey] {
        const auto token = alive.lock();
        if (!token || !*token || !saver() || !backend || secureScanout || carryOverWhileSecure
            || !backend->session() || !backend->session()->isActive()
            || backend->topologyEpoch() != epoch || isPoweredOff(id)
            || preferences.pristineStartupProof() != proof)
            return false;
        const auto &hardwareNow = displayManager.hardware();
        const auto &applied = displayManager.applied();
        if (!hardwareNow || hardwareNow->compositorInstanceId != base.compositorInstanceId
            || hardwareNow->topologyGeneration != base.topologyGeneration
            || hardwareNow->displays.size() != 1
            || hardwareNow->displays.front().sessionId != id
            || hardwareNow->displays.front().persistentKey != persistentKey
            || hardwareNow->displays.front().nativeMode != originalPublic
            || !applied || applied->compositorInstanceId != base.compositorInstanceId
            || applied->topologyGeneration != base.topologyGeneration
            || applied->revision != base.appliedRevision || !applied->logicalDisplays.empty()
            || outputModels.size() != 1 || outputModels.front()->displayId != id.value())
            return false;

        const auto current = backend->allOutputs();
        auto *output = weakOutput.get();
        if (!output || current.size() != 1 || current.front() != output
            || output->backend() != backend || backend->usesForeignRenderer()
            || !output->permitsStartupLowRefresh()
            || output->hasTiledTopology() || output->nativeEpoch() != nativeEpoch
            || !backend::sameNativeTiming(output->mode(), originalNative)
            || displayModeFromNative(output->mode()) != originalPublic)
            return false;
        // Match both exact timings again: a stale candidate or changed list
        // is never a license to commit an alternative native mode.
        const auto selected = backend::startupLowerRefreshMode(output->modes(), originalNative);
        return selected && backend::sameNativeTiming(*selected, lowerNative)
                && displayModeFromNative(*selected) == lowerPublic;
    };

    if (!stillCurrent()) {
        cancelStartupLowRefresh();
        return;
    }
    startupRefresh = std::make_unique<StartupRefreshTrial>(
            original, std::move(lower), std::move(stillCurrent));
}

ConfigurationResult DisplayRuntime::configure(const DisplayConfiguration &configuration,
                                              NativeDisplayDelegate::ConfigureMode mode)
{
    const auto exact = [&](const DisplayConfiguration &candidate,
                           NativeDisplayDelegate::ConfigureMode phase) {
        auto result = nativeConfigure ? nativeConfigure(candidate, phase)
                                      : configureExact(candidate, phase);
        if (!result.succeeded && result.error.code == DisplayErrorCode::RevertFailed
            && displayManager.applied())
            requireNativeRecovery();
        return result;
    };
    int startupRounds = 0;
    if (startupRefresh) {
        auto trial = std::move(startupRefresh);
        if (mode == NativeDisplayDelegate::ConfigureMode::TestOnly
            && trial->matchesOriginal(configuration)) {
            auto outcome = trial->test(configuration, [&](const auto &lower) {
                bool definitive = false;
                auto result = configureExact(lower, mode, &definitive, trial->nativeAuthority());
                return StartupRefreshTrial::NativeTest {std::move(result), definitive};
            });
            if (outcome.decision == StartupRefreshTrial::Decision::Selected) {
                startupRefresh = std::move(trial);
                CF_INFO(cfCompositor) << "Startup refresh selected an enumerated lower mode";
                return std::move(outcome.result);
            }
            cancelStartupLowRefresh();
            if (outcome.decision != StartupRefreshTrial::Decision::TryOriginal)
                return std::move(outcome.result);
            // Only a definitive rejected native TEST_ONLY of the low mode
            // authorizes the original request; reserve its spent budget round.
            startupRounds = 1;
            CF_INFO(cfCompositor) << "Startup lower refresh rejected; testing original mode";
        } else if (trial->tested()) {
            const bool authorized = mode == NativeDisplayDelegate::ConfigureMode::Commit
                    && trial->authorizesCommit(configuration);
            if (!authorized) {
                cancelStartupLowRefresh();
                return StartupRefreshTrial::stale();
            }
            // The replay grant was consumed by authorizesCommit, but the
            // authority has to remain live during native preparation and the
            // commit's own TEST_ONLY. Native route checks alone cannot detect
            // an intervening preference/profile change.
            auto committed = configureExact(configuration, mode, nullptr, trial->nativeAuthority());
            cancelStartupLowRefresh();
            return committed; // Never offer an alternative actual mode.
        } else {
            cancelStartupLowRefresh();
        }
    }
    if (!configuration.allowModeFallback || mode != NativeDisplayDelegate::ConfigureMode::TestOnly)
        return exact(configuration, mode);
    if (!displayManager.hardware())
        return {false,
                false,
                {DisplayErrorCode::Unavailable, "No hardware snapshot", {}},
                std::nullopt};
    const auto hardware = *displayManager.hardware();
    const uint64_t revision = displayManager.applied() ? displayManager.applied()->revision : 0;
    const auto validated =
            DisplayConfigurationValidator::validateExtended(hardware, revision, configuration);
    if (!validated.succeeded)
        return {false, false, validated.error, std::nullopt};
    std::vector<backend::DrmFallbackHead> heads;
    for (const auto &request : validated.normalized.displays) {
        const auto physical = std::find_if(hardware.displays.begin(), hardware.displays.end(),
                                           [&](const auto &item) {
                                               return item.sessionId == request.display;
                                           });
        backend::DrmFallbackHead head;
        head.connectorName = physical->connectorName;
        head.baseConnectorKey = physical->devicePath + ':' + physical->baseConnectorKey;
        head.internal =
                !request.enabled || physical->connectionType != DisplayConnectionType::External;
        const auto append = [&](const DisplayMode &candidate, bool preferred) {
            head.modes.push_back({candidate.stableKey(), candidate.pixelSize.width(),
                               candidate.pixelSize.height(), candidate.refreshMilliHz,
                               candidate.pixelClockKHz, preferred});
        };
        append(request.mode, true);
        if (!head.internal) {
            for (const auto &candidate : physical->modes) {
                if (candidate.pixelClockKHz > 0
                    && candidate.pixelClockKHz < request.mode.pixelClockKHz
                    && candidate.pixelSize.width() <= request.mode.pixelSize.width()
                    && candidate.pixelSize.height() <= request.mode.pixelSize.height()
                    && candidate.refreshMilliHz <= request.mode.refreshMilliHz)
                    append(candidate, false);
            }
        }
        heads.push_back(head);
    }
    ConfigurationResult last;
    DisplayConfiguration selected;
    const uint64_t epoch = backend ? backend->topologyEpoch() : 0;
    int testRounds = startupRounds;
    std::vector<std::string> diagnostics;
    auto plan = backend::DrmModeFallbackPlanner::choose(
            heads,
            [&](const auto &modes) {
                const auto current = [&] {
                    return displayManager.hardware()
                            && displayManager.hardware()->topologyGeneration
                            == hardware.topologyGeneration
                            && (!backend || backend->topologyEpoch() == epoch);
                };
                if (testRounds >= 7)
                    return backend::DrmFallbackTestResult {false, {}, last.error.message, false};
                if (!current()) {
                    last = {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware invalidated during recovery testing",
                             {}},
                            std::nullopt};
                    return backend::DrmFallbackTestResult {false, {}, last.error.message, false};
                }
                selected = validated.normalized;
                selected.allowModeFallback = false;
                for (size_t i = 0; i < modes.size(); ++i) {
                    auto &request = selected.displays[i];
                    for (const auto &physical : hardware.displays) {
                        if (physical.sessionId != request.display)
                            continue;
                        for (const auto &candidate : physical.modes)
                            if (candidate.stableKey() == modes[i].key)
                                request.mode = candidate;
                    }
                }
                const auto checked = DisplayConfigurationValidator::validateExtended(
                        hardware, revision, selected);
                if (!checked.succeeded) {
                    last = {false, false, checked.error, std::nullopt};
                    return backend::DrmFallbackTestResult {false, {}, last.error.message};
                }
                selected = checked.normalized;
                ++testRounds;
                last = exact(selected, NativeDisplayDelegate::ConfigureMode::TestOnly);
                int resources = 0;
                while (!last.succeeded && last.error.code == DisplayErrorCode::TestFailed
                       && current() && testRounds < 7 && resources < 3 && backend
                       && backend->tryNextConfigurationResources()) {
                    if (!current())
                        break;
                    bindFrames();
                    ++resources;
                    ++testRounds;
                    CF_INFO(cfCompositor)
                            << "Retrying native route/buffer allocation, round" << testRounds;
                    last = exact(selected, NativeDisplayDelegate::ConfigureMode::TestOnly);
                }
                std::vector<std::string> keys;
                for (size_t i = 0; i < modes.size(); ++i)
                    keys.push_back(heads[i].connectorName + '=' + modes[i].key);
                diagnostics.push_back(
                        std::format("round {} [{}]: {}", testRounds, base::strings::join(keys, ","),
                                    last.succeeded ? std::string("passed") : last.error.message));
                CF_INFO(cfCompositor) << "Display recovery" << diagnostics.back();
                if (!current())
                    last = {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware invalidated during recovery testing",
                             {}},
                            std::nullopt};
                std::vector<std::string> failedGroups;
                for (const auto &id : last.error.affectedDisplays) {
                    for (const auto &physical : hardware.displays)
                        if (physical.sessionId == id)
                            failedGroups.push_back(physical.devicePath + ':'
                                                   + physical.baseConnectorKey);
                }
                return backend::DrmFallbackTestResult {
                        last.succeeded, failedGroups, last.error.message,
                        last.error.code == DisplayErrorCode::TestFailed};
            },
            7);
    if (!plan && last.error.code == DisplayErrorCode::TestFailed && testRounds < 8
        && validated.normalized.displays.size() > 1 && displayManager.hardware()
        && displayManager.hardware()->topologyGeneration == hardware.topologyGeneration
        && (!backend || backend->topologyEpoch() == epoch)) {
        selected = validated.normalized;
        selected.allowModeFallback = false;
        DisplayId survivor = selected.primary;
        for (const auto &physical : hardware.displays)
            if (physical.connectionType == DisplayConnectionType::Internal)
                for (const auto &request : selected.displays)
                    if (request.enabled && request.display == physical.sessionId)
                        survivor = physical.sessionId;
        selected.primary = survivor;
        selected.placements.clear();
        selected.mirrorGroups.clear();
        std::vector<std::string> disabled;
        for (auto &request : selected.displays) {
            if (request.display != survivor && request.enabled)
                disabled.push_back(request.display.value());
            request.enabled = request.display == survivor;
        }
        if (!disabled.empty()) {
            const auto checked =
                    DisplayConfigurationValidator::validateExtended(hardware, revision, selected);
            if (checked.succeeded) {
                selected = checked.normalized;
                ++testRounds;
                CF_WARNING(cfCompositor) << "Testing single-output rescue on" << survivor.value();
                last = exact(selected, NativeDisplayDelegate::ConfigureMode::TestOnly);
                if (!displayManager.hardware()
                    || displayManager.hardware()->topologyGeneration != hardware.topologyGeneration
                    || (backend && backend->topologyEpoch() != epoch))
                    last = {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware invalidated during single-output rescue",
                             {}},
                            std::nullopt};
                if (last.succeeded)
                    plan = backend::DrmFallbackPlan {
                            {}, disabled, "Single-output rescue", testRounds};
            }
        }
    }
    if (!plan) {
        last.succeeded = false;
        last.error.message +=
                std::format("; recovery exhausted after {} candidate rounds", testRounds);
        return last;
    }
    last.selected = selected;
    last.degraded = !plan->downgradedConnectors.empty();
    last.error.code = DisplayErrorCode::None;
    last.error.affectedDisplays.clear();
    for (size_t i = 0; i < selected.displays.size(); ++i)
        if (selected.displays[i].mode.stableKey()
                    != validated.normalized.displays[i].mode.stableKey()
            || selected.displays[i].enabled != validated.normalized.displays[i].enabled)
            last.error.affectedDisplays.push_back(selected.displays[i].display);
    if (last.degraded)
        last.error.message = std::format(
                "Recovery selected a degraded configuration for {} after {} test rounds. {}",
                base::strings::join(plan->downgradedConnectors, ","), testRounds,
                base::strings::join(diagnostics, "; "));
    return last;
}

ConfigurationResult DisplayRuntime::configureExact(const DisplayConfiguration &configuration,
                                                   NativeDisplayDelegate::ConfigureMode mode,
                                                   bool *definitiveTestRejection,
                                                   const std::function<bool()> &authority)
{
    if (definitiveTestRejection)
        *definitiveTestRejection = false;
    if (!displayManager.hardware())
        return {false, false, {DisplayErrorCode::Unavailable, "No hardware snapshot", {}}, std::nullopt};
    const uint64_t revision = displayManager.applied() ? displayManager.applied()->revision : 0;
    const auto result = cutefish::display::DisplayConfigurationValidator::validateExtended(
            *displayManager.hardware(), revision, configuration);
    if (!result.succeeded)
        return cutefish::display::ConfigurationResult {false, false, result.error, std::nullopt};
    if (backend) {
        std::vector<cutefish::backend::DrmOutput::Configuration> changes;
        bool changed = false;
        const auto outputs = backend->allOutputs();
        if (outputs.size() != outputModels.size() || hasPrivateOwner(backend->allOutputs(true)))
            return {false, false,
                    {DisplayErrorCode::StaleConfiguration, "Native outputs changed during configuration", {}},
                    std::nullopt};
        for (size_t index = 0; index < outputs.size(); ++index) {
            auto *output = outputs[index];
            const cutefish::display::DisplayId id(outputModels.at(index)->displayId);
            for (const auto &request : result.normalized.displays) {
                if (request.display != id)
                    continue;
                auto selected = output->mode();
                bool found = !request.enabled;
                for (const auto &native : output->modes()) {
                    if (matchesNativeMode(request.mode, native)) {
                        selected = native;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return cutefish::display::ConfigurationResult {
                            false,
                            false,
                            {cutefish::display::DisplayErrorCode::UnsupportedMode,
                             "The requested native mode is unavailable",
                             {id}},
                            std::nullopt};
                const bool blanked =
                        request.enabled && isPoweredOff(id) && output->requiresSoftwareBlanking();
                const bool enabled = request.enabled && (!isPoweredOff(id) || blanked);
                changed |= output->isEnabled() != enabled || output->isBlanked() != blanked
                        || output->size() != request.mode.pixelSize
                        || output->mode().clock != selected.clock
                        || output->mode().flags != selected.flags
                        || output->mode().htotal != selected.htotal
                        || output->mode().vtotal != selected.vtotal;
                changes.push_back({output, selected, enabled, blanked});
            }
        }
        // The validator permits partial requests, and the ordinary native
        // configure path leaves omitted connectors alone. But the resulting
        // logical layout only contains requested enabled destinations. Do
        // not let such a partial batch hide a still-live private CRTC from
        // the native fixed-first transaction or from publication.
        if (hasPrivateOwner(outputs)) {
            for (size_t index = 0; index < outputs.size(); ++index) {
                auto *output = outputs[index];
                if (!(output->isEnabled() || output->hasUnconfirmedPrivateScanout())
                    || std::ranges::any_of(changes, [output](const auto &change) {
                           return change.output == output;
                       }))
                    continue;
                return {false, false,
                        {DisplayErrorCode::InvalidLayout,
                         "Explicitly configure every live native route while private VRR is owned",
                         {DisplayId(outputModels.at(index)->displayId)}},
                        std::nullopt};
            }
        }
        if (mode == NativeDisplayDelegate::ConfigureMode::Commit && !authority
            && completeNativePlan(*backend, changes)) {
            for (auto &route : changes) {
                if (!freshPrivateRoute(route))
                    continue;
                const auto index = std::ranges::find(outputs, route.output) - outputs.begin();
                const DisplayId id(outputModels.at(index)->displayId);
                const auto bounds = result.logicalBounds.find(id);
                const auto request = std::ranges::find_if(result.normalized.displays,
                        [&id](const auto &candidate) { return candidate.display == id; });
                route.reservePrivateVrr = !isMirrorMember(result.normalized, id)
                        && bounds != result.logicalBounds.end()
                        && request != result.normalized.displays.end()
                        && vrrMapping(*request, bounds->second, route.mode);
            }
        }
        requireSoftwarePeers(outputs, changes);
        // A local recovery can deliberately leave a logically On route
        // verified dark. A complete layout request still lists that route
        // as enabled, even when the user only changes another display.
        // Keep its existing recovery ticket (or bounded failed state) when
        // its own confirmed native mode and logical mapping are unchanged.
        // Explicit power commands and real changes to this route still go
        // through the native transaction.
        const auto keepDarkRecovery = [&](const auto &change) {
            const auto *output = change.output;
            const auto stillDarkRecovery = [&] {
                return !output->isEnabled()
                        && (output->hasPendingVrrLocalResume() || output->hasFailedVrrLocalResume())
                        && backend::sameNativeTiming(change.mode, output->mode());
            };
            if (!change.enabled || change.blanked || !stillDarkRecovery()
                || output->hasUnconfirmedPrivateScanout() || !stillDarkRecovery())
                return false;
            const auto index = std::ranges::find(outputs, output) - outputs.begin();
            const auto &model = *outputModels.at(index);
            const DisplayId id(model.displayId);
            const auto binding = boundOutputs.find(change.output);
            const auto desired = desiredVrrDestination(*output, model);
            if (!desired || binding == boundOutputs.end()
                || desired != binding->second.confirmedVrrDestination)
                return false;
            const auto &logical = displayManager.applied()->logicalDisplays;
            const auto current = std::ranges::find_if(logical, [&id](const auto &display) {
                return display.hasDestination(id);
            });
            if (current == logical.end())
                return false;
            std::vector<DisplayId> destinations {id};
            for (const auto &group : result.normalized.mirrorGroups)
                if (std::ranges::find(group, id) != group.end()) {
                    destinations = group;
                    break;
                }
            if (current->destinations != destinations)
                return false;
            const auto source = std::ranges::find_if(result.normalized.displays,
                    [&destinations](const auto &request) { return request.display == destinations.front(); });
            const auto bounds = result.logicalBounds.find(destinations.front());
            return source != result.normalized.displays.end() && source->enabled
                    && bounds != result.logicalBounds.end() && bounds->second == current->bounds
                    && source->scale == current->scale && source->rotation == current->rotation;
        };
        std::erase_if(changes, keepDarkRecovery);
        const auto losesNativeMapping = [&](const auto &change) {
            if (!change.output->usesPrivateCursorPolicy() || !change.enabled)
                return false;
            const auto index = std::ranges::find(outputs, change.output) - outputs.begin();
            const DisplayId id(outputModels.at(index)->displayId);
            if (!displayManager.allowsVrrMapping(id, change.output->size()))
                return false;
            const auto request = std::ranges::find_if(result.normalized.displays,
                    [&id](const auto &candidate) { return candidate.display == id; });
            const auto bounds = result.logicalBounds.find(id);
            return isMirrorMember(result.normalized, id) || bounds == result.logicalBounds.end()
                    || request == result.normalized.displays.end()
                    || !vrrMapping(*request, bounds->second, change.mode)
                    || (displayManager.allowsDirectScanout(id, change.output->size())
                        && !directMapping(*request, bounds->second, change.mode));
        };
        changed |= std::ranges::any_of(changes, [&](const auto &change) {
            return nativeChangeNeeded(change) || losesNativeMapping(change);
        });
        filterIndependentNativeChanges(outputs, changes, losesNativeMapping);
        NativeTransactionScope nativeTransaction(nativeTransactionDepth,
                [this] { reevaluateVrrLocalResumes(); });
        backend::DrmCommitStatus status = backend::DrmCommitStatus::Success;
        backend::DrmDeviceApi *failedDevice = nullptr;
        std::string diagnostic;
        if (changed && !changes.empty()
            && !cutefish::backend::DrmOutput::configure(
                    changes,
                    mode == cutefish::display::NativeDisplayDelegate::ConfigureMode::TestOnly,
                    &status, &diagnostic, &failedDevice, authority)) {
            std::vector<DisplayId> affected;
            const auto current = backend->allOutputs();
            for (size_t i = 0; i < current.size() && i < outputModels.size(); ++i)
                if (failedDevice && current[i]->backend()
                    && current[i]->backend()->device() == failedDevice)
                    affected.push_back(DisplayId(outputModels[i]->displayId));
            if (definitiveTestRejection)
                *definitiveTestRejection = mode == NativeDisplayDelegate::ConfigureMode::TestOnly
                        && status == backend::DrmCommitStatus::TestFailed && failedDevice;
            if (status == backend::DrmCommitStatus::RollbackFailed)
                requireNativeRecovery();
            return cutefish::display::ConfigurationResult {
                    false,
                    false,
                    {status == backend::DrmCommitStatus::RollbackFailed
                             ? DisplayErrorCode::RevertFailed
                             : status == backend::DrmCommitStatus::TestFailed
                                     || status == backend::DrmCommitStatus::TransferUnavailable
                             ? DisplayErrorCode::TestFailed
                             : status == backend::DrmCommitStatus::Invalidated
                             ? DisplayErrorCode::StaleConfiguration
                             : status == backend::DrmCommitStatus::PreparationFailed
                             ? DisplayErrorCode::ResourceExhausted
                             : DisplayErrorCode::CommitFailed,
                     diagnostic, affected},
                    std::nullopt};
        }
        if (mode == NativeDisplayDelegate::ConfigureMode::Commit && changed)
            for (const auto &change : changes)
                if (const auto binding = boundOutputs.find(change.output); binding != boundOutputs.end())
                    binding->second.resumeGeneration = ++nextResumeGeneration;
    }
    return cutefish::display::ConfigurationResult {true, false, {}, std::nullopt};
}

bool DisplayRuntime::hasAuthoritativePowerLayout() const
{
    return powerLayoutStable && displayManager.applied()
            && !displayManager.applied()->logicalDisplays.empty();
}

void DisplayRuntime::setPowerLayoutStable(bool stable)
{
    if (powerLayoutStable == stable)
        return;
    powerLayoutStable = stable;
    if (stable) {
        pruneAutoWakeDestinations();
        refreshVrrRouteAuthorities();
    }
    if (backend)
        for (auto *output : backend->allOutputs())
            output->revalidateVrrRoute();
    if (backend && cursorRouter && displayManager.applied())
        selectCursorSink();
    reevaluateVrrLocalResumes();
    powerChanged();
}

std::vector<DisplayId> DisplayRuntime::poweredOnDestinations() const
{
    std::vector<DisplayId> result;
    if (hasAuthoritativePowerLayout())
        for (const auto &logical : displayManager.applied()->logicalDisplays)
            for (const auto &id : logical.destinations)
                if (!isPoweredOff(id))
                    result.push_back(id);
    return result;
}

std::vector<DisplayId> DisplayRuntime::autoWakeDestinations() const
{
    std::vector<DisplayId> result;
    if (hasAuthoritativePowerLayout())
        for (const auto &logical : displayManager.applied()->logicalDisplays)
            for (const auto &id : logical.destinations)
                if (wakeOnInput.contains(id) && isPoweredOff(id))
                    result.push_back(id);
    return result;
}

void DisplayRuntime::pruneAutoWakeDestinations()
{
    // A recovery placeholder or an unconfirmed preview is not a committed
    // logical disable. Keep existing power state and wake ownership until
    // the actual configuration is authoritative.
    // Physical disappearance is separately proved and pruned by reprobe().
    if (!hasAuthoritativePowerLayout())
        return;
    // A disabled logical destination must not retain an idle-owned Off
    // state forever. Manual Off states are intentionally not touched here.
    const auto active = autoWakeDestinations();
    for (auto it = wakeOnInput.begin(); it != wakeOnInput.end();) {
        if (std::find(active.begin(), active.end(), *it) != active.end()) {
            ++it;
            continue;
        }
        powerStates.erase(*it);
        it = wakeOnInput.erase(it);
    }
}

ConfigurationResult DisplayRuntime::setPower(const std::vector<DisplayId> &displays,
                                             NativeDisplayDelegate::PowerState state,
                                             PowerOrigin origin)
{
    if (!displayManager.applied())
        return {false,
                false,
                {DisplayErrorCode::Unavailable, "No applied display state", {}},
                std::nullopt};
    if (origin == PowerOrigin::Idle) {
        const auto eligible = poweredOnDestinations();
        if (displays.empty() || state != NativeDisplayDelegate::PowerState::Off
            || std::any_of(displays.begin(), displays.end(), [&](const auto &id) {
                   return std::find(eligible.begin(), eligible.end(), id) == eligible.end();
               }))
            return {false, false,
                    {DisplayErrorCode::InvalidLayout, "Invalid idle power destinations", {}},
                    std::nullopt};
    }
    auto next = powerStates;
    const auto nextState = [&next](const DisplayId &id) {
        const auto found = next.find(id);
        return found == next.end() ? NativeDisplayDelegate::PowerState::On : found->second;
    };
    for (const auto &id : displays) {
        bool known = false;
        for (const auto &physical : displayManager.applied()->physicalDisplays)
            known |= physical.sessionId == id;
        if (!known)
            return {false,
                    false,
                    {DisplayErrorCode::UnknownOutput, "Unknown power target", {id}},
                    std::nullopt};
    }
    for (const auto &physical : displayManager.applied()->physicalDisplays) {
        if (displays.empty() || std::ranges::find(displays, physical.sessionId) != displays.end())
            next.insert_or_assign(physical.sessionId, state);
    }
    bool hasActiveOutput = false;
    bool allOff = true;
    for (const auto &logical : displayManager.applied()->logicalDisplays) {
        for (const auto &id : logical.destinations) {
            hasActiveOutput = true;
            allOff &= nextState(id) != NativeDisplayDelegate::PowerState::On;
        }
    }
    // Install the shield and secure KMS policy before powering off the last display.
    if (state != NativeDisplayDelegate::PowerState::On && hasActiveOutput && allOff
        && lockRequested)
        lockRequested();
    if (backend) {
        std::vector<backend::DrmOutput::Configuration> changes;
        const auto outputs = backend->allOutputs();
        if (outputs.size() != outputModels.size() || hasPrivateOwner(backend->allOutputs(true)))
            return {false, false,
                    {DisplayErrorCode::StaleConfiguration, "Native outputs changed during power configuration", {}},
                    std::nullopt};
        for (size_t index = 0; index < outputs.size(); ++index) {
            const DisplayId id(outputModels.at(index)->displayId);
            auto *output = outputs[index];
            bool active = false;
            for (const auto &logical : displayManager.applied()->logicalDisplays)
                active |= logical.hasDestination(id);
            auto selected = output->mode();
            for (const auto &physical : displayManager.applied()->physicalDisplays) {
                if (physical.sessionId != id || !physical.currentMode)
                    continue;
                bool found = false;
                for (const auto &native : output->modes()) {
                    const auto &mode = *physical.currentMode;
                    if (matchesNativeMode(mode, native)) {
                        selected = native;
                        found = true;
                        break;
                    }
                }
                if (active && !found)
                    return {false,
                            false,
                            {DisplayErrorCode::UnsupportedMode,
                             "The applied native mode is unavailable",
                             {id}},
                            std::nullopt};
            }
            const bool off = nextState(id) != NativeDisplayDelegate::PowerState::On;
            // Virtual scanouts need a black framebuffer instead of a detached CRTC.
            const bool blanked = active && off && output->requiresSoftwareBlanking();
            changes.push_back({output, selected, active && (!off || blanked), blanked});
        }
        // DPMS can change the effective native topology without republishing
        // logical displays (for example a docked laptop's powered-off panel).
        // Never convert a previously used public route into a private owner.
        if (hasAuthoritativePowerLayout() && displayManager.hardware()
            && hasCurrentAppliedLayout(*displayManager.applied(), *displayManager.hardware())
            && completeNativePlan(*backend, changes)) {
            for (auto &route : changes) {
                if (!freshPrivateRoute(route))
                    continue;
                const auto index = std::ranges::find(outputs, route.output) - outputs.begin();
                const DisplayId id(outputModels.at(index)->displayId);
                route.reservePrivateVrr = displayManager.allowsVrrMapping(
                        id, base::Size(route.mode.hdisplay, route.mode.vdisplay));
            }
        }
        requireSoftwarePeers(outputs, changes);
        // An explicit power command can cancel a pending private recovery
        // even if this CRTC has already gone dark. Only unrelated unchanged
        // routes may be omitted from the native transaction.
        const auto powerTarget = [&](const auto &change) {
            const auto index = std::ranges::find(outputs, change.output) - outputs.begin();
            const DisplayId id(outputModels.at(index)->displayId);
            return displays.empty() || std::ranges::find(displays, id) != displays.end();
        };
        filterIndependentNativeChanges(outputs, changes, powerTarget);
        // A verified Off during local recovery is not a request to wake
        // that CRTC as a side effect of another destination's power change.
        std::erase_if(changes, [&powerTarget](const auto &change) {
            return !powerTarget(change) && change.enabled && !change.blanked
                    && (change.output->hasPendingVrrLocalResume()
                        || change.output->hasFailedVrrLocalResume());
        });
        NativeTransactionScope nativeTransaction(nativeTransactionDepth,
                [this] { reevaluateVrrLocalResumes(); });
        backend::DrmCommitStatus status;
        std::string diagnostic;
        if (!changes.empty() && !backend::DrmOutput::configure(changes, false, &status, &diagnostic)) {
            if (status == backend::DrmCommitStatus::RollbackFailed)
                requireNativeRecovery();
            return {false,
                    false,
                    {status == backend::DrmCommitStatus::RollbackFailed
                             ? DisplayErrorCode::RevertFailed
                             : DisplayErrorCode::CommitFailed,
                     diagnostic,
                     {}},
                    std::nullopt};
        }
        for (const auto &change : changes)
            if (const auto binding = boundOutputs.find(change.output); binding != boundOutputs.end())
                binding->second.resumeGeneration = ++nextResumeGeneration;
    }
    for (const auto &physical : displayManager.applied()->physicalDisplays) {
        if (!displays.empty() && std::ranges::find(displays, physical.sessionId) == displays.end())
            continue;
        if (state == NativeDisplayDelegate::PowerState::On)
            wakeOnInput.erase(physical.sessionId);
        else if (origin == PowerOrigin::Idle || displays.empty()) {
            // External all-off and the internal idle policy own only the
            // displays they actually turned off.
            if (!isPoweredOff(physical.sessionId))
                wakeOnInput.insert(physical.sessionId);
        } else {
            // Explicit targeted Off/Standby/Suspend takes precedence even
            // if this destination was already idle-off (e.g. the closed lid).
            wakeOnInput.erase(physical.sessionId);
        }
    }
    powerStates = std::move(next);
    pruneAutoWakeDestinations();
    refreshVrrRouteAuthorities();
    if (backend)
        for (auto *output : backend->allOutputs())
            output->revalidateVrrRoute();
    // With every display off nothing draws, so closing windows finish now.
    if (std::all_of(displayManager.applied()->physicalDisplays.begin(),
                    displayManager.applied()->physicalDisplays.end(),
                    [this](const auto &physical) { return isPoweredOff(physical.sessionId); }))
        scene.retireClosing();
    if (backend && secureScanout && securelyPresented) {
        for (size_t index = 0; index < backend->allOutputs().size(); ++index) {
            if (backend->allOutputs()[index]->lastPresentedFrameWasSecure())
                securelyPresented(outputModels.at(index)->displayId);
        }
    }

    if (cursorRouter) {
        const auto outputs = backend ? backend->allOutputs() : std::vector<backend::DrmOutput *>{};
        if (backend)
            selectCursorSink(); // The actual power commit may have established cursor clear.
        if (!hasPrivateOwner(outputs) && (!backend || !hasPrivateOwner(backend->allOutputs(true))))
            cursorRouter->refresh(); // Preserve ordinary hardware cursor restoration.
    }
    reevaluateVrrLocalResumes();
    powerChanged();
    return {true, false, {}, displayManager.applied()};
}

void DisplayRuntime::selectCursorSink()
{
    // This decision is about native ownership, not whether a panel is lit.
    // Keep the scene cursor selected through Off, logical publication and On.
    // Without verified native detach, suppress the software cursor globally
    // without programming a legacy plane or drawing a second cursor.
    const auto outputs = backend->allOutputs();
    const auto retiring = backend->allOutputs(true);
    if (hasPrivateOwner(outputs) || hasPrivateOwner(retiring)) {
        // Cursor::isHardware is global. Routing to a mixture of ordinary
        // hardware and private software sinks would lose or duplicate the
        // cursor when crossing outputs. Once every private owner has proved
        // its native cursor detached, draw the scene cursor on all outputs.
        const bool ready = !hasPrivateOwner(retiring)
                && std::ranges::all_of(outputs, [](const auto *output) {
                       if (output->usesPrivateCursorPolicy())
                           return output->privateSoftwareCursorReady();
                       return !output->isEnabled() || output->ordinarySoftwareCursorReady();
                   });
        cursor.setSink(ready ? nullptr : &suppressedCursor);
        if (ready && privateCursorReady)
            privateCursorReady();
        return;
    }
    for (auto *output : outputs)
        output->restoreOrdinaryHardwareCursor();
    const auto *primary = displayManager.primaryDisplay();
    bool uniform = primary != nullptr;
    for (const auto &logical : displayManager.applied()->logicalDisplays) {
        uniform &= primary && logical.scale == primary->scale
                && logical.rotation == DisplayRotation::Normal && logical.destinations.size() == 1;
    }
    cursor.setSink(uniform ? cursorRouter : nullptr);
}

void DisplayRuntime::requireNativeRecovery()
{
    displayManager.clearApplied(displayManager.hardware()->topologyGeneration);
    if (backend)
        backend->invalidateOutputsLater();
}

void DisplayRuntime::publish()
{
    fifoPacing.publishAfter([this] { return publishLayout(); });
}

FifoPacingBridge::Routes DisplayRuntime::publishLayout()
{
    if (!displayManager.applied()) {
        invalidateVrrResumeAuthorities();
        for (auto &[output, binding] : boundOutputs)
            binding.trustedVrrRoute.reset();
        if (backend) {
            for (auto *output : backend->allOutputs())
                output->setDirectScanoutEnabled(false);
        }
        // Unpublished, not gone: the wl_output globals stay announced until a
        // reprobe finds them missing.
        outputGlobal = nullptr;
        compositor.setOutputViews({});
        inputManager.setTopology({});
        windowManager.setOutputBounds({});
        scene.setSize({0, 0});
        const bool privateOwner = backend && (hasPrivateOwner(backend->allOutputs())
                || hasPrivateOwner(backend->allOutputs(true)));
        cursor.setSink(privateOwner ? &suppressedCursor : nullptr);
        if (cursorRouter) {
            if (privateOwner)
                cursorRouter->setTargetsWhileDetached({});
            else
                cursorRouter->setTargets({});
        }
        return {};
    }
    pruneAutoWakeDestinations();
    refreshVrrRouteAuthorities();
    captureOutgoingFrames();
    startStartupCover();
    updatingOutput = true;
    if (maximumScaleChanged) {
        double scale = 0;
        for (const auto &logical : displayManager.applied()->logicalDisplays)
            scale = std::max(scale, logical.scale.value());
        if (scale > 0)
            maximumScaleChanged(scale);
    }
    const auto &models = outputModels;
    // The empty baseline between a reprobe and its configuration disables no
    // display, so no global is withdrawn.
    const bool baseline = displayManager.applied()->logicalDisplays.empty();
    std::vector<cutefish::compositor::Compositor::OutputView> views;
    std::vector<base::Rect> topology;
    std::set<std::string> logicalViews;
    FifoPacingBridge::Routes fifoRoutes;
    base::Rect desktop;
    base::Rect rotating;
    base::Rect carried;
    for (int index = 0; index < models.size(); ++index) {
        auto *model = models.at(index);
        const cutefish::display::DisplayId destination(models.at(index)->displayId);
        for (const auto &physical : displayManager.applied()->physicalDisplays) {
            if (physical.sessionId == destination && physical.currentMode) {
                model->pixelSize = physical.currentMode->pixelSize;
                model->refreshMilliHz = physical.currentMode->refreshMilliHz;
                model->preferred = physical.currentMode->preferred;
            }
        }
        const cutefish::display::LogicalDisplay *logical = nullptr;
        for (const auto &candidate : displayManager.applied()->logicalDisplays) {
            if (candidate.hasDestination(destination)) {
                logical = &candidate;
                break;
            }
        }
        const bool published = logical && logical->destinations.front() == destination;
        auto *output = backend && index < int(backend->allOutputs().size())
                ? backend->allOutputs()[index] : nullptr;
        if (!published && !baseline && index < int(outputGlobals.size()) && outputGlobals[index]) {
            if (outputGlobal == outputGlobals[index])
                outputGlobal = nullptr;
            cutefish::wayland::removeOutputGlobal(outputGlobals[index]);
            outputGlobals[index] = nullptr;
        }
        if (!logical) {
            if (output)
                output->setDirectScanoutEnabled(false);
            continue;
        }
        model->logicalExtent = logical->bounds.size();
        model->position = logical->bounds.topLeft();
        model->scale = logical->scale;
        model->transform = static_cast<cutefish::compositor::Output::Transform>(logical->rotation);
        const auto mapping = displayManager.mappingFor(destination);
        assert(mapping);
        model->renderScale = mapping->renderScale;
        model->nativeContentRect = mapping->nativeContent;
        if (output)
            output->setDirectScanoutEnabled(published
                    && displayManager.allowsDirectScanout(destination, output->size()));
        const base::Rect bounds = logical->bounds;
        if (published && output && output->permitsFifoRoute())
            fifoRoutes.emplace(output, FifoPacingBridge::Route {
                    destination.value(), bounds, model->pixelSize, model->nativeContentRect,
                    model->renderScale, static_cast<uint32_t>(model->transform)});
        if (logicalViews.insert(logical->id.value()).second) {
            views.push_back({logical->id.value(), logical->bounds, logical->scale, model->name});
            topology.push_back(bounds);
        }
        desktop = desktop.united(bounds);
        if (screenTransition && screenTransition->hasFrameFor(model->name))
            rotating = rotating.united(bounds);
        if (startupCover && startupCover->hasFrameFor(model->name))
            carried = carried.united(bounds);
        if (published && index < int(outputGlobals.size()) && !outputGlobals[index])
            outputGlobals[index] = cutefish::wayland::createOutputGlobal(waylandDisplay, model);
        if (published && index < int(outputGlobals.size()))
            cutefish::wayland::updateOutputGlobal(outputGlobals[index], model);
    }
    for (auto *global : outputGlobals) {
        if (global) {
            outputGlobal = global;
            break;
        }
    }
    compositor.setOutputViews(std::move(views));
    if (backend)
        for (auto *output : backend->allOutputs())
            output->revalidateVrrRoute();
    base::Rect primary;
    for (const auto &logical : displayManager.applied()->logicalDisplays) {
        if (logical.primary)
            primary = logical.bounds;
    }
    inputManager.setTopology(topology, primary);
    windowManager.setOutputBounds(desktop);
    scene.setSize(desktop.size());
    if (screenTransition)
        screenTransition->setGeometry(rotating.isEmpty() ? desktop : rotating);
    if (startupCover)
        startupCover->setGeometry(carried.isEmpty() ? desktop : carried);
    if (cursorRouter && backend) {
        std::vector<cutefish::cursor::OutputCursorRouter::Target> targets;
        for (int index = 0; index < models.size() && index < int(backend->allOutputs().size());
             ++index) {
            const cutefish::display::DisplayId destination(models.at(index)->displayId);
            const cutefish::display::LogicalDisplay *logical = nullptr;
            for (const auto &candidate : displayManager.applied()->logicalDisplays) {
                if (candidate.hasDestination(destination)) {
                    logical = &candidate;
                    break;
                }
            }
            if (!logical)
                continue;
            targets.push_back({logical->bounds, backend->allOutputs()[index],
                               displayManager.mappingFor(destination)->transform()});
        }
        const bool privateOwner = hasPrivateOwner(backend->allOutputs())
                || hasPrivateOwner(backend->allOutputs(true));
        // Switching a router's targets may immediately upload its cached
        // image. Drop the router as cursor sink first for a private owner;
        // accepted software-peer detach is already part of the native batch.
        if (privateOwner) {
            selectCursorSink();
            cursorRouter->setTargetsWhileDetached(std::move(targets));
        } else {
            cursorRouter->setTargets(std::move(targets));
            selectCursorSink();
        }
        const auto *primary = displayManager.primaryDisplay();
        if (primary)
            cursor.setScale(primary->scale.value());
    }
    updatingOutput = false;
    for (auto *global : outputGlobals)
        cutefish::wayland::updateOutputMembership(global);
    reevaluateVrrLocalResumes();
    // Publish pacing only after the actual native mapping and placements are
    // installed. A changed leader, viewport, transform or native target
    // discards old tickets, even if the connector name is unchanged.
    return fifoRoutes;
}
} // namespace cutefish::display
