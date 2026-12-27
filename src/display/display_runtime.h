// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "base/signal.h"
#include "display/display_identity.h"
#include "display/fifo_pacing_bridge.h"
#include "base/timer.h"
#include "core/main_loop.h"
#include "display/native_display_delegate.h"
#include "render/color_transform.h"
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct wl_display;
struct wl_global;

namespace cutefish {
namespace backend {
class DrmBackend;
class DrmOutput;
} // namespace backend

namespace compositor {
class Compositor;
struct Output;
} // namespace compositor

namespace input {
class InputManager;
}
namespace render {
class Renderer;
class Texture;
} // namespace render

namespace wm {
class WindowManager;
}

namespace scene {
class Node;
class Scene;
class ScreenTransitionNode;
struct WakeHint;
} // namespace scene

namespace cursor {
class Cursor;
class OutputCursorRouter;
} // namespace cursor

namespace display {
class DisplayManager;
class DisplayPreferences;
class StartupRefreshTrial;

class DisplayRuntime
{
public:
    DisplayRuntime(DisplayManager &manager, backend::DrmBackend *backend,
                   std::vector<compositor::Output *> models, std::vector<wl_global *> &globals,
                   wl_global *&primaryGlobal, wl_display *display,
                   compositor::Compositor &compositor, input::InputManager &input,
                   wm::WindowManager &wm, scene::Scene &scene, cursor::Cursor &cursor,
                   cursor::OutputCursorRouter *router, bool &updating);
    ~DisplayRuntime();
    DisplayRuntime(const DisplayRuntime &) = delete;
    DisplayRuntime &operator=(const DisplayRuntime &) = delete;
    static void initialize(DisplayManager &displayManager, backend::DrmBackend *backend,
                           const std::vector<compositor::Output *> &outputModels,
                           const std::string &compositorInstanceId,
                           compositor::Compositor &compositor,
                           input::InputManager &inputManager);
    std::optional<HardwareSnapshot> reprobe();
    bool secureScanout = false;
    void replaceOutputs(std::vector<compositor::Output *> models);
    // Called for scene-root notifications, with independent client/capture
    // repaint requests still using their existing unscoped route.
    void scheduleSceneChange(const scene::WakeHint &hint, bool critical, bool compositorChange);

    ConfigurationResult configure(const DisplayConfiguration &configuration,
                                  NativeDisplayDelegate::ConfigureMode mode);
    // Called exactly once by the opt-in startup coordinator, not by IPC.
    void prepareStartupLowRefresh(const HardwareSnapshot &, const DisplayConfiguration &,
                                  const DisplayPreferences &, const std::string &proof,
                                  std::function<bool()> saver);
    void cancelStartupLowRefresh();
    enum class PowerOrigin { Explicit, Idle };
    ConfigurationResult setPower(const std::vector<DisplayId> &displays,
                                 NativeDisplayDelegate::PowerState state,
                                 PowerOrigin origin = PowerOrigin::Explicit);

    // Active destinations only, with never-empty requests made by the idle
    // adapter. Empty setPower targets mean all displays to external clients.
    // Topology recovery publishes an absent state, then an empty placeholder
    // before its real logical layout. Neither proves a destination disabled.
    bool hasAuthoritativePowerLayout() const;
    void setPowerLayoutStable(bool stable);
    std::vector<DisplayId> poweredOnDestinations() const;
    std::vector<DisplayId> autoWakeDestinations() const;
    bool hasAutoWakeDestinations() const { return !wakeOnInput.empty(); }
    void setIdleActivityHandler(std::function<void()> handler)
    {
        idleActivityHandler = std::move(handler);
    }
    base::Signal<> powerChanged;

    bool isPoweredOff(const DisplayId &id) const
    {
        const auto state = powerStates.find(id);
        return state != powerStates.end() && state->second != NativeDisplayDelegate::PowerState::On;
    }

    std::function<void()> lockRequested;
    // Retry a startup hold when a real private mode proves cursor detachment.
    std::function<void()> privateCursorReady;
    // A rotation's transition waits for it as for the desktop window.
    std::function<bool()> backgroundReady;
    std::function<bool(const std::string &)> capturePending;
    // Reported before the outputs are re-sent; Xwayland renders at it.
    std::function<void(double)> maximumScaleChanged;
    // A lock is not complete until every output has shown the shield with no
    // application plane beside it.
    std::function<void(const std::string &)> securelyPresented;
    std::function<bool(double)> secureContentSettled;

    // Applies to outputs that appear later too, so a hotplug or DPMS wake
    // mid-lock comes up secure.
    void setSecureScanout(bool secure);
    void withdrawSecurePresentation();

    // For every output and the ones that appear later.
    void setColorTransform(const render::ColorTransform &transform);

    bool isSecureScanout() const { return secureScanout; }

    // `layers` are what `transition` covers, painted in order.
    void setScreenTransition(scene::ScreenTransitionNode *transition,
                             std::vector<scene::Node *> layers);
    // Keyed by output name.
    std::map<std::string, std::unique_ptr<render::Texture>>
    captureOutputs(const std::function<void(render::Renderer &)> &paint);

