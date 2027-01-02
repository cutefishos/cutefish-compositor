// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/launchpad/launchpad_model.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <tuple>
#include <unistd.h>
#include <utility>

#include "base/locale.h"
#include "base/paths.h"
#include "base/settings.h"
#include "base/strings.h"
#include "shell/common/app_launcher.h"
#include "shell/common/applications.h"
#include "shell/common/file_thread.h"
#include "shell/common/text_match.h"

namespace cutefish::shell {

static void updateItem(LaunchpadItem *item, const base::DesktopEntry &entry)
{
    item->id = entry.id;
    item->name = entry.name;
    item->genericName = entry.genericName;
    item->comment = entry.comment;
    item->iconName = entry.icon;
}

static std::string absolutePath(const std::string &path)
{
    std::error_code error;
    return std::filesystem::absolute(path, error).lexically_normal().string();
}

static std::string folderNumber(const std::string &id)
{
    return id.substr(std::strlen(LaunchpadItem::kFolderPrefix));
}

LaunchpadModel::LaunchpadModel(Applications &applications, ApplicationLauncher &launcher, std::string path,
                               std::function<bool(const std::string &)> isPinned)
    : m_applications(applications)
    , m_launcher(launcher)
    , m_isPinned(std::move(isPinned))
    , m_path(std::move(path))
    , m_rows(*this, [](const LaunchpadItem &item) { return item.id; },
             [](const LaunchpadItem &a, const LaunchpadItem &b) {
                 return a.name == b.name && a.genericName == b.genericName && a.comment == b.comment
                         && a.iconName == b.iconName && a.newInstalled == b.newInstalled
                         && std::equal(a.children.begin(), a.children.end(), b.children.begin(),
                                       b.children.end(), [](const LaunchpadItem &x, const LaunchpadItem &y) {
                                           return x.id == y.id && x.name == y.name && x.iconName == y.iconName
                                                   && x.newInstalled == y.newInstalled;
                                       });
             })
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.onTimeout = [this] { save(); };

    m_applicationsChanged = m_applications.changed.connect([this] { onApplicationsChanged(); });
    m_load = runOnFileThread([path = m_path] { return load(path); },
                             [this](Stored stored) {
                                 m_firstLoad = !stored.valid;
                                 if (stored.valid) {
                                     m_items = std::move(stored.items);
                                     const auto isNew = [&stored](const LaunchpadItem &item) {
                                         return std::find(stored.newAppIds.begin(), stored.newAppIds.end(),
                                                          item.id)
                                                 != stored.newAppIds.end();
                                     };
                                     for (LaunchpadItem &item : m_items) {
                                         item.newInstalled = isNew(item);
                                         for (LaunchpadItem &child : item.children)
                                             child.newInstalled = isNew(child);
                                     }
                                 }
                                 m_loaded = true;
                                 onApplicationsChanged();
                             });
}

LaunchpadModel::~LaunchpadModel()
{
    save();
    waitForFileThread();
}

LaunchpadModel::Stored LaunchpadModel::load(const std::string &path)
{
    const base::Settings settings(path);
    Stored stored;
    if (!settings.contains("Launchpad/order"))
        return stored;

    for (const std::string &id : settings.stringListValue("Launchpad/order")) {
        LaunchpadItem item;
        item.id = id;
        if (item.isFolder()) {
            const std::string group = "Launchpad/Folder" + folderNumber(id);
            item.name = settings.stringValue(group + "/name");
            for (const std::string &child : settings.stringListValue(group + "/apps")) {
                LaunchpadItem app;
                app.id = child;
                item.children.push_back(std::move(app));
            }
        }
        stored.items.push_back(std::move(item));
    }
    stored.valid = true;
    stored.newAppIds = settings.stringListValue("Launchpad/newAppIds");
    return stored;
}

