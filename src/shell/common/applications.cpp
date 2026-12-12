// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/common/applications.h"

#include <algorithm>
#include <chrono>
#include <filesystem>

#include "base/application_registry.h"
#include "base/event_loop.h"
#include "base/locale.h"
#include "base/paths.h"
#include "base/timer.h"
#include "shell/common/file_theme_icon.h"

namespace cutefish::shell {

RegistryApplications::RegistryApplications()
    : m_registry(base::ApplicationRegistry::instance())
{
    update();
    if (base::EventLoop *loop = base::EventLoop::current()) {
        m_iconReloadTimer = std::make_unique<base::Timer>(loop);
        m_iconReloadTimer->setSingleShot(true);
        m_iconReloadTimer->onTimeout = [this] {
            watchIconDirectories();
            FileThemeIcon::reloadThemeIcons();
            changed();
        };
        watchIconDirectories();
    }
    m_changed = m_registry.changed.connect([this] {
        // A new application's icons arrive with its desktop entry.
        FileThemeIcon::reloadThemeIcons();
        update();
        changed();
    });
}

RegistryApplications::~RegistryApplications() = default;

void RegistryApplications::watchIconDirectories()
{
    m_iconWatches.clear();
    base::EventLoop *loop = base::EventLoop::current();
    if (!loop)
        return;

    const auto addWatch = [this, loop](const std::string &path) {
        base::FileWatch watch = base::FileWatch::directory(
                path, [this](const std::string &) { scheduleIconReload(); }, loop);
        if (watch.isActive())
            m_iconWatches.push_back(std::move(watch));
    };

    namespace fs = std::filesystem;
    const auto watchTree = [&](const fs::path &root, int maxDepth) {
        std::error_code error;
        if (!fs::is_directory(root, error)) {
            const fs::path parent = root.parent_path();
            if (!parent.empty() && fs::is_directory(parent, error))
                addWatch(parent.string());
            return;
        }
        addWatch(root.string());
        std::vector<std::pair<fs::path, int>> stack {{root, 0}};
        while (!stack.empty()) {
            const auto [dir, depth] = stack.back();
            stack.pop_back();
            if (depth >= maxDepth)
                continue;
            fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, error);
            if (error)
                continue;
            for (const fs::directory_entry &entry : it) {
                if (!entry.is_directory(error) || error)
                    continue;
                addWatch(entry.path().string());
                stack.emplace_back(entry.path(), depth + 1);
            }
        }
    };

    watchTree(base::paths::dataHome() + "/icons", 3);
    watchTree(base::paths::home() + "/.icons", 3);
}

void RegistryApplications::scheduleIconReload()
{
    if (m_iconReloadTimer)
        m_iconReloadTimer->start(std::chrono::milliseconds(200));
}

void RegistryApplications::update()
{
    m_applications = m_registry.applications();

    // An installed bundle has no command while nothing runs bundles, yet it
    // stays listed: opening it offers to install what runs it.
    const base::Locale &locale = base::Locale::system();
    for (const DesktopEntryPtr &entry : m_registry.entries()) {
        if (!entry->bundle || !entry->exec.empty() || entry->hidden || entry->noDisplay)
            continue;
        const auto position = std::upper_bound(m_applications.begin(), m_applications.end(), entry,
                                               [&locale](const DesktopEntryPtr &a, const DesktopEntryPtr &b) {
                                                   return locale.compare(a->name, b->name) < 0;
                                               });
        m_applications.insert(position, entry);
    }
}

bool RegistryApplications::isLoading() const
{
    return m_registry.isLoading();
}

DesktopEntryPtr RegistryApplications::byId(const std::string &id) const
{
    return id.empty() ? nullptr : m_registry.byId(id);
}

DesktopEntryPtr RegistryApplications::byPath(const std::string &path) const
{
    return path.empty() ? nullptr : m_registry.byPath(path);
}

DesktopEntryPtr RegistryApplications::resolveWindow(const std::string &appId, const std::string &windowClass,
                                                    const std::string &executablePath,
                                                    const std::string &executableName) const
{
    return m_registry.resolveWindow(appId, windowClass, executablePath, executableName);
}

const std::vector<DesktopEntryPtr> &RegistryApplications::applications() const
{
    return m_applications;
}

} // namespace cutefish::shell
