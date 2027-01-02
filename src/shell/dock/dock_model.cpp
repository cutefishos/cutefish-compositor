// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_model.h"

#include <algorithm>
#include <filesystem>

#include "base/appimage.h"
#include "base/application_bundle.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/mime_database.h"
#include "base/property_list.h"
#include "base/settings.h"
#include "shell/common/app_launcher.h"
#include "shell/common/file_thread.h"
#include "shell/common/running_applications.h"
#include "shell/common/task_manager.h"
#include "shell/common/task_windows.h"
#include "shell/common/text_match.h"
#include "shell/dock/dock_settings.h"
#include "ui/icon.h"
#include "ui/theme.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace pinned_applications {

static constexpr const char *kKey = "Dock/Pinned";

const std::vector<std::string> &defaults()
{
    static const std::vector<std::string> list = {
            "cutefish-overview",     "cutefish-filemanager", "cutefish-terminal",    "chromium",
            "cutefish-settings",     "cutefish-clock",       "cutefish-calendar",    "cutefish-calculator",
            "cutefish-debinstaller", "cutefish-screenshot",  "cutefish-videoplayer",
    };
    return list;
}

std::optional<std::vector<std::string>> load(const std::string &path)
{
    const base::Settings settings(path);
    if (!settings.contains(kKey))
        return std::nullopt;
    return settings.stringListValue(kKey);
}

void save(const std::string &path, const std::vector<std::string> &desktopIds)
{
    writeSettings(path, [desktopIds](base::Settings &settings) { settings.setValue(kKey, desktopIds); });
}

} // namespace pinned_applications

static std::string absolutePath(const std::string &path)
{
    std::error_code error;
    return std::filesystem::absolute(path, error).lexically_normal().string();
}

static std::string windowIcon(const TaskWindow *client, const std::string &application)
{
    if (client && !client->iconFile.empty())
        return client->iconFile;

    const std::string name = toLower(application);
    if (!name.starts_with('/') && !ui::themeIconPath(name, DockSettings::kBaseIconSize).empty())
        return name;
    return "application-x-executable";
}

DockModel::DockModel(TaskManager &tasks, ApplicationLauncher &launcher, std::string pinsPath,
                     RunningApplications *running)
    : m_tasks(tasks)
    , m_windows(tasks.taskWindows())
    , m_applications(tasks.applicationSource())
    , m_launcher(launcher)
    , m_running(running)
    , m_pinsPath(std::move(pinsPath))
{
    m_installedTimer.setSingleShot(true);
    m_installedTimer.onTimeout = [this] { checkInstalled(); };

    m_subscriptions.push_back(m_tasks.readyChanged.connect([this] { load(); }));
    m_subscriptions.push_back(
            m_tasks.applicationAdded.connect([this](const std::string &a) { syncApplication(a); }));
    m_subscriptions.push_back(
            m_tasks.applicationRemoved.connect([this](const std::string &a) { syncApplication(a); }));
    m_subscriptions.push_back(
            m_tasks.applicationChanged.connect([this](const std::string &a) { syncApplication(a); }));
    m_subscriptions.push_back(m_windows.activeWindowChanged.connect([this](uint64_t id) { onActiveChanged(id); }));
    if (m_running) {
        m_subscriptions.push_back(
                m_running->changed.connect([this](const std::string &a) { syncApplication(a); }));
    }
    // The task manager was connected first, so windows match a new scan before
    // the pins do.
    m_subscriptions.push_back(m_applications.changed.connect([this] { onApplicationsChanged(); }));

    m_subscriptions.push_back(ui::Theme::changed().connect([this] {
        for (int row = 0; row < count(); ++row) {
            DockItem &item = *m_items[size_t(row)];
            if (!item.desktopPath.empty() || item.windows.empty())
                continue;
            const std::string icon = windowIcon(m_windows.window(item.windows.front()), item.id);
            if (icon != item.iconName) {
                item.iconName = icon;
                dataChanged(row, row);
            }
        }
    }));

    m_pinsJob = runOnFileThread([path = m_pinsPath] { return pinned_applications::load(path); },
                                [this](std::optional<std::vector<std::string>> saved) {
                                    m_savedPins = std::move(saved);
                                    load();
                                });
}

