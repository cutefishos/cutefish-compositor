// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_MINIMIZED_WINDOWS_H_
#define CUTEFISH_SHELL_DOCK_MINIMIZED_WINDOWS_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/timer.h"
#include "shell/common/list_model.h"

namespace cutefish::ui {
class Bitmap;
} // namespace cutefish::ui

namespace cutefish::shell {

class DockModel;
class DockSettings;
class TaskWindows;

// Empty while the minimized area is off.
class MinimizedWindows : public ListModelSignals
{
public:
    static constexpr std::chrono::milliseconds kLandingFallback{600};

    struct Entry {
        uint64_t id = 0;
        bool landed = false;
        bool flownIn = false;
    };

    MinimizedWindows(TaskWindows &windows, DockModel &dock, DockSettings &settings);
    ~MinimizedWindows();

    MinimizedWindows(const MinimizedWindows &) = delete;
    MinimizedWindows &operator=(const MinimizedWindows &) = delete;

    const std::vector<Entry> &entries() const { return m_entries; }
    int count() const { return int(m_entries.size()); }
    bool contains(uint64_t id) const { return indexOf(id) >= 0; }

    std::string title(int row) const;
    std::string iconName(int row) const;
    // Null until the window manager's image arrives.
    const ui::Bitmap *thumbnail(int row) const;
    double aspect(int row) const;

    void restore(uint64_t id);
    void close(uint64_t id);
    void move(int from, int to);

    std::function<void()> hideLaunchpad;
    // Called just before a restored window's entry goes.
    std::function<void(uint64_t)> onRestore;

private:
    int indexOf(uint64_t id) const;
    void update(uint64_t id);
    void append(uint64_t id, bool landed);
    void remove(uint64_t id, bool closed);
    void setLanded(uint64_t id);
    void onMinimizedAreaChanged();

    TaskWindows &m_windows;
    DockModel &m_dock;
    DockSettings &m_settings;
    std::vector<Entry> m_entries;
    std::set<uint64_t> m_hiddenMinimized;
    std::map<uint64_t, std::unique_ptr<base::Timer>> m_landingTimers;
    std::vector<base::Subscription> m_subscriptions;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_MINIMIZED_WINDOWS_H_
