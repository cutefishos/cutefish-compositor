// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>
#include <vector>
#include <wayland-server-core.h>

#include "base/geometry.h"
#include "base/timer.h"
#include "surface_association.h"

namespace cutefish::base {
class EventLoop;
}

namespace cutefish::wayland {
class PrivilegedClients;
}

namespace cutefish::wm {
class WindowManager;
}

namespace cutefish::xwayland {

class XwaylandKeyboardGrab;
class XwaylandShell;
class Xwm;

class XwaylandServer
{
public:
    struct Options {
        std::string executable = "/usr/bin/Xwayland";
        std::string readinessFile;
        bool software = false;
        int timeoutMs = 10000;
        // Restarts after a crash allowed within one minute; beyond that
        // Xwayland is given up for the session.
        int restartLimit = 3;
        // How long an X11 client has to answer _NET_WM_PING; xdg_wm_base's
        // timeout by default.
        int pingTimeoutMs = 5000;
        // Top-level X11 windows tracked at once; the client holding the most
        // is disconnected beyond that.
        size_t windowLimit = SurfaceAssociation::limit;
        // Publish the display at once, but start Xwayland only when the first
        // X11 client connects to it.
        bool lazy = false;
        // A lazy server stops once no X11 client but background ones has been
        // connected for about this long, and starts again for the next. Zero
        // keeps it running.
        int idleExitMs = 0;
    };

    XwaylandServer(wl_display*, wayland::PrivilegedClients*, wm::WindowManager*);
    XwaylandServer(const XwaylandServer&) = delete;
    XwaylandServer& operator=(const XwaylandServer&) = delete;
    ~XwaylandServer();
    bool start(const Options& options);
    void stop();

    // X11 clients get device-resolution coordinates and Xft.dpi, so they draw sharp.
    void setScale(double scale);
    // X11 has no negative coordinates: Xwayland lays its outputs out from the desktop's top-left.
    void setOutputOrigin(const base::Point& origin);

    void setCursorTheme(const std::string& theme, int size);

    // A lazy server has published its display before this.
    bool isReady() const { return m_ready; }

    std::string display() const { return m_displayName; }

    std::string authority() const { return m_authority; }

    std::string error() const { return m_error; }

    // Zero while Xwayland is not running.
    pid_t processId() const { return m_pid > 0 ? m_pid : 0; }

    // The display is published to the session. For a lazy server that is
    // before Xwayland runs; started follows once it does.
    std::function<void()> ready;
    std::function<void()> started;
    std::function<void(const std::string&)> failure;
    // An idle lazy server is about to stop; started follows when it runs again.
    std::function<void()> stopping;
    // Whether an X11 client of this process leaves a lazy server idle.
    std::function<bool(pid_t)> backgroundClient;

private:
    bool launch();
    bool openSockets();
    void closeSockets();
    void arm();
    bool writeReadiness();
    void readDisplay();
    void fail(const std::string& error);
    // Once the current callback is done, as one crash reports itself through
    // several channels: the first report of an epoch counts.
    void deferFailure(const std::string& error);
    bool spawn(const std::vector<std::string>& arguments, const std::vector<int>& inherited,
               int waylandSocket);
    void reap();
    void stopProcess();
    void closeListenWatches();
    void publish();
    // Ends the running server. `keepSession` keeps what the session was given
    // - display, Xauthority and readiness file - for a restart to reuse.
    void teardown(bool keepSession);
    bool mayRestart();
    void checkIdle();
    void stopIdle();
    void applyScale();
    // X11 cursor images come at the theme size Xcursor.size names, which
    // shows at the compositor's own cursor size only at this scale.
    void applyCursorScale();
    wl_display* m_display;
    wayland::PrivilegedClients* m_privileged;
    wm::WindowManager* m_manager;
    wl_client* m_client = nullptr;

    struct Listener {
        wl_listener listener {};
        XwaylandServer* owner;
    } m_destroy;

    base::EventLoop& m_loop;
    pid_t m_pid = -1;
    int m_pidfd = -1;
    int m_pidWatch = 0;
    base::Timer m_timeout;
    base::Timer m_deferredFailure;
    base::Timer m_idleCheck;
    base::Timer m_idleStop;
    int m_idleReplies = 0;
    std::string m_deferredError;
    Options m_options;
    std::deque<int64_t> m_restarts;
    std::vector<int> m_listenFds;
    std::vector<int> m_listenWatches;
    std::string m_lockFile, m_socketFile;
    double m_scale = 1;
    std::string m_cursorTheme = "default";
    int m_cursorSize = 24;
    // The private runtime directory, removed with what is in it.
    std::string m_runtime;
    std::unique_ptr<SurfaceAssociation> m_association;
    std::unique_ptr<XwaylandShell> m_shell;
    std::unique_ptr<XwaylandKeyboardGrab> m_keyboardGrab;
    std::unique_ptr<Xwm> m_xwm;
    int m_readWatch = 0;
    int m_readFd = -1;
    std::string m_readiness;
    std::string m_displayName, m_authority, m_error, m_readinessFile;
    bool m_ready = false, m_stopping = false, m_xwmReady = false, m_published = false;
};

} // namespace cutefish::xwayland
