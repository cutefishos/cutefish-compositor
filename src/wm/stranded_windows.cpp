// Copyright 2026 Sayef Ahmed
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/stranded_windows.h"

#include <utility>

#include "wm/window.h"

namespace cutefish::wm {

StrandedWindows::Relayout::Relayout(StrandedWindows &windows)
    : m_windows(windows)
{
    if (m_windows.m_relayouts++ == 0)
        m_windows.dropMoved();
}

StrandedWindows::Relayout::~Relayout()
{
    if (--m_windows.m_relayouts == 0)
        m_windows.settle();
}

void StrandedWindows::add(Window *window, Place place)
{
    m_entries.try_emplace(window, Entry {std::move(place), window->stateType(), window->bounds().topLeft()});
}

void StrandedWindows::remove(const Window *window)
{
    m_entries.erase(const_cast<Window *>(window));
}

void StrandedWindows::takeReturning(const std::function<bool(Window *window, const Place &place)> &back)
{
    std::erase_if(m_entries, [&back](const auto &entry) { return back(entry.first, entry.second.place); });
}

void StrandedWindows::dropMoved()
{
    std::erase_if(m_entries, [](const auto &item) {
        const auto &[window, entry] = item;
        const WindowStateType state = window->stateType();
        // Minimizing a window does not choose a display for it.
        const bool sameState = state == entry.state || state == WindowStateType::Minimized
                || entry.state == WindowStateType::Minimized;
        // Not the size: a client may settle on a smaller one by itself.
        return !sameState || window->isDragged() || window->bounds().topLeft() != entry.settled;
    });
}

void StrandedWindows::settle()
{
    for (auto &[window, entry] : m_entries)
        entry.settled = window->bounds().topLeft();
}

} // namespace cutefish::wm
