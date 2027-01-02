// Copyright 2026 Sayef Ahmed
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_WM_STRANDED_WINDOWS_H_
#define CUTEFISH_WM_STRANDED_WINDOWS_H_

#include <functional>
#include <map>
#include <optional>

#include "base/geometry.h"
#include "display/display_types.h"
#include "wm/types.h"

namespace cutefish::wm {

class Window;

// Windows moved off a display that went away, so they can return to it when it
// comes back. One the user moves or gives another state meanwhile is dropped.
class StrandedWindows
{
public:
    struct Place {
        display::LogicalDisplay display;
        base::Rect bounds;
        std::optional<base::Rect> restoreBounds;
    };

    // Held while the window manager lays windows out for new displays or work
    // areas, so those moves are not taken for the user's.
    class Relayout
    {
    public:
        explicit Relayout(StrandedWindows &windows);
        ~Relayout();

        Relayout(const Relayout &) = delete;
        Relayout &operator=(const Relayout &) = delete;

    private:
        StrandedWindows &m_windows;
    };

    // Within a Relayout. The first display a window was stranded from stands.
    void add(Window *window, Place place);
    void remove(const Window *window);
    // Removes each window `back` accepts.
    void takeReturning(const std::function<bool(Window *window, const Place &place)> &back);

private:
    struct Entry {
        Place place;
        WindowStateType state;
        base::Point settled;
    };

    void dropMoved();
    void settle();

    std::map<Window *, Entry> m_entries;
    int m_relayouts = 0;
};

} // namespace cutefish::wm

#endif // CUTEFISH_WM_STRANDED_WINDOWS_H_
