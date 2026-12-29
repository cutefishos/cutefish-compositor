// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/application_menu.h"

#include <set>
#include <vector>

#include "base/i18n.h"
#include "compositor/menu_model.h"
#include "shell/common/task_manager.h"
#include "shell/common/task_windows.h"
#include "shell/menubar/app_menu_registrar.h"
#include "shell/menubar/dbus_menu.h"
#include "shell/menubar/gtk_menu.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

ApplicationMenu::ApplicationMenu(base::dbus::Connection *bus, TaskWindows &windows, TaskManager &tasks,
                                 AppMenuRegistrar *registrar)
    : m_bus(bus)
    , m_windows(windows)
    , m_tasks(tasks)
    , m_registrar(registrar)
{
    m_pendingTimer.setSingleShot(true);
    m_pendingTimer.onTimeout = [this] {
        if (!m_pendingKey.empty())
            commit(m_pendingTitle, nullptr);
    };
    m_updateTimer.setSingleShot(true);
    m_updateTimer.onTimeout = [this] {
        update();
        pruneImports();
    };

    m_subscriptions.push_back(m_windows.activeWindowChanged.connect([this](uint64_t) { scheduleUpdate(); }));
    m_subscriptions.push_back(m_windows.windowChanged.connect([this](uint64_t id, uint32_t changes) {
        constexpr uint32_t relevant =
                kTitleChange | kAppIdChange | kPidChange | kApplicationMenuChange | kSkipTaskbarChange;
        if (id == windowId() && (changes & relevant))
            scheduleUpdate();
        if (changes & (kApplicationMenuChange | kSkipTaskbarChange))
            prefetch(id);
    }));
    m_subscriptions.push_back(m_windows.windowAdded.connect([this](uint64_t id) { prefetch(id); }));
    m_subscriptions.push_back(m_windows.windowRemoved.connect([this](uint64_t) { scheduleUpdate(); }));
    m_subscriptions.push_back(m_tasks.windowEntryChanged.connect([this](uint64_t id) {
        if (id == windowId())
            scheduleUpdate();
    }));
    if (m_registrar) {
        m_subscriptions.push_back(m_registrar->windowRegistered.connect(
                [this](uint32_t, const std::string &service, const std::string &path) {
                    importFor({{}, service, path});
                    scheduleUpdate();
                }));
        m_subscriptions.push_back(m_registrar->windowUnregistered.connect([this](uint32_t) { scheduleUpdate(); }));
    }

    for (uint64_t id : m_windows.windows())
        prefetch(id);
    update();
}

ApplicationMenu::~ApplicationMenu() = default;

void ApplicationMenu::setWindow(std::optional<uint64_t> window)
{
    if (m_window == window)
        return;
    m_window = window;
    scheduleUpdate();
}

uint64_t ApplicationMenu::windowId() const
{
    return m_window.value_or(m_windows.activeWindow());
}

std::string ApplicationMenu::importKey(const Address &address)
{
    const compositor::GtkMenuAddress &gtk = address.gtk;
    if (gtk.hasMenus()) {
        return gtk.busName + '\n' + gtk.menubarPath + '\n' + gtk.appMenuPath + '\n' + gtk.applicationPath + '\n'
                + gtk.windowPath;
    }
    if (address.service.empty() || address.path.empty())
        return {};
    return address.service + '\n' + address.path;
}

void ApplicationMenu::setDesktop(bool desktop)
{
    if (m_desktop == desktop)
        return;
    m_desktop = desktop;
    scheduleUpdate();
}

void ApplicationMenu::retranslate()
{
    if (m_desktop)
        scheduleUpdate();
}

ApplicationMenu::Address ApplicationMenu::addressOf(uint64_t window) const
{
    Address address;
    const TaskWindow *client = m_windows.window(window);
    if (!client)
        return address;
    address.gtk = client->gtkMenu;
    address.service = client->menuService;
    address.path = client->menuPath;
    // Not every toolkit says which menu a window has; the registrar knows
    // the process that exported one.
    if (importKey(address).empty() && client->pid > 0 && m_registrar) {
        address.service = m_registrar->serviceForPid(uint32_t(client->pid));
        address.path = m_registrar->pathForPid(uint32_t(client->pid));
    }
    return address;
}

ApplicationMenu::Import *ApplicationMenu::importFor(const Address &address)
{
    const std::string key = importKey(address);
    if (key.empty() || !m_bus)
        return nullptr;

    if (const auto it = m_imports.find(key); it != m_imports.end())
        return &it->second;

    Import &import = m_imports[key];
    std::string service;
    if (address.gtk.hasMenus()) {
        service = address.gtk.busName;
        import.menu = std::make_unique<GtkMenu>(m_bus, address.gtk);
    } else {
        service = address.service;
        import.menu = std::make_unique<DBusMenu>(m_bus, address.service, address.path);
    }
    compositor::MenuModel *menu = import.menu.get();
    import.subscriptions.push_back(menu->menuUpdated.connect([this, key](int32_t id) { onImported(key, id); }));
    import.subscriptions.push_back(menu->activationRequested.connect([this, menu](int32_t id) {
        const compositor::MenuItem *item = menu->item(id);
        if (menu == m_menu && item && item->parent == 0)
            activationRequested(id);
    }));

    if (!m_serviceWatches.count(service)) {
        m_serviceWatches.emplace(service, m_bus->watchName(service, [this, service](const std::string &owner) {
            if (owner.empty())
                dropService(service);
        }));
    }
    return &import;
}

void ApplicationMenu::prefetch(uint64_t window)
{
    const TaskWindow *client = m_windows.window(window);
    if (client && client->isTaskListWindow())
        importFor({client->gtkMenu, client->menuService, client->menuPath});
}