    // Called before the first layout is published: each output's starting frame
    // stays in `cover` until `ready` holds, then fades out.
    void setStartupCover(scene::ScreenTransitionNode *cover, std::vector<scene::Node *> layers,
                         std::function<bool()> ready = {});

    // It fades out a still copy, so nothing should move under it meanwhile.
    bool isStartupCoverShowing() const;

    // For the login screen, which has no session of its own on screen.
    bool carryOverWhileSecure = false;

    using NativeConfigure = std::function<ConfigurationResult(
            const DisplayConfiguration &, NativeDisplayDelegate::ConfigureMode)>;

    void setNativeConfigureForTesting(NativeConfigure configure)
    {
        nativeConfigure = std::move(configure);
    }

private:
    ConfigurationResult configureExact(const DisplayConfiguration &configuration,
                                       NativeDisplayDelegate::ConfigureMode mode,
                                       bool *definitiveTestRejection = nullptr,
                                       const std::function<bool()> &authority = {});
    NativeConfigure nativeConfigure;
    std::unique_ptr<StartupRefreshTrial> startupRefresh;
    std::shared_ptr<bool> startupRefreshAuthority;
    bool startupRefreshConsidered = false;
    void requireNativeRecovery();
    void publish();
    FifoPacingBridge::Routes publishLayout();
    void selectCursorSink();
    void captureOutgoingFrames();
    void startStartupCover();
    void bindFrames();
    void invalidateVrrResumeAuthorities();
    struct DesiredVrrDestination {
        DisplayId destination;
        std::string compositorInstanceId;
        uint64_t topologyGeneration;
        uint64_t topologyEpoch;
        DisplayMode mode;
        base::Rect logicalBounds;
        base::Rect nativeContent;
        double renderScale;
        DisplayRotation rotation;
        friend bool operator==(const DesiredVrrDestination &, const DesiredVrrDestination &) = default;
    };
    struct VrrRouteAuthority {
        DesiredVrrDestination destination;
        uint64_t nativeEpoch;
        friend bool operator==(const VrrRouteAuthority &, const VrrRouteAuthority &) = default;
    };
    std::optional<DesiredVrrDestination> desiredVrrDestination(const backend::DrmOutput &output,
                                                              const compositor::Output &model) const;
    std::optional<VrrRouteAuthority> vrrRouteAuthority(const backend::DrmOutput &output,
                                                       const compositor::Output &model) const;
    void refreshVrrRouteAuthorities();
    void reevaluateVrrLocalResumes();
    static HardwareSnapshot discover(backend::DrmBackend *backend,
                                     const std::vector<compositor::Output *> &models,
                                     const std::string &instance, uint64_t generation,
                                     DisplayIdentity &identity);
    void pruneAutoWakeDestinations();
    base::Subscription activityConnection;
    std::function<void()> idleActivityHandler;
    bool powerLayoutStable = true;
    std::set<DisplayId> wakeOnInput;
    DisplayIdentity identity;
    std::vector<std::unique_ptr<compositor::Output>> ownedModels;
    uint64_t nextFrameToken = 0;
    uint64_t nextCaptureAttempt = 0;
    uint64_t nextResumeGeneration = 0;
    unsigned nativeTransactionDepth = 0;
    struct OutputBinding {
        std::string scanoutOutputId;
        // Queued native images can outlive the binding or the runtime. Old
        // acceptance hooks must not publish into a replacement destination.
        std::shared_ptr<bool> sceneAcceptance;
        uint64_t resumeGeneration = 0;
        std::optional<VrrRouteAuthority> trustedVrrRoute;
        std::optional<DesiredVrrDestination> confirmedVrrDestination;
        std::vector<base::Subscription> subscriptions;
        base::Subscription repaint;
    };
    std::map<backend::DrmOutput *, OutputBinding> boundOutputs;
    render::ColorTransform colorTransform;

    DisplayManager &displayManager;
    backend::DrmBackend *backend;
    std::vector<compositor::Output *> outputModels;
    std::vector<wl_global *> &outputGlobals;
    wl_global *&outputGlobal;
    wl_display *waylandDisplay;
    compositor::Compositor &compositor;
    FifoPacingBridge fifoPacing;
    input::InputManager &inputManager;
    wm::WindowManager &windowManager;
    scene::Scene &scene;
    cursor::Cursor &cursor;
    cursor::OutputCursorRouter *cursorRouter;
    bool &updatingOutput;
    std::unordered_map<DisplayId, NativeDisplayDelegate::PowerState> powerStates;
    scene::ScreenTransitionNode *screenTransition = nullptr;
    std::vector<scene::Node *> transitionLayers;
    base::Timer transitionDeadline {core::mainLoop()};
    scene::ScreenTransitionNode *startupCover = nullptr;
    std::vector<scene::Node *> startupCoverLayers;
    std::function<bool()> startupCoverReady;
    bool startupCoverPending = false;
    base::Timer startupCoverDeadline {core::mainLoop()};
};
} // namespace display
} // namespace cutefish