void LaunchpadModel::save()
{
    // A shutdown before the first scan must not set a baseline.
    if (!m_loaded || m_firstLoad)
        return;
    m_saveTimer.stop();

    std::vector<std::string> order;
    std::vector<std::string> newAppIds;
    std::vector<std::tuple<std::string, std::string, std::vector<std::string>>> folders;
    for (const LaunchpadItem &item : itemsWithAbsent()) {
        order.push_back(item.id);
        if (!item.isFolder()) {
            if (item.newInstalled)
                newAppIds.push_back(item.id);
            continue;
        }
        std::vector<std::string> apps;
        for (const LaunchpadItem &child : item.children) {
            apps.push_back(child.id);
            if (child.newInstalled)
                newAppIds.push_back(child.id);
        }
        folders.emplace_back(folderNumber(item.id), item.name, std::move(apps));
    }

    fileThread().post([path = m_path, order, newAppIds, folders] {
        base::Settings settings(path);
        settings.remove("Launchpad");
        settings.setValue("Launchpad/order", order);
        settings.setValue("Launchpad/newAppIds", newAppIds);
        for (const auto &[number, name, apps] : folders) {
            settings.setValue("Launchpad/Folder" + number + "/name", name);
            settings.setValue("Launchpad/Folder" + number + "/apps", apps);
        }
        settings.sync();
    });
}

void LaunchpadModel::delaySave()
{
    if (m_reorderBase) {
        m_savePending = true;
        return;
    }
    m_saveTimer.start(kSaveDelay);
}

void LaunchpadModel::beginReorder()
{
    m_reorderBase = m_items;
    m_saveDueBeforeReorder = m_saveTimer.isActive();
    m_saveTimer.stop();
    m_savePending = false;
}

void LaunchpadModel::endReorder(bool keep)
{
    if (!m_reorderBase)
        return;
    std::vector<LaunchpadItem> base = *std::exchange(m_reorderBase, std::nullopt);
    bool save = std::exchange(m_saveDueBeforeReorder, false);
    if (keep) {
        save = std::exchange(m_savePending, false) || save;
    } else {
        const std::vector<LaunchpadItem> before = base;
        m_savePending = false;
        std::map<std::string, bool> newInstalled;
        for (const LaunchpadItem &item : m_items) {
            newInstalled[item.id] = item.newInstalled;
            for (const LaunchpadItem &child : item.children)
                newInstalled[child.id] = child.newInstalled;
        }
        std::set<std::string> seen;
        for (LaunchpadItem &item : base) {
            for (LaunchpadItem &child : item.children) {
                if (const auto it = newInstalled.find(child.id); it != newInstalled.end())
                    child.newInstalled = it->second;
                seen.insert(child.id);
            }
            if (const auto it = newInstalled.find(item.id); it != newInstalled.end() && !item.isFolder())
                item.newInstalled = it->second;
            seen.insert(item.id);
        }
        for (const LaunchpadItem &item : m_items) {
            if (!item.isFolder() && !seen.count(item.id))
                base.push_back(item);
        }
        m_items = std::move(base);
        reconcile();
        updateRows();
        save = save || m_items != before;
    }
    if (save)
        delaySave();
}

void LaunchpadModel::search(const std::string &key)
{
    const std::string trimmed(base::strings::trimmed(key));
    if (trimmed == m_searchKey)
        return;
    m_searchKey = trimmed;
    updateRows();
}

void LaunchpadModel::refreshVisibility()
{
    updateRows();
}

void LaunchpadModel::syncVisible()
{
    m_visible.clear();
    for (const LaunchpadItem &item : m_items) {
        if (!item.isFolder()) {
            if (!hiddenByDock(item.id))
                m_visible.push_back(item);
            continue;
        }
        LaunchpadItem folder = item;
        std::erase_if(folder.children, [this](const LaunchpadItem &child) { return hiddenByDock(child.id); });
        if (folder.children.empty())
            continue;
        folder.newInstalled = std::any_of(folder.children.begin(), folder.children.end(),
                                          [](const LaunchpadItem &child) { return child.newInstalled; });
        m_visible.push_back(std::move(folder));
    }
}

