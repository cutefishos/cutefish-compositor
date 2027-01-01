// Copyright 2027 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_WM_DISPLACED_WINDOWS_H_
#define CUTEFISH_WM_DISPLACED_WINDOWS_H_

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/geometry.h"
#include "display/display_types.h"

namespace cutefish::wm {

class Window;

// Where windows were on a display that shrank or went away, for when it is back as it was.
class DisplacedWindows
{
public:
    // Keeps what is already known: only the first of several changes saw the window in place.
    void remember(const Window *window, const base::Rect &bounds,
                  const display::LogicalDisplay &display);
    // The bounds to go back to, once one of `displays` is the one the window was on.
    std::optional<base::Rect> take(const Window *window,
                                   const std::vector<display::LogicalDisplay> &displays);
    void forget(const Window *window) { m_places.erase(window); }

private:
    struct Place {
        // By connector: a waking monitor may come up before it can be identified.
        std::string output;
        base::Size outputSize;
        base::Point offset;
        base::Size size;
    };

    std::map<const Window *, Place> m_places;
};

} // namespace cutefish::wm

#endif // CUTEFISH_WM_DISPLACED_WINDOWS_H_