DockModel::~DockModel() = default;

int DockModel::indexOf(const std::string &id) const
{
    for (size_t row = 0; row < m_items.size(); ++row) {
        if (m_items[row]->id == id)
            return int(row);
    }
    return -1;
}

int DockModel::rowOf(const DockItem *item) const
{
    for (size_t row = 0; row < m_items.size(); ++row) {
        if (m_items[row].get() == item)
            return int(row);
    }
    return -1;
}

DockItem *DockModel::findById(const std::string &id) const
{
    const int row = indexOf(id);
    return row < 0 ? nullptr : m_items[size_t(row)].get();
}

DockItem *DockModel::findByWindow(uint64_t window) const
{
    for (const auto &item : m_items) {
        if (std::find(item->windows.begin(), item->windows.end(), window) != item->windows.end())
            return item.get();
    }
    return nullptr;
}

DockItem *DockModel::findByDesktop(const std::string &desktopFile, DesktopEntryPtr *entry) const
{
    DesktopEntryPtr found = m_applications.byPath(desktopFile);
    if (!found)
        found = m_applications.byId(desktopFile);
    if (entry)
        *entry = found;
    if (found)
        return findById(found->id);

    if (!desktopFile.empty()) {
        const std::string path = absolutePath(desktopFile);
        for (const auto &item : m_items) {
            if (!item->desktopPath.empty() && absolutePath(item->desktopPath) == path)
                return item.get();
        }
    }
    return findById(desktopFile);
}

static std::string standalonePath(const std::string &path)
{
    if (std::string bundle = base::bundle::bundlePath(path); !bundle.empty())
        return bundle;
    return base::appimage::appImagePath(path);
}

static bool isBundle(const DockItem &item)
{
    return !standalonePath(item.desktopPath).empty();
}

static void showMissingBundle(DockItem *item)
{
    item->uninstalled = true;
    item->missing = true;
}

// Wildcards apply to an explicit drop without registering the application as a default for every type.
static DockItem::DropClaim bundleDropClaim(const std::string &path)
{
    using Claim = DockItem::DropClaim;
    const auto contents = base::file::read(path + "/Contents/Info.plist");
    const auto info = contents ? base::plist::read(*contents) : std::nullopt;
    const auto *documents = info ? info->find("CFBundleDocumentTypes") : nullptr;
    if (!documents)
        return Claim::DeclaredTypes;

    Claim claim = Claim::DeclaredTypes;
    for (const auto &document : documents->array) {
        if (document.string("CFBundleTypeRole") == "None" || document.string("LSHandlerRank") == "None")
            continue;
        if (const auto *extensions = document.find("CFBundleTypeExtensions")) {
            for (const std::string &extension : extensions->strings()) {
                if (extension == "*")
                    return Claim::FilesAndFolders;
            }
        }
        if (const auto *types = document.find("LSItemContentTypes")) {
            for (const std::string &type : types->strings()) {
                if (type == "public.item")
                    return Claim::FilesAndFolders;
                if (type == "public.data")
                    claim = Claim::Files;
            }
        }
    }
    return claim;
}

static void refreshDropClaim(DockItem *item, const base::DesktopEntry &entry)
{
    item->dropClaimJob.cancel();
    item->dropClaim = DockItem::DropClaim::DeclaredTypes;
    if (entry.bundle && !entry.exec.empty()) {
        item->dropClaimJob = base::runInThread([path = entry.path] { return bundleDropClaim(path); },
                                               [item](DockItem::DropClaim claim) { item->dropClaim = claim; });
    }
}