void LaunchpadModel::updateRows()
{
    syncVisible();
    if (m_searchKey.empty()) {
        m_rows.sync(m_visible);
        return;
    }
    std::vector<LaunchpadItem> results;
    const auto match = [this, &results](const LaunchpadItem &item) {
        if (containsIgnoringCase(item.name, m_searchKey) || containsIgnoringCase(item.genericName, m_searchKey)
            || containsIgnoringCase(item.comment, m_searchKey) || containsIgnoringCase(item.id, m_searchKey))
            results.push_back(item);
    };
    for (const LaunchpadItem &item : m_visible) {
        if (!item.isFolder())
            match(item);
        for (const LaunchpadItem &child : item.children)
            match(child);
    }
    m_rows.sync(results);
}

int LaunchpadModel::findById(const std::string &id) const
{
    std::string canonicalId = id;
    if (const DesktopEntryPtr entry = m_applications.byPath(id))
        canonicalId = entry->id;
    for (size_t i = 0; i < m_visible.size(); ++i) {
        if (m_visible[i].id == canonicalId)
            return int(i);
    }
    return -1;
}

int LaunchpadModel::itemIndex(const std::string &id) const
{
    std::string canonicalId = id;
    if (const DesktopEntryPtr entry = m_applications.byPath(id))
        canonicalId = entry->id;
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i].id == canonicalId)
            return int(i);
    }
    return -1;
}

bool LaunchpadModel::hiddenByDock(const std::string &id) const
{
    return !LaunchpadItem::isFolderId(id) && m_isPinned && m_isPinned(id);
}

void LaunchpadModel::clearNewInstalled(const std::vector<std::string> &ids)
{
    bool changed = false;
    for (const std::string &id : ids) {
        std::string canonicalId = id;
        if (const DesktopEntryPtr entry = m_applications.byPath(id))
            canonicalId = entry->id;
        LaunchpadItem *item = LaunchpadItem::isFolderId(canonicalId) ? nullptr : findItem(canonicalId);
        if (!item) {
            m_openedUnknownIds.insert(id);
            continue;
        }
        if (item->newInstalled) {
            item->newInstalled = false;
            changed = true;
        }
    }
    if (changed)
        this->changed();
}

void LaunchpadModel::move(int from, int to)
{
    // Indices are into the visible list, which the rows are only outside a
    // search.
    if (from == to || !m_searchKey.empty())
        return;
    if (from < 0 || to < 0 || size_t(from) >= m_visible.size() || size_t(to) >= m_visible.size())
        return;
    const int source = itemIndex(m_visible[size_t(from)].id);
    const int target = itemIndex(m_visible[size_t(to)].id);
    if (source < 0 || target < 0)
        return;
    LaunchpadItem item = std::move(m_items[size_t(source)]);
    m_items.erase(m_items.begin() + source);
    m_items.insert(m_items.begin() + target, std::move(item));
    updateRows();
    delaySave();
}

const LaunchpadItem *LaunchpadModel::item(const std::string &id) const
{
    for (const LaunchpadItem &item : m_items) {
        if (item.id == id)
            return &item;
        for (const LaunchpadItem &child : item.children) {
            if (child.id == id)
                return &child;
        }
    }
    return nullptr;
}

const LaunchpadItem *LaunchpadModel::visibleItem(const std::string &id) const
{
    for (const LaunchpadItem &item : m_visible) {
        if (item.id == id)
            return &item;
        for (const LaunchpadItem &child : item.children) {
            if (child.id == id)
                return &child;
        }
    }
    return nullptr;
}

LaunchpadItem *LaunchpadModel::findItem(const std::string &id)
{
    return const_cast<LaunchpadItem *>(std::as_const(*this).item(id));
}