void ApplicationMenu::onImported(const std::string &key, int32_t id)
{
    const auto it = m_imports.find(key);
    if (it == m_imports.end())
        return;
    Import &import = it->second;
    const compositor::MenuItem *parent = import.menu->item(id);
    if (!parent)
        return;
    if (id == 0)
        import.ready = true;

    // Prefetches every level below, one more as each arrives, without an
    // "opened" event, which no "closed" would follow: the key equivalents
    // in submenus are known before the menus open.
    for (int32_t child : std::vector<int32_t>(parent->children)) {
        const compositor::MenuItem *item = import.menu->item(child);
        if (item && item->hasSubmenu && !item->childrenLoaded && item->children.empty())
            import.menu->prepare(child);
    }

    if (id == 0 && key == m_pendingKey)
        commitPending();
}

void ApplicationMenu::dropService(const std::string &service)
{
    bool shownGone = false;
    const std::string prefix = service + '\n';
    // Kept until switched() is out: the menus open on them close there.
    std::vector<Import> gone;
    for (auto it = m_imports.begin(); it != m_imports.end();) {
        if (!it->first.starts_with(prefix)) {
            ++it;
            continue;
        }
        if (it->second.menu.get() == m_menu) {
            shownGone = true;
            m_menu = nullptr;
        }
        if (it->first == m_pendingKey)
            m_pendingKey.clear();
        it->second.subscriptions.clear();
        gone.push_back(std::move(it->second));
        it = m_imports.erase(it);
    }

    if (shownGone)
        switched();
    gone.clear();

    // Last: the watch is what called.
    m_serviceWatches.erase(service);
}

void ApplicationMenu::scheduleUpdate()
{
    if (!m_updateTimer.isActive())
        m_updateTimer.start(std::chrono::nanoseconds(0));
}

// The service watch covers only the exporting process leaving, and an
// application exports one path per window.
void ApplicationMenu::pruneImports()
{
    std::set<std::string> used;
    for (uint64_t window : m_windows.windows()) {
        if (const std::string key = importKey(addressOf(window)); !key.empty())
            used.insert(key);
    }
    for (auto it = m_imports.begin(); it != m_imports.end();) {
        if (used.count(it->first) || it->second.menu.get() == m_menu || it->first == m_pendingKey) {
            ++it;
            continue;
        }
        it = m_imports.erase(it);
    }
}

void ApplicationMenu::update()
{
    const std::string previousPending = std::exchange(m_pendingKey, std::string());
    m_pendingTimer.stop();

    const std::string title = applicationTitle();

    if (m_desktop) {
        commit(title, nullptr);
        return;
    }
    if (title.empty()) {
        commit({}, nullptr);
        return;
    }

    if (const TaskWindow *client = m_windows.window(windowId()); client && client->mainMenu) {
        commit(title, client->mainMenu.get(), client->mainMenu);
        return;
    }

    const Address address = addressOf(windowId());
    Import *import = importFor(address);
    if (!import) {
        commit(title, nullptr);
        return;
    }
    if (import->ready) {
        commit(title, import->menu.get());
        return;
    }

    const std::string key = importKey(address);
    m_pendingKey = key;
    m_pendingTitle = title;
    if (key != previousPending)
        m_pendingTimer.start(kPendingMenuTimeout);
    else if (m_title != title)
        commit(title, nullptr);
}

void ApplicationMenu::commitPending()
{
    const auto it = m_imports.find(m_pendingKey);
    m_pendingKey.clear();
    m_pendingTimer.stop();
    if (it != m_imports.end())
        commit(m_pendingTitle, it->second.menu.get());
}

void ApplicationMenu::commit(const std::string &title, compositor::MenuModel *menu,
                             std::shared_ptr<compositor::MenuModel> held)
{
    const bool shown = !title.empty();
    if (shown == m_shown && menu == m_menu) {
        if (title != m_title) {
            m_title = title;
            titleChanged();
        }
        return;
    }
    m_title = title;
    m_menu = menu;
    m_shown = shown;
    // Released after the switch: the menus open on the previous one close
    // there.
    std::shared_ptr<compositor::MenuModel> previous = std::exchange(m_heldMenu, std::move(held));
    switched();
}

std::string ApplicationMenu::applicationTitle() const
{
    if (m_desktop)
        return tr("Desktop");
    const uint64_t window = windowId();
    const TaskWindow *client = m_windows.window(window);
    if (!client || !client->isTaskListWindow())
        return {};
    if (const DesktopEntryPtr entry = m_tasks.entryForWindow(window))
        return entry->name;
    if (client->mainMenu) {
        for (int32_t id : client->mainMenu->root().children) {
            const compositor::MenuItem *item = client->mainMenu->item(id);
            if (item && item->role == compositor::MenuItem::Role::Application && !item->label.empty())
                return compositor::plainMenuLabel(item->label);
        }
    }
    return client->title;
}

void ApplicationMenu::quitApplication()
{
    const uint64_t window = windowId();
    const TaskWindow *client = m_windows.window(window);
    if (client && client->isTaskListWindow())
        m_windows.quitApplication(window);
}

void ApplicationMenu::hideApplication()
{
    const uint64_t window = windowId();
    const TaskWindow *client = m_windows.window(window);
    if (!m_desktop && client && client->isTaskListWindow())
        m_windows.hideApplication(window);
}

void ApplicationMenu::hideOtherApplications()
{
    const uint64_t window = windowId();
    const TaskWindow *client = m_windows.window(window);
    const bool keepActive = !m_desktop && client && client->isTaskListWindow();
    m_windows.hideOtherApplications(keepActive ? window : 0);
}

} // namespace cutefish::shell