void DockModel::updateFromEntry(DockItem *item, const base::DesktopEntry &entry) const
{
    if (item->desktopPath != entry.path || item->missing)
        refreshDropClaim(item, entry);
    item->id = entry.id;
    if (!entry.icon.empty())
        item->iconName = entry.icon;
    else if (entry.isStandalone())
        item->iconName = "application-x-executable";
    if (!entry.name.empty())
        item->visibleName = entry.name;
    item->desktopPath = entry.path;
    // A bundle or AppImage outside ~/Applications is not listed, yet it runs.
    if (entry.shouldShow() || entry.isStandalone()) {
        item->uninstalled = false;
        item->missing = false;
    }
}

void DockModel::changed(DockItem *item)
{
    const int row = rowOf(item);
    if (row >= 0) {
        dataChanged(row, row);
        sectionsChanged();
    }
}

int DockModel::pinnedCount() const
{
    return int(std::count_if(m_items.begin(), m_items.end(),
                             [](const auto &item) { return item->fixed || item->isPinned; }));
}

int DockModel::firstMovableRow() const
{
    int row = 0;
    while (row < count() && m_items[size_t(row)]->fixed)
        ++row;
    return row;
}

void DockModel::addItem(const std::string &desktopFile)
{
    insert(desktopFile, count());
}

void DockModel::removeItem(const std::string &desktopFile)
{
    if (DockItem *item = findByDesktop(desktopFile))
        unPin(item->id);
}

bool DockModel::isDesktopPinned(const std::string &desktopFile) const
{
    const DockItem *item = findByDesktop(desktopFile);
    return item && item->isPinned;
}

int DockModel::desktopRow(const std::string &desktopFile)
{
    DesktopEntryPtr entry;
    DockItem *item = findByDesktop(desktopFile, &entry);
    if (item && entry) {
        updateFromEntry(item, *entry);
        changed(item);
    }
    return rowOf(item);
}

void DockModel::clicked(const std::string &id)
{
    DockItem *item = findById(id);
    if (!item)
        return;

    if (item->id != kLaunchpadId && hideLaunchpad)
        hideLaunchpad();

    if (item->windows.empty()) {
        openNewInstance(item->id);
    } else if (unhide(item)) {
        if (item->currentActive >= item->windows.size())
            item->currentActive = 0;
        m_windows.activate(item->windows[item->currentActive]);
    } else if (item->windows.size() > 1) {
        if (++item->currentActive == item->windows.size())
            item->currentActive = 0;
        m_windows.activate(item->windows[item->currentActive]);
    } else {
        m_windows.activate(item->windows.front());
    }
}

void DockModel::raiseWindow(const std::string &id)
{
    DockItem *item = findById(id);
    if (!item || item->windows.empty())
        return;
    if (item->currentActive >= item->windows.size())
        item->currentActive = 0;
    if (hideLaunchpad)
        hideLaunchpad();
    unhide(item);
    m_windows.activate(item->windows[item->currentActive]);
}

std::vector<DockModel::WindowInfo> DockModel::windows(const std::string &id) const
{
    std::vector<WindowInfo> list;
    const DockItem *item = findById(id);
    if (!item)
        return list;
    const uint64_t active = m_windows.activeWindow();
    for (uint64_t window : item->windows) {
        const TaskWindow *client = m_windows.window(window);
        const std::string title = client ? client->title : std::string();
        list.push_back({window, title.empty() ? item->visibleName : title, window == active});
    }
    return list;
}

std::shared_ptr<compositor::MenuModel> DockModel::dockMenu(const std::string &id) const
{
    const DockItem *item = findById(id);
    if (!item)
        return nullptr;
    for (uint64_t window : item->windows) {
        const TaskWindow *client = m_windows.window(window);
        if (client && client->dockMenu)
            return client->dockMenu;
    }
    return nullptr;
}