std::string LaunchpadModel::folderOf(const std::string &id) const
{
    for (const LaunchpadItem &item : m_items) {
        for (const LaunchpadItem &child : item.children) {
            if (child.id == id)
                return item.id;
        }
    }
    return {};
}

std::string LaunchpadModel::newFolderId() const
{
    int highest = 0;
    const auto note = [&highest](const std::vector<LaunchpadItem> &items) {
        for (const LaunchpadItem &item : items) {
            if (item.isFolder())
                highest = std::max(highest, base::strings::toNumber<int>(folderNumber(item.id)).value_or(0));
        }
    };
    note(m_items);
    if (m_reorderBase)
        note(*m_reorderBase);
    for (const Absent &record : m_absent)
        note({record.item});
    return LaunchpadItem::kFolderPrefix + std::to_string(highest + 1);
}

std::optional<LaunchpadItem> LaunchpadModel::takeApplication(const std::string &id)
{
    for (auto it = m_items.begin(); it != m_items.end(); ++it) {
        if (it->id == id) {
            if (it->isFolder())
                return std::nullopt;
            LaunchpadItem item = std::move(*it);
            m_items.erase(it);
            return item;
        }
        auto &children = it->children;
        const auto child = std::find_if(children.begin(), children.end(),
                                        [&id](const LaunchpadItem &item) { return item.id == id; });
        if (child == children.end())
            continue;
        LaunchpadItem item = std::move(*child);
        children.erase(child);
        if (children.empty())
            m_items.erase(it);
        else if (children.size() == 1)
            *it = LaunchpadItem(std::move(children.front()));
        return item;
    }
    return std::nullopt;
}

bool LaunchpadModel::placeAbsent(std::vector<LaunchpadItem> *items, const std::vector<Absent> &absent,
                                 const Absent &record)
{
    std::vector<LaunchpadItem> *list = items;
    if (!record.folder.empty()) {
        const auto folder = std::find_if(items->begin(), items->end(),
                                         [&record](const LaunchpadItem &item) { return item.id == record.folder; });
        if (folder == items->end())
            return false;
        list = &folder->children;
    }

    size_t index = list->size();
    std::string after = record.after;
    std::set<std::string> visited;
    while (true) {
        if (after.empty()) {
            index = 0;
            break;
        }
        if (!visited.insert(after).second)
            break;
        const auto found = std::find_if(list->begin(), list->end(),
                                        [&after](const LaunchpadItem &item) { return item.id == after; });
        if (found != list->end()) {
            index = size_t(found - list->begin()) + 1;
            break;
        }
        const auto before = std::find_if(absent.begin(), absent.end(), [&record, &after](const Absent &other) {
            return other.folder == record.folder && other.item.id == after;
        });
        if (before == absent.end())
            break;
        after = before->after;
    }
    list->insert(list->begin() + std::ptrdiff_t(index), record.item);
    return true;
}

std::vector<LaunchpadItem> LaunchpadModel::itemsWithAbsent() const
{
    std::vector<LaunchpadItem> items = m_items;
    for (const Absent &record : m_absent) {
        if (record.folder.empty())
            placeAbsent(&items, m_absent, record);
    }
    for (const Absent &record : m_absent) {
        if (!record.folder.empty() && !placeAbsent(&items, m_absent, record))
            items.push_back(record.item);
    }
    return items;
}

void LaunchpadModel::changed()
{
    for (LaunchpadItem &item : m_items) {
        if (item.isFolder())
            item.newInstalled = std::any_of(item.children.begin(), item.children.end(),
                                            [](const LaunchpadItem &child) { return child.newInstalled; });
    }
    updateRows();
    delaySave();
}

std::string LaunchpadModel::createFolder(const std::string &id, const std::string &name)
{
    const int index = itemIndex(id);
    if (!m_searchKey.empty() || index < 0 || m_items[size_t(index)].isFolder())
        return {};
    LaunchpadItem folder;
    folder.id = newFolderId();
    folder.name = name;
    folder.children.push_back(std::move(m_items[size_t(index)]));
    m_items[size_t(index)] = std::move(folder);
    changed();
    return m_items[size_t(index)].id;
}

