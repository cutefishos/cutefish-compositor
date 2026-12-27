// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/compositor_options.h"

#include <charconv>
#include <fcntl.h>

#include "base/command_line.h"
#include "base/strings.h"
#include "core/logging.h"
#include "render/frame_rate_cap.h"

namespace cutefish::core {

std::optional<CompositorOptions> CompositorOptions::parse(int argc, char **argv)
{
    base::CommandLineParser parser;
    parser.setApplicationDescription("Cutefish Wayland compositor");
    parser.setApplicationVersion("1.0");
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({"socket", "Wayland socket name to listen on.", "name"});
    parser.addOption({"drm-device", "DRM device to drive, e.g. /dev/dri/card0.", "path"});
    parser.addOption({"no-drm", "Run the Wayland server only, without acquiring a display."});
    parser.addOption({"prefer-low-refresh-on-startup",
                      "Experimental: prefer a lower native refresh for a pristine, single-panel "
                      "Saver startup; no live modesetting."});
    parser.addOption({"headless-outputs", "Number of deterministic virtual outputs in --no-drm mode.",
                      "count", "1"});
    parser.addOption({"wm-demo", "Enable development-only F1–F9 WM shortcuts."});
    parser.addOption({"wm-demo-script",
                      "Development only: drive the window manager through a timed sequence "
                      "instead of waiting for the demo keys."});
    parser.addOption({"shell-control-socket",
                      "Path of the control socket the session passes trusted shell connections "
                      "over.",
                      "path"});
    parser.addOption({"login", "Start the internal login screen for greetd session handoff."});
    parser.addOption({"ready-fd", "Session startup notification file descriptor.", "fd"});
    parser.addOption({"clipboard-client",
                      "Executable permitted to manage clipboard contents; may be repeated.", "path"});
    parser.addOption({"capture-client", "Allow this executable to capture outputs (repeatable).",
                      "path"});
    parser.addOption({"computer-control-client",
                      "Allow this executable to ask for control of the computer (repeatable).",
                      "path"});
    parser.addOption({"window-placement-client",
                      "Allow this executable to place its own windows (repeatable).", "path"});
    parser.addOption({"input-method",
                      "Development only: run this input-method desktop file id instead of the "
                      "saved selection, also without a display.",
                      "id"});
    parser.addOption({"scale", "Output scale, a decimal from 1.0 through 4.0.", "factor", "1.0"});
    parser.addOption({"display-config-service",
                      "Session D-Bus name for native display configuration.", "name",
                      "org.cutefish.DisplayConfig"});
#ifdef CUTEFISH_ENABLE_XWAYLAND
    parser.addOption({"xwayland", "Enable the X11 frontend (enabled by default)."});
    parser.addOption({"no-xwayland", "Disable the X11 frontend; overrides --xwayland."});
    parser.addOption({"xwayland-shm", "Use Xwayland software buffers for diagnostics."});
#endif
    parser.addOption({"xwayland-ready-file", "Publish DISPLAY/XAUTHORITY as JSON when available.",
                      "path"});
    parser.addOption({"animation-duration-scale",
                      "Stretch every animation by this factor, to judge motion slowly.", "factor",
                      "1"});
    parser.addOption({"adaptive-glass-quality",
                      "Experimental: halve full-density captures of tracked glass lenses over a million device pixels."});
    parser.addOption({"backdrop-scratch-cache-mib",
                      "Soft limit on retained backdrop scratch texture estimates, 0 through 4096; "
                      "0 disables cap expiry.", "MiB", "0"});
    parser.addOption({"log-rules",
                      "Logging rules, e.g. \"cutefish.compositor.debug=true;cutefish.drm=true\".",
                      "rules"});
    parser.addOption({"stats-interval-ms",
                      "Log DRM output scheduling stats every 1000–60000 milliseconds; 0 is off.",
                      "ms", "0"});
    parser.addOption({"frame-rate-cap-hz",
                      "Target decorative frame rate (1–1000 Hz); 0 follows the display, "
                      "omitting the option follows automatic policy.", "hz"});
    parser.addOption({"experimental-vrr",
                      "Experimental adaptive pacing for an eligible fullscreen composition on "
                      "one native display. Direct scanout is not used on that path."});
    parser.process(argc, argv);

    CompositorOptions options;

    const auto scale = compositor::OutputScale::parse(parser.value("scale"));
    if (!scale) {
        CF_CRITICAL(base::LogCategory::defaultCategory())
                << "Invalid output scale; expected a decimal from 1.0 through 4.0";
        return std::nullopt;
    }
    options.scale = *scale;

    const auto durationScale =
            base::strings::toDouble(parser.value("animation-duration-scale"));
    if (!durationScale || !(*durationScale > 0)) {
        CF_CRITICAL(base::LogCategory::defaultCategory())
                << "Invalid --animation-duration-scale; expected a positive number";
        return std::nullopt;
    }
    options.animationDurationScale = *durationScale;
    options.experimentalVrr = parser.isSet("experimental-vrr");

    if (parser.isSet("frame-rate-cap-hz")) {
        const auto hz = base::strings::toDouble(parser.value("frame-rate-cap-hz"));
        if (!hz || !render::validFrameRateCap(*hz)) {
            CF_CRITICAL(base::LogCategory::defaultCategory())
                    << "Invalid --frame-rate-cap-hz; expected 0 or 1 through 1000 Hz";
            return std::nullopt;
        }
        options.frameRateCapHz = *hz;
    }

    if (parser.isSet("ready-fd")) {
        const auto fd = base::strings::toNumber<int>(parser.value("ready-fd"));
        if (!fd || *fd < 3 || fcntl(*fd, F_SETFD, FD_CLOEXEC) < 0) {
            CF_CRITICAL(base::LogCategory::defaultCategory())
                    << "Invalid session startup file descriptor";
            return std::nullopt;
        }
        options.readyFd = *fd;
    }

    options.noDrm = parser.isSet("no-drm");
    const std::string statsInterval = parser.value("stats-interval-ms");
    unsigned interval = 0;
    const auto [statsEnd, statsError] = std::from_chars(statsInterval.data(),
                                                         statsInterval.data() + statsInterval.size(),
                                                         interval);
    if (statsError != std::errc() || statsEnd != statsInterval.data() + statsInterval.size()
        || (interval != 0 && (interval < 1000 || interval > 60000))) {
        CF_CRITICAL(base::LogCategory::defaultCategory())
                << "Invalid --stats-interval-ms; expected 0 or an integer from 1000 through 60000";
        return std::nullopt;
    }
    if (options.noDrm && interval) {
        CF_CRITICAL(base::LogCategory::defaultCategory())
                << "--stats-interval-ms is only supported for DRM outputs";
        return std::nullopt;
    }
    options.statsIntervalMs = interval;
    if (options.noDrm) {
        const auto count = base::strings::toNumber<int>(parser.value("headless-outputs"));
        if (!count || *count < 1 || *count > 16) {
            CF_CRITICAL(base::LogCategory::defaultCategory())
                    << "Invalid --headless-outputs count; expected 1 through 16";
            return std::nullopt;
        }
        options.headlessOutputs = *count;
    }

    options.socketName = parser.value("socket");
    options.drmDevice = parser.value("drm-device");
    options.wmDemo = parser.isSet("wm-demo");
    options.wmDemoScript = parser.isSet("wm-demo-script");
    options.shellControlSocket = parser.value("shell-control-socket");
    options.login = parser.isSet("login");
    options.preferLowRefreshOnStartup = parser.isSet("prefer-low-refresh-on-startup");
    if (options.preferLowRefreshOnStartup && options.experimentalVrr) {
        CF_CRITICAL(base::LogCategory::defaultCategory())
                << "--prefer-low-refresh-on-startup and --experimental-vrr are mutually exclusive";
        return std::nullopt;
    }
    options.clipboardClients = parser.values("clipboard-client");
    options.captureClients = parser.values("capture-client");
    options.computerControlClients = parser.values("computer-control-client");
    options.windowPlacementClients = parser.values("window-placement-client");
    options.inputMethodId = parser.value("input-method");
    options.displayConfigService = parser.value("display-config-service");
#ifdef CUTEFISH_ENABLE_XWAYLAND
    options.xwayland = !parser.isSet("no-xwayland");
    options.xwaylandSoftware = parser.isSet("xwayland-shm");
#else
    options.xwayland = false;
#endif
    options.xwaylandReadyFile = parser.value("xwayland-ready-file");
    options.logRules = parser.value("log-rules");

    const std::string cacheMiB = parser.value("backdrop-scratch-cache-mib");
    unsigned cap = 0;
    const auto [end, error] = std::from_chars(cacheMiB.data(), cacheMiB.data() + cacheMiB.size(), cap);
    if (error != std::errc() || end != cacheMiB.data() + cacheMiB.size() || cap > 4096) {
        CF_CRITICAL(base::LogCategory::defaultCategory())
                << "Invalid --backdrop-scratch-cache-mib; expected an integer from 0 through 4096";
        return std::nullopt;
    }
    options.backdropScratchCacheCapBytes = uint64_t(cap) << 20;
    options.adaptiveGlassQuality = parser.isSet("adaptive-glass-quality");

    return options;
}

std::vector<std::string> captureExecutables(const CompositorOptions &options)
{
    std::vector<std::string> executables {CUTEFISH_PORTAL_BACKEND};
    executables.insert(executables.end(), options.captureClients.begin(), options.captureClients.end());
    return executables;
}

} // namespace cutefish::core