void DockModel::activateWindow(uint64_t window)
{
    DockItem *item = findByWindow(window);
    if (!item)
        return;
    if (hideLaunchpad)
        hideLaunchpad();
    item->currentActive = size_t(std::find(item->windows.begin(), item->windows.end(), window) - item->windows.begin());
    m_windows.activate(window);
}

bool DockModel::unhide(DockItem *item)
{
    bool wasHidden = false;
    for (uint64_t window : item->windows) {
        const TaskWindow *client = m_windows.window(window);
        if (!client || !client->hidden)
            continue;
        m_windows.setHidden(window, false);
        wasHidden = true;
    }
    return wasHidden;
}

bool DockModel::openNewInstance(const std::string &id)
{
    DockItem *item = findById(id);
    if (!item)
        return false;

    if (item->id == kLaunchpadId) {
        if (toggleLaunchpad)
            toggleLaunchpad();
        return true;
    }

    if (hideLaunchpad)
        hideLaunchpad();

    // Without a desktop entry there is no command: a client's app id could name
    // a program it wrote.
    const DesktopEntryPtr entry = m_applications.byId(item->id);
    if (!entry && item->missing) {
        base::DesktopEntry bundle;
        bundle.id = item->desktopPath;
        m_launcher.launch(bundle);
    } else if (entry && entry->bundle && entry->exec.empty()) {
        ApplicationLauncher::openInFileManager(entry->path);
    } else if (entry) {
        m_launcher.launch(*entry);
    } else {
        return false;
    }
    if (launched && !item->running && (!entry || entry->startupNotify))
        launched(item->id);
    return true;
}

void DockModel::quit(const std::string &id)
{
    DockItem *item = findById(id);
    if (!item)
        return;

    if (item->windows.empty()) {
        if (item->running && m_running)
            m_running->quit(item->id);
        return;
    }

    std::vector<std::string> quitIds;
    bool anyProcess = false;
    for (uint64_t window : std::vector<uint64_t>(item->windows)) {
        const TaskWindow *client = m_windows.window(window);
        if (!client)
            continue;
        anyProcess |= client->pid != 0;
        const std::string appId = toLower(client->appId);
        if (!appId.empty()) {
            if (std::find(quitIds.begin(), quitIds.end(), appId) != quitIds.end())
                continue;
            quitIds.push_back(appId);
        }
        m_windows.quitApplication(window);
    }

    if (anyProcess)
        return;
    std::string runtimeId;
    if (const DesktopEntryPtr entry = m_applications.byPath(item->desktopPath))
        runtimeId = entry->id;
    if (runtimeId.empty())
        return;
    auto timer = std::make_unique<base::Timer>();
    base::Timer *raw = timer.get();
    raw->setSingleShot(true);
    raw->onTimeout = [this, runtimeId, id] {
        const DockItem *current = findById(id);
        if (!current || current->windows.empty())
            m_launcher.quitApplication(runtimeId);
    };
    raw->start(kQuitGrace);
    // Timers that went off are dropped here, never from their own callback.
    std::erase_if(m_quitTimers, [](const auto &timer) { return !timer->isActive(); });
    m_quitTimers.push_back(std::move(timer));
}

void DockModel::pin(const std::string &id)
{
    DockItem *item = findById(id);
    if (!item || item->fixed || item->isPinned)
        return;
    pinAt(rowOf(item), pinnedCount());
}

void DockModel::unPin(const std::string &id)
{
    DockItem *item = findById(id);
    if (!item || item->fixed || !item->isPinned)
        return;
    unPinAt(rowOf(item), pinnedCount() - 1);
}

void DockModel::unPinAt(int from, int row)
{
    if (from < firstMovableRow() || from >= count())
        return;

    DockItem *item = m_items[size_t(from)].get();
    item->isPinned = false;
    if (!item->running) {
        m_items.erase(m_items.begin() + from);
        rowsRemoved(from, 1);
        sectionsChanged();
    } else {
        moveItem(from, std::clamp(row, pinnedCount(), count() - 1));
        changed(item);
    }
    savePins();
    pinsChanged();
}