std::string LaunchpadModel::merge(const std::string &id, const std::string &target, const std::string &name)
{
    if (!m_searchKey.empty() || id == target || LaunchpadItem::isFolderId(id) || itemIndex(target) < 0
        || folderOf(id) == target)
        return {};
    std::optional<LaunchpadItem> app = takeApplication(id);
    if (!app)
        return {};
    const int index = itemIndex(target);
    LaunchpadItem &item = m_items[size_t(index)];
    if (!item.isFolder()) {
        LaunchpadItem folder;
        folder.id = newFolderId();
        folder.name = name;
        folder.children.push_back(std::move(item));
        item = std::move(folder);
    }
    item.children.push_back(std::move(*app));
    const std::string folder = item.id;
    changed();
    return folder;
}

void LaunchpadModel::removeFromFolder(const std::string &id)
{
    const std::string folder = folderOf(id);
    if (!m_searchKey.empty() || folder.empty())
        return;
    const int index = itemIndex(folder);
    const size_t count = m_items.size();
    std::optional<LaunchpadItem> app = takeApplication(id);
    const bool slotStays = m_items.size() == count;
    m_items.insert(m_items.begin() + index + (slotStays ? 1 : 0), std::move(*app));
    changed();
}

void LaunchpadModel::moveInFolder(const std::string &folder, int from, int to)
{
    const int index = itemIndex(folder);
    if (!m_searchKey.empty() || index < 0 || from == to)
        return;
    auto &children = m_items[size_t(index)].children;
    std::vector<int> visible;
    for (size_t i = 0; i < children.size(); ++i) {
        if (!hiddenByDock(children[i].id))
            visible.push_back(int(i));
    }
    if (from < 0 || to < 0 || size_t(from) >= visible.size() || size_t(to) >= visible.size())
        return;
    const int source = visible[size_t(from)];
    const int target = visible[size_t(to)];
    LaunchpadItem item = std::move(children[size_t(source)]);
    children.erase(children.begin() + source);
    children.insert(children.begin() + target, std::move(item));
    changed();
}

void LaunchpadModel::renameFolder(const std::string &folder, const std::string &name)
{
    const int index = itemIndex(folder);
    if (index < 0 || !m_items[size_t(index)].isFolder() || m_items[size_t(index)].name == name)
        return;
    m_items[size_t(index)].name = name;
    changed();
}

void LaunchpadModel::ungroupFolder(const std::string &folder)
{
    const int index = itemIndex(folder);
    if (!m_searchKey.empty() || index < 0 || !m_items[size_t(index)].isFolder())
        return;
    std::vector<LaunchpadItem> children = std::move(m_items[size_t(index)].children);
    m_items.erase(m_items.begin() + index);
    m_items.insert(m_items.begin() + index, std::make_move_iterator(children.begin()),
                   std::make_move_iterator(children.end()));
    changed();
}

void LaunchpadModel::sendToDesktop(const std::string &key)
{
    DesktopEntryPtr entry = m_applications.byId(key);
    if (!entry)
        entry = m_applications.byPath(key);
    if (!entry)
        return;
    // A link, not a copy: the file manager runs only launchers that resolve
    // into a menu directory.
    fileThread().post([source = entry->path] {
        const std::string desktop = base::paths::userDirectory(base::paths::UserDirectory::Desktop);
        const std::string target = desktop + '/' + std::filesystem::path(source).filename().string();
        (void)symlink(source.c_str(), target.c_str());
    });
}

bool LaunchpadModel::launchRow(int row)
{
    if (row < 0 || row >= count())
        return false;
    return launch(rows()[size_t(row)].id);
}

