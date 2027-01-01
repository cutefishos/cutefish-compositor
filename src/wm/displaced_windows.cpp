// Copyright 2027 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/displaced_windows.h"

namespace cutefish::wm {

void DisplacedWindows::remember(const Window *window, const base::Rect &bounds,
                                const display::LogicalDisplay &display)
{
    m_places.try_emplace(window,
                         Place {display.waylandName, display.bounds.size(),
                                bounds.topLeft() - display.bounds.topLeft(), bounds.size()});
}

std::optional<base::Rect>
DisplacedWindows::take(const Window *window, const std::vector<display::LogicalDisplay> &displays)
{
    const auto known = m_places.find(window);
    if (known == m_places.end())
        return std::nullopt;
    const Place place = known->second;
    for (const auto &display : displays) {
        if (display.waylandName == place.output && display.bounds.size() == place.outputSize) {
            m_places.erase(known);
            return base::Rect(display.bounds.topLeft() + place.offset, place.size);
        }
    }
    return std::nullopt;
}

} // namespace cutefish::wm