static bool listsType(const std::vector<std::string> &listed, const std::string &type)
{
    for (const std::string &entry : listed) {
        if (entry == type || base::mime::inherits(type, entry))
            return true;
        if (entry.ends_with("/*") && type.starts_with(std::string_view(entry).substr(0, entry.size() - 1)))
            return true;
    }
    return false;
}

bool DockModel::opensFiles(const std::string &id, const std::vector<std::string> &mimeTypes) const
{
    const DockItem *item = findById(id);
    const DesktopEntryPtr entry = item ? m_applications.byId(item->id) : nullptr;
    if (!entry || entry->exec.empty() || mimeTypes.empty())
        return false;
    return std::ranges::all_of(mimeTypes, [&](const std::string &type) {
        if (entry->bundle && item->desktopPath == entry->path && !type.empty()) {
            if (item->dropClaim == DockItem::DropClaim::FilesAndFolders)
                return true;
            if (item->dropClaim == DockItem::DropClaim::Files && type != "inode/directory")
                return true;
        }
        return listsType(entry->mimeTypes, type);
    });
}

bool DockModel::openFiles(const std::string &id, const std::vector<std::string> &paths)
{
    const DockItem *item = findById(id);
    const DesktopEntryPtr entry = item ? m_applications.byId(item->id) : nullptr;
    if (!entry || entry->exec.empty() || paths.empty())
        return false;
    if (hideLaunchpad)
        hideLaunchpad();
    m_launcher.launch(*entry, paths);
    return true;
}

bool DockModel::dropApplication(const std::string &id, int row, bool pinned)
{
    DockItem *item = findById(id);
    if (!item || item->fixed || (item->isPinned && !pinned))
        return false;

    const int from = rowOf(item);
    const int to = from < row ? row - 1 : row;
    if (pinned) {
        if (item->desktopPath.empty())
            return false;
        pinAt(from, to);
    } else {
        moveItem(from, std::clamp(to, pinnedCount(), count() - 1));
        savePins();
    }
    return true;
}

bool DockModel::pinAt(int from, int row)
{
    if (from < firstMovableRow() || from >= count())
        return false;
    DockItem *item = m_items[size_t(from)].get();
    if (item->desktopPath.empty() || item->uninstalled)
        return false;

    const bool wasPinned = item->isPinned;
    const int end = pinnedCount() - (wasPinned ? 1 : 0);
    item->isPinned = true;
    moveItem(from, std::clamp(row, firstMovableRow(), std::max(firstMovableRow(), end)));
    changed(item);
    savePins();
    if (!wasPinned)
        pinsChanged();
    return true;
}

void DockModel::move(int from, int to, bool commit)
{
    if (from < firstMovableRow() || from >= count() || to < firstMovableRow() || to >= count())
        return;

    const int boundary = pinnedCount();
    const bool pinned = m_items[size_t(from)]->isPinned;
    if (pinned != (to < boundary)) {
        if (commit && !pinned)
            pinAt(from, to);
        return;
    }
    moveItem(from, to);
}

void DockModel::moveItem(int from, int to)
{
    if (from == to || from < 0 || to < 0 || from >= count() || to >= count())
        return;
    if (m_items[size_t(from)]->fixed || m_items[size_t(to)]->fixed)
        return;
    auto item = std::move(m_items[size_t(from)]);
    m_items.erase(m_items.begin() + from);
    m_items.insert(m_items.begin() + to, std::move(item));
    rowMoved(from, to);
    sectionsChanged();
}