bool LaunchpadModel::launch(const std::string &idOrPath)
{
    DesktopEntryPtr entry = m_applications.byId(idOrPath);
    if (!entry)
        entry = m_applications.byPath(idOrPath);
    if (!entry)
        return false;

    clearNewInstalled({entry->id});
    if (entry->bundle && entry->exec.empty()) {
        ApplicationLauncher::openInFileManager(entry->path);
        applicationLaunched();
        return true;
    }
    const std::vector<std::string> command = entry->command();
    if (command.empty())
        return false;
    m_launcher.launchCommand(command, entry->workingDirectory, entry->id);
    applicationLaunched();
    return true;
}

void LaunchpadModel::onApplicationsChanged()
{
    if (!reconcile())
        return;
    updateRows();
    delaySave();
}

bool LaunchpadModel::reconcile()
{
    if (!m_loaded || m_applications.isLoading())
        return false;

    const std::vector<DesktopEntryPtr> &available = m_applications.applications();
    std::map<std::string, DesktopEntryPtr> byId;
    std::map<std::string, DesktopEntryPtr> byPath;
    for (const DesktopEntryPtr &entry : available) {
        byId.emplace(entry->id, entry);
        byPath.emplace(absolutePath(entry->path), entry);
    }

    std::vector<LaunchpadItem> updated;
    std::set<std::string> seen;
    const auto find = [&byId, &byPath](const std::string &id) -> DesktopEntryPtr {
        if (const auto it = byId.find(id); it != byId.end())
            return it->second;
        if (const auto path = byPath.find(absolutePath(id)); path != byPath.end())
            return path->second;
        return nullptr;
    };
    const auto refresh = [&find, &seen](LaunchpadItem *item) {
        const DesktopEntryPtr entry = find(item->id);
        if (!entry || entry->terminal || seen.count(entry->id))
            return false;
        updateItem(item, *entry);
        seen.insert(entry->id);
        return true;
    };
    const auto goneForNow = [&find](const LaunchpadItem &item) { return !item.name.empty() && !find(item.id); };
    std::set<std::string> absentIds;
    for (const Absent &record : m_absent)
        absentIds.insert(record.item.id);
    std::string previous;
    for (LaunchpadItem item : itemsWithAbsent()) {
        const std::string after = std::exchange(previous, item.id);
        if (absentIds.count(item.id))
            continue;
        if (!item.isFolder()) {
            if (refresh(&item))
                updated.push_back(item);
            else if (goneForNow(item))
                m_absent.push_back({item, {}, after});
            continue;
        }
        std::vector<LaunchpadItem> children;
        std::string previousChild;
        for (LaunchpadItem child : item.children) {
            const std::string childAfter = std::exchange(previousChild, child.id);
            if (absentIds.count(child.id))
                continue;
            if (refresh(&child))
                children.push_back(std::move(child));
            else if (goneForNow(child))
                m_absent.push_back({child, item.id, childAfter});
        }
        const bool waiting = std::any_of(m_absent.begin(), m_absent.end(),
                                         [&item](const Absent &record) { return record.folder == item.id; });
        if (children.empty()) {
            if (waiting) {
                item.children.clear();
                m_absent.push_back({item, {}, after});
            }
            continue;
        }
        if (children.size() == 1 && item.children.size() > 1 && !waiting) {
            updated.push_back(std::move(children.front()));
            continue;
        }
        item.children = std::move(children);
        updated.push_back(std::move(item));
    }

    std::vector<Absent> returning;
    std::vector<Absent> remaining;
    for (const Absent &record : m_absent) {
        const DesktopEntryPtr entry = record.item.isFolder() ? nullptr : find(record.item.id);
        if (!entry) {
            remaining.push_back(record);
            continue;
        }
        if (entry->terminal || seen.count(entry->id))
            continue;
        Absent back = record;
        updateItem(&back.item, *entry);
        seen.insert(entry->id);
        returning.push_back(std::move(back));
    }
    for (const Absent &record : returning) {
        const auto folderShown = std::any_of(updated.begin(), updated.end(),
                                             [&record](const LaunchpadItem &item) { return item.id == record.folder; });
        if (!record.folder.empty() && !folderShown) {
            const auto folder = std::find_if(remaining.begin(), remaining.end(), [&record](const Absent &other) {
                return other.folder.empty() && other.item.id == record.folder;
            });
            if (folder != remaining.end()) {
                placeAbsent(&updated, m_absent, *folder);
                remaining.erase(folder);
            }
        }
        if (!placeAbsent(&updated, m_absent, record))
            updated.push_back(record.item);
    }
    std::set<std::string> awaited;
    for (const Absent &record : remaining)
        awaited.insert(record.folder);
    std::erase_if(remaining,
                  [&awaited](const Absent &record) { return record.item.isFolder() && !awaited.count(record.item.id); });
    m_absent = std::move(remaining);

    for (LaunchpadItem &item : updated) {
        if (item.isFolder())
            item.newInstalled = std::any_of(item.children.begin(), item.children.end(),
                                            [](const LaunchpadItem &child) { return child.newInstalled; });
    }

    for (const DesktopEntryPtr &entry : available) {
        if (entry->terminal || seen.count(entry->id))
            continue;
        LaunchpadItem item;
        updateItem(&item, *entry);
        item.newInstalled = !m_firstLoad && !m_openedUnknownIds.erase(entry->id);
        updated.push_back(item);
        seen.insert(entry->id);
    }

    if (m_firstLoad) {
        const base::Locale &locale = base::Locale::system();
        std::sort(updated.begin(), updated.end(), [&locale](const LaunchpadItem &a, const LaunchpadItem &b) {
            return locale.compare(a.name, b.name) < 0;
        });
        m_firstLoad = false;
    }

    m_items = std::move(updated);
    return true;
}

