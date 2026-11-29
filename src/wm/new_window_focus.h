// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <chrono>
#include <cstdlib>

namespace cutefish::wm {

// Whether a window that maps is given the focus. The session's rule, as on
// macOS: an application the user launched, or one that already has the focus,
// takes it; one that opens a window by itself in the background does not, and
// its dock icon hops instead. "Force Focus New Window" (Settings, or
// CUTEFISH_FORCE_FOCUS=1) gives every new window the focus as before.
class NewWindowFocus
{
public:
    static bool forced()
    {
        const char *env = std::getenv("CUTEFISH_FORCE_FOCUS");
        return s_forced || (env && *env && *env != '0');
    }
    static void setForced(bool forced) { s_forced = forced; }

    // The user pressed in the shell (dock, launchpad, menubar) or anywhere.
    static void noteShellPress() { s_shellPress = std::chrono::steady_clock::now(); }
    static void notePress() { s_press = std::chrono::steady_clock::now(); }
    // A launch was asked for with a token backed by a user action.
    static void noteLaunch() { s_shellPress = std::chrono::steady_clock::now(); }

    static bool recentShellAction()
    {
        return std::chrono::steady_clock::now() - s_shellPress < std::chrono::seconds(20);
    }
    static bool recentPress()
    {
        return std::chrono::steady_clock::now() - s_press < std::chrono::milliseconds(2000);
    }

private:
    inline static bool s_forced = false;
    inline static std::chrono::steady_clock::time_point s_shellPress{};
    inline static std::chrono::steady_clock::time_point s_press{};
};

} // namespace cutefish::wm