bool DockModel::insert(const std::string &desktopFile, int row, int existingRow)
{
    DesktopEntryPtr entry;
    DockItem *existing = findByDesktop(desktopFile, &entry);
    if (existingRow >= 0) {
        if (existingRow < firstMovableRow() || existingRow >= count())
            return false;
        existing = m_items[size_t(existingRow)].get();
    }

    row = std::clamp(row, firstMovableRow(), std::max(firstMovableRow(), pinnedCount()));
    if (existing) {
        if (entry)
            updateFromEntry(existing, *entry);
        const int from = rowOf(existing);
        return pinAt(from, from < row ? row - 1 : row);
    }
    if (!entry)
        return false;

    auto item = std::make_unique<DockItem>();
    updateFromEntry(item.get(), *entry);
    item->isPinned = true;
    m_items.insert(m_items.begin() + row, std::move(item));
    rowsInserted(row, 1);
    sectionsChanged();
    savePins();
    pinsChanged();
    return true;
}

std::string DockModel::iconNameForWindow(uint64_t window) const
{
    if (const DockItem *item = findByWindow(window))
        return item->iconName;
    const TaskWindow *client = m_windows.window(window);
    return client ? windowIcon(client, client->appId) : std::string();
}

std::string DockModel::appIdForWindow(uint64_t window) const
{
    const DockItem *item = findByWindow(window);
    return item ? item->id : std::string();
}

void DockModel::load()
{
    if (m_loaded || !m_tasks.isReady() || !m_savedPins)
        return;

    m_loaded = true;
    loadPins(*m_savedPins);
    for (const std::string &application : std::vector<std::string>(m_tasks.applications()))
        syncApplication(application);
    if (m_running) {
        for (const std::string &application : m_running->applications())
            syncApplication(application);
    }

    // Saved pins are checked at once; later changes may be an upgrade in
    // progress.
    checkInstalled();
    loaded();
}

void DockModel::retranslate()
{
    if (DockItem *launchpad = findById(kLaunchpadId)) {
        launchpad->visibleName = tr("Apps");
        changed(launchpad);
    }
}

void DockModel::loadPins(const std::optional<std::vector<std::string>> &saved)
{
    auto launchpad = std::make_unique<DockItem>();
    launchpad->id = kLaunchpadId;
    launchpad->iconName = kLaunchpadId;
    launchpad->visibleName = tr("Apps");
    launchpad->fixed = true;

    std::vector<std::unique_ptr<DockItem>> items;
    items.push_back(std::move(launchpad));
    const std::vector<std::string> &ids = saved ? *saved : pinned_applications::defaults();
    for (const std::string &id : ids) {
        const DesktopEntryPtr entry = m_applications.byId(id);
        const bool listed = std::any_of(items.begin(), items.end(), [&id](const auto &item) { return item->id == id; });
        const std::string bundle = standalonePath(id);
        if ((!entry && bundle.empty()) || listed)
            continue;
        auto item = std::make_unique<DockItem>();
        if (entry) {
            updateFromEntry(item.get(), *entry);
        } else {
            item->id = bundle;
            item->desktopPath = bundle;
            item->visibleName = std::filesystem::path(bundle).stem().string();
            showMissingBundle(item.get());
        }
        item->isPinned = true;
        items.push_back(std::move(item));
    }

    const int first = count();
    const int added = int(items.size());
    for (auto &item : items)
        m_items.push_back(std::move(item));
    rowsInserted(first, added);
    sectionsChanged();
    pinsChanged();

    if (saved && size_t(added - 1) < saved->size())
        savePins();
}

void DockModel::savePins()
{
    std::vector<std::string> ids;
    for (const auto &item : m_items) {
        if (item->isPinned)
            ids.push_back(item->id);
    }
    pinned_applications::save(m_pinsPath, ids);
}

void DockModel::onApplicationsChanged()
{
    if (!m_loaded || m_applications.isLoading())
        return;

    for (const auto &item : m_items) {
        if (item->fixed)
            continue;
        if (const DesktopEntryPtr entry = m_applications.byId(item->id)) {
            if (entry->path == item->desktopPath && !item->missing)
                refreshDropClaim(item.get(), *entry);
            if (item->windows.empty())
                updateFromEntry(item.get(), *entry);
        }
        changed(item.get());
    }

    m_installedTimer.start(kUninstallGrace);
}

