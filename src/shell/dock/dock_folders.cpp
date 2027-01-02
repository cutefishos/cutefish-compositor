// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_folders.h"

#include <algorithm>
#include <filesystem>
#include <set>

#include "base/paths.h"
#include "base/process.h"
#include "base/settings.h"
#include "base/strings.h"
#include "base/url.h"
#include "shell/common/app_launcher.h"
#include "shell/common/file_thread.h"
#include "ui/icon.h"

namespace cutefish::shell {

namespace {

constexpr const char *kFoldersKey = "Dock/Folders";
constexpr const char *kOptionsKey = "Dock/FolderOptions";
constexpr std::chrono::milliseconds kDebounce {200};
// The file operations service's codes, the last for keeping both of two
// entries with one name.
constexpr int32_t kCopyOperation = 0;
constexpr int32_t kMoveOperation = 1;
constexpr int32_t kKeepBoth = 2;

constexpr const char *kDisplays[] = {"stack", "folder"};
constexpr const char *kViews[] = {"automatic", "fan", "grid", "list"};
constexpr const char *kOrders[] = {"name", "added", "modified", "created", "kind"};

template<size_t N>
int indexIn(const char *const (&names)[N], const std::string &name)
{
    for (size_t i = 0; i < N; ++i) {
        if (name == names[i])
            return int(i);
    }
    return 0;
}

std::string cleaned(std::string path)
{
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}

} // namespace

void resolveFolderIcons(std::vector<FolderEntry> &entries)
{
    constexpr int kSize = 64;
    for (FolderEntry &entry : entries) {
        if (entry.iconName.empty() || ui::themeIconPath(entry.iconName, kSize).empty())
            entry.iconName = entry.directory ? "folder" : "unknown";
    }
}

std::string DockFolders::encodeOptions(const DockFolder &folder)
{
    return std::string(kDisplays[size_t(folder.display)]) + ":" + kViews[size_t(folder.view)] + ":"
            + kOrders[size_t(folder.order)];
}

void DockFolders::decodeOptions(const std::string &options, DockFolder &folder)
{
    const std::vector<std::string> fields = base::strings::split(options, ':');
    if (fields.size() > 0)
        folder.display = DockFolder::Display(indexIn(kDisplays, fields[0]));
    if (fields.size() > 1)
        folder.view = DockFolder::View(indexIn(kViews, fields[1]));
    if (fields.size() > 2)
        folder.order = FolderOrder(indexIn(kOrders, fields[2]));
}

DockFolders::DockFolders(std::string settingsPath)
    : m_settingsPath(std::move(settingsPath))
{
    m_load = runOnFileThread(
            [path = m_settingsPath] {
                const base::Settings settings(path);
                Saved saved;
                if (settings.contains(kFoldersKey)) {
                    saved.paths = settings.stringListValue(kFoldersKey);
                    saved.options = settings.stringListValue(kOptionsKey);
                    return saved;
                }
                // Without a list yet, the dock starts with the downloads.
                const std::string downloads = base::paths::userDirectory(base::paths::UserDirectory::Downloads);
                std::error_code error;
                if (std::filesystem::is_directory(downloads, error))
                    saved.paths.push_back(downloads);
                return saved;
            },
            [this](Saved saved) {
                for (size_t i = 0; i < saved.paths.size(); ++i) {
                    const std::string path = cleaned(saved.paths[i]);
                    if (path.empty() || indexOf(path) >= 0)
                        continue;
                    std::unique_ptr<Slot> slot = makeSlot(path);
                    if (i < saved.options.size())
                        decodeOptions(saved.options[i], slot->folder);
                    m_slots.push_back(std::move(slot));
                }
                m_loaded = true;
                for (const std::unique_ptr<Slot> &slot : m_slots)
                    refresh(slot.get());
                modelReset();
                loaded();
            });
}

DockFolders::~DockFolders() = default;

int DockFolders::indexOf(const std::string &path) const
{
    for (size_t i = 0; i < m_slots.size(); ++i) {
        if (m_slots[i]->folder.path == path)
            return int(i);
    }
    return -1;
}

const DockFolder *DockFolders::find(const std::string &path) const
{
    const Slot *found = slot(path);
    return found ? &found->folder : nullptr;
}

bool DockFolders::takesFiles(const std::string &path) const
{
    const DockFolder *folder = find(path);
    return folder && !folder->file && !folder->missing;
}

DockFolders::Slot *DockFolders::slot(const std::string &path) const
{
    const int row = indexOf(path);
    return row >= 0 ? m_slots[size_t(row)].get() : nullptr;
}

std::unique_ptr<DockFolders::Slot> DockFolders::makeSlot(const std::string &path)
{
    auto slot = std::make_unique<Slot>();
    slot->folder.path = path;
    slot->folder.name = std::filesystem::path(path).filename().string();
    if (slot->folder.name.empty())
        slot->folder.name = path;
    slot->folder.iconName = folderIconName(path);
    slot->debounce.setSingleShot(true);
    slot->debounce.onTimeout = [this, path] {
        if (Slot *found = this->slot(path))
            refresh(found);
    };
    return slot;
}

void DockFolders::watch(Slot *slot, bool contents)
{
    const std::string path = slot->folder.path;
    if (contents && !slot->contents.isActive()) {
        slot->contents = base::FileWatch::directory(
                path,
                [this, path](const std::string &name) {
                    if (!name.empty() && name.front() == '.')
                        return;
                    if (Slot *found = this->slot(path))
                        schedule(found);
                },
                [this, path] {
                    if (Slot *found = this->slot(path))
                        schedule(found);
                });
    }
    if (!slot->presence.isActive()) {
        slot->presence = base::FileWatch::file(path, [this, path] {
            if (Slot *found = this->slot(path))
                schedule(found);
        });
    }
}

void DockFolders::schedule(Slot *slot)
{
    if (!slot->debounce.isActive())
        slot->debounce.start(kDebounce);
}

void DockFolders::refresh(Slot *slot)
{
    if (slot->job.isPending()) {
        slot->pending = true;
        return;
    }
    const std::string path = slot->folder.path;
    slot->job = base::runInThread(
            [path, order = slot->folder.order] {
                Listing listing;
                listing.order = order;
                std::error_code error;
                listing.exists = std::filesystem::exists(path, error);
                listing.file = listing.exists && !std::filesystem::is_directory(path, error);
                listing.device = deviceOf(path);
                if (listing.file) {
                    listing.self = readEntry(path);
                } else if (listing.exists) {
                    listing.entries = readFolder(path);
                    sortFolder(listing.entries, order);
                }
                return listing;
            },
            [this, path](Listing listing) { listed(path, std::move(listing)); });
}

void DockFolders::listed(const std::string &path, Listing listing)
{
    Slot *slot = this->slot(path);
    if (!slot)
        return;
    DockFolder &folder = slot->folder;
    // A folder that went away is watched again once it is back.
    if (!listing.exists || listing.file)
        slot->contents.reset();
    watch(slot, !listing.file);

    if (listing.order != folder.order)
        sortFolder(listing.entries, folder.order);
    resolveFolderIcons(listing.entries);
    if (listing.file) {
        std::vector<FolderEntry> self {std::move(listing.self)};
        resolveFolderIcons(self);
        listing.self = std::move(self.front());
    }
    bool added = false;
    if (folder.listed && listing.entries.size() > folder.entries.size()) {
        std::set<std::string> known;
        for (const FolderEntry &entry : folder.entries)
            known.insert(entry.name);
        added = std::any_of(listing.entries.begin(), listing.entries.end(),
                            [&known](const FolderEntry &entry) { return !known.contains(entry.name); });
    }
    const bool differs = !folder.listed || folder.missing == listing.exists || folder.entries != listing.entries
            || folder.file != listing.file || folder.self != listing.self;
    // A file that went away keeps the look it had.
    if (listing.file || listing.exists) {
        folder.file = listing.file;
        folder.iconName = listing.file ? listing.self.iconName : folderIconName(path);
        folder.self = std::move(listing.self);
    }
    folder.listed = true;
    folder.device = listing.device;
    folder.missing = !listing.exists;
    folder.entries = std::move(listing.entries);
    if (std::exchange(slot->pending, false))
        refresh(slot);
    if (differs)
        changed(path);
    if (added)
        entryAdded(path);
}

void DockFolders::changed(const std::string &path)
{
    const int row = indexOf(path);
    if (row >= 0)
        dataChanged(row, row);
}

bool DockFolders::canAdd(const std::vector<std::string> &paths) const
{
    return !paths.empty() && m_slots.size() + paths.size() <= size_t(kMost)
            && std::none_of(paths.begin(), paths.end(),
                            [this](const std::string &path) { return indexOf(cleaned(path)) >= 0; });
}

bool DockFolders::add(const std::string &path, int row)
{
    const std::string folder = cleaned(path);
    if (folder.empty() || count() >= kMost || indexOf(folder) >= 0)
        return false;
    const int at = row < 0 ? count() : std::min(row, count());
    m_slots.insert(m_slots.begin() + at, makeSlot(folder));
    refresh(m_slots[size_t(at)].get());
    save();
    rowsInserted(at, 1);
    return true;
}

void DockFolders::remove(const std::string &path)
{
    const int row = indexOf(path);
    if (row < 0)
        return;
    m_slots.erase(m_slots.begin() + row);
    save();
    rowsRemoved(row, 1);
}

void DockFolders::move(int from, int to)
{
    if (from < 0 || from >= count() || to < 0 || to >= count() || from == to)
        return;
    std::unique_ptr<Slot> moved = std::move(m_slots[size_t(from)]);
    m_slots.erase(m_slots.begin() + from);
    m_slots.insert(m_slots.begin() + to, std::move(moved));
    save();
    rowMoved(from, to);
}

void DockFolders::setDisplay(const std::string &path, DockFolder::Display display)
{
    Slot *slot = this->slot(path);
    if (!slot || slot->folder.display == display)
        return;
    slot->folder.display = display;
    save();
    changed(path);
}

void DockFolders::setView(const std::string &path, DockFolder::View view)
{
    Slot *slot = this->slot(path);
    if (!slot || slot->folder.view == view)
        return;
    slot->folder.view = view;
    save();
    changed(path);
}

void DockFolders::setOrder(const std::string &path, FolderOrder order)
{
    Slot *slot = this->slot(path);
    if (!slot || slot->folder.order == order)
        return;
    slot->folder.order = order;
    sortFolder(slot->folder.entries, order);
    save();
    changed(path);
}

DockFolder::View DockFolders::shownView(const DockFolder &folder, bool bottom)
{
    DockFolder::View view = folder.view;
    if (view == DockFolder::View::Automatic)
        view = int(folder.entries.size()) <= kFanLimit ? DockFolder::View::Fan : DockFolder::View::Grid;
    if (view == DockFolder::View::Fan && (!bottom || folder.entries.empty()))
        view = DockFolder::View::Grid;
    return view;
}

void DockFolders::open(const std::string &path, bool directory)
{
    if (directory)
        ApplicationLauncher::openInFileManager(path);
    else
        base::Process::startDetached("xdg-open", {path});
}

std::vector<std::string> DockFolders::takenBy(const std::string &folder, const std::vector<std::string> &paths)
{
    std::vector<std::string> taken;
    for (const std::string &path : paths) {
        const std::string source = cleaned(path);
        if (source == folder || folder.starts_with(source + '/')
            || std::filesystem::path(source).parent_path() == folder)
            continue;
        taken.push_back(source);
    }
    return taken;
}

void DockFolders::bringInto(const std::string &folder, const std::vector<std::string> &paths, bool move,
                            base::dbus::Connection *bus)
{
    std::vector<std::string> sources;
    for (const std::string &path : takenBy(folder, paths))
        sources.push_back(base::url::fromLocalFile(path));
    if (!bus || sources.empty())
        return;
    base::dbus::Message message =
            bus->newMethodCall("org.cutefish.FileOperations", "/org/cutefish/FileOperations",
                               "org.cutefish.FileOperations.Manager1", "Submit");
    message.append(move ? kMoveOperation : kCopyOperation, sources, base::url::fromLocalFile(folder), kKeepBoth);
    bus->send(message);
}

void DockFolders::save()
{
    std::vector<std::string> paths;
    std::vector<std::string> options;
    for (const std::unique_ptr<Slot> &slot : m_slots) {
        paths.push_back(slot->folder.path);
        options.push_back(encodeOptions(slot->folder));
    }
    writeSettings(m_settingsPath, [paths, options](base::Settings &settings) {
        settings.setValue(kFoldersKey, paths);
        settings.setValue(kOptionsKey, options);
    });
}

} // namespace cutefish::shell