LaunchpadPageModel::LaunchpadPageModel(LaunchpadModel &source)
    : m_source(source)
    , m_rows(*this, [](const std::string &id) { return id; })
{
    const auto resync = [this](int, int) { sync(); };
    m_subscriptions.push_back(m_source.rowsInserted.connect(resync));
    m_subscriptions.push_back(m_source.rowsRemoved.connect(resync));
    m_subscriptions.push_back(m_source.rowMoved.connect(resync));
    m_subscriptions.push_back(m_source.modelReset.connect([this] { this->sync(); }));
    m_subscriptions.push_back(m_source.dataChanged.connect([this](int first, int last) {
        for (int row = 0; row < count(); ++row) {
            const int source = sourceRow(row);
            if (source >= first && source <= last)
                dataChanged(row, row);
        }
    }));
    sync();
}

void LaunchpadPageModel::setStartIndex(int startIndex)
{
    if (startIndex == m_startIndex)
        return;
    m_startIndex = startIndex;
    sync();
}

void LaunchpadPageModel::setLimitCount(int limitCount)
{
    if (limitCount == m_limitCount)
        return;
    m_limitCount = limitCount;
    sync();
}

int LaunchpadPageModel::sourceRow(int row) const
{
    if (row < 0 || row >= count())
        return -1;
    const std::string &id = m_rows.rows()[size_t(row)];
    const auto &rows = m_source.rows();
    const int end = std::min(int(rows.size()), m_startIndex + m_limitCount);
    for (int source = std::max(0, m_startIndex); source < end; ++source) {
        if (rows[size_t(source)].id == id)
            return source;
    }
    return -1;
}

const LaunchpadItem *LaunchpadPageModel::item(int row) const
{
    const int source = sourceRow(row);
    return source < 0 ? nullptr : &m_source.rows()[size_t(source)];
}

void LaunchpadPageModel::sync()
{
    std::vector<std::string> ids;
    const auto &rows = m_source.rows();
    const int end = std::min(int(rows.size()), m_startIndex + m_limitCount);
    for (int source = std::max(0, m_startIndex); source < end; ++source)
        ids.push_back(rows[size_t(source)].id);
    m_rows.sync(ids);
}

} // namespace cutefish::shell