void DockModel::checkInstalled()
{
    if (m_applications.isLoading())
        return;

    const std::vector<std::string> desktops = base::DesktopEntry::currentDesktops();
    for (int row = count() - 1; row >= 0; --row) {
        DockItem *item = m_items[size_t(row)].get();
        if (item->fixed || item->desktopPath.empty())
            continue;

        DesktopEntryPtr entry = m_applications.byPath(item->desktopPath);
        if (!entry)
            entry = m_applications.byId(item->id);
        const bool bundle = isBundle(*item);
        const bool uninstalled = !entry || (!entry->bundle && !entry->shouldShow(desktops));
        if (item->uninstalled == uninstalled)
            continue;

        if (bundle && item->isPinned) {
            if (uninstalled)
                showMissingBundle(item);
            else
                updateFromEntry(item, *entry);
            changed(item);
            continue;
        }
        item->uninstalled = uninstalled;
        if (uninstalled && item->isPinned)
            unPinAt(row, pinnedCount() - 1);
        else
            changed(item);
    }
}

void DockModel::syncApplication(const std::string &application)
{
    if (!m_loaded)
        return;

    const std::vector<uint64_t> windows = m_tasks.windows(application);
    DockItem *item = findById(application);
    const bool runsWithoutWindows = windows.empty() && m_running && m_running->showsInDock(application);

    if (windows.empty() && !runsWithoutWindows) {
        if (!item || item->fixed)
            return;
        if (item->isPinned) {
            item->windows.clear();
            item->running = false;
            item->currentActive = 0;
            item->isActive = false;
            changed(item);
            return;
        }
        const int row = rowOf(item);
        m_items.erase(m_items.begin() + row);
        rowsRemoved(row, 1);
        sectionsChanged();
        return;
    }

    std::unique_ptr<DockItem> created;
    if (!item) {
        created = std::make_unique<DockItem>();
        created->id = application;
        item = created.get();
    }

    item->windows = windows;
    item->running = true;
    const uint64_t active = m_windows.activeWindow();
    const auto activeIt = std::find(windows.begin(), windows.end(), active);
    item->isActive = activeIt != windows.end();
    if (item->isActive)
        item->currentActive = size_t(activeIt - windows.begin());
    else if (item->currentActive >= windows.size())
        item->currentActive = 0;

    DesktopEntryPtr entry = m_tasks.entry(application);
    if (!entry && runsWithoutWindows)
        entry = m_running->entry(application);
    if (entry) {
        updateFromEntry(item, *entry);
    } else if (runsWithoutWindows) {
        if (item->visibleName.empty())
            item->visibleName = application;
        if (item->iconName.empty())
            item->iconName = toLower(application);
    } else if (item->desktopPath.empty()) {
        const TaskWindow *client = m_windows.window(windows.front());
        const std::string title = client ? client->title : std::string();
        item->visibleName = title.empty() ? application : title;
        item->iconName = windowIcon(client, application);
    }

    if (!created) {
        changed(item);
        return;
    }
    m_items.push_back(std::move(created));
    rowsInserted(count() - 1, 1);
    sectionsChanged();
}

void DockModel::onActiveChanged(uint64_t window)
{
    for (size_t row = 0; row < m_items.size(); ++row) {
        DockItem *item = m_items[row].get();
        const auto it = std::find(item->windows.begin(), item->windows.end(), window);
        const bool active = it != item->windows.end();
        if (active)
            item->currentActive = size_t(it - item->windows.begin());
        if (item->isActive == active)
            continue;
        item->isActive = active;
        dataChanged(int(row), int(row));
    }
}

} // namespace cutefish::shell
