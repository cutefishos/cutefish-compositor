// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_window.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

#include "base/dbus.h"
#include "base/i18n.h"
#include "base/process.h"
#include "base/thread_pool.h"
#include "base/url.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_icon.h"
#include "shell/dock/dock_presentation.h"
#include "shell/dock/dock_stack.h"
#include "shell/dock/folder_thumbnails.h"
#include "shell/shell_window.h"
#include "ui/drag.h"
#include "ui/menu.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace {

// A list shows this many entries of a folder; the rest are in the file manager.
constexpr size_t kListLimit = 60;
constexpr double kListWidth = 320;

// What a list's menus share: the folders being read for the submenus that are
// opening.
struct ListState {
    std::vector<base::Job> jobs;
};

void fillList(const std::shared_ptr<ListState> &state, ui::Menu &menu, const std::string &folder,
              const std::vector<FolderEntry> &entries);
void addFolderChoices(ui::Menu &menu, DockFolders &folders, const DockFolder &folder);

void addSubfolder(const std::shared_ptr<ListState> &state, ui::Menu &menu, const FolderEntry &entry)
{
    ui::Menu *submenu = menu.addSubmenu(entry.name);
    const size_t loading = submenu->addItem(tr("Loading…"), nullptr);
    submenu->setItemEnabled(loading, false);
    // Read once, when the submenu first opens.
    auto read = std::make_shared<bool>(false);
    std::weak_ptr<ListState> weak = state;
    submenu->onAboutToShow = [weak, submenu, read, path = entry.path] {
        const std::shared_ptr<ListState> state = weak.lock();
        if (!state || std::exchange(*read, true))
            return;
        state->jobs.push_back(base::runInThread(
                [path] {
                    std::vector<FolderEntry> entries = readFolder(path);
                    sortFolder(entries, FolderOrder::Name);
                    return entries;
                },
                [weak, submenu, path](std::vector<FolderEntry> entries) {
                    const std::shared_ptr<ListState> state = weak.lock();
                    if (!state)
                        return;
                    submenu->clear();
                    resolveFolderIcons(entries);
                    fillList(state, *submenu, path, entries);
                    if (submenu->isOpen())
                        submenu->itemsChanged();
                }));
    };
}

void fillList(const std::shared_ptr<ListState> &state, ui::Menu &menu, const std::string &folder,
              const std::vector<FolderEntry> &entries)
{
    const size_t shown = std::min(entries.size(), kListLimit);
    for (size_t i = 0; i < shown; ++i) {
        const FolderEntry &entry = entries[i];
        if (entry.directory) {
            addSubfolder(state, menu, entry);
            continue;
        }
        const size_t index = menu.addItem(entry.name, [path = entry.path] { DockFolders::open(path, false); });
        menu.setItemIcon(index, entry.iconName);
        menu.setItemMaximumWidth(index, kListWidth);
    }
    if (entries.empty()) {
        const size_t index = menu.addItem(tr("No Items"), nullptr);
        menu.setItemEnabled(index, false);
    }
    menu.addSeparator();
    const std::string more = entries.size() > shown
            ? i18n::format(tr("{count} More in Files"), {{"count", std::to_string(entries.size() - shown)}})
            : std::string(tr("Open in Files"));
    menu.addItem(more, [folder] { DockFolders::open(folder, true); });
}

} // namespace

// What stands for it in the dock: a file itself, or a folder's first entries.
static std::vector<FolderEntry> pileOf(const DockFolder &folder)
{
    constexpr size_t kPiled = 3;
    if (folder.file)
        return {folder.self};
    if (folder.display != DockFolder::Display::Stack)
        return {};
    return {folder.entries.begin(), folder.entries.begin() + long(std::min(folder.entries.size(), kPiled))};
}

void DockWindow::showPiles()
{
    const DockFolders &folders = m_dock->folders();
    for (int row = 0; row < folders.count(); ++row) {
        const DockFolder &folder = folders.at(row);
        DockIcon *icon = folderIcon(folder.path);
        if (!icon)
            continue;
        std::vector<DockIcon::StackLayer> pile;
        for (const FolderEntry &entry : pileOf(folder)) {
            std::shared_ptr<const ui::Image> picture = m_thumbnails->find(entry.path, entry.modified);
            // Only a picture stands in for a file's own icon.
            if (picture || !folder.file)
                pile.push_back({entry.iconName, std::move(picture)});
        }
        icon->setStack(std::move(pile));
    }
}

void DockWindow::rebuildFolders()
{
    const DockFolders &folders = m_dock->folders();
    if (!m_thumbnails) {
        m_thumbnails = std::make_unique<FolderThumbnails>();
        m_thumbnailsChanged = m_thumbnails->changed.connect([this] {
            // The piles last: what was looked up last is kept longest.
            if (m_stack)
                m_stack->picturesChanged();
            showPiles();
        });
    }
    std::vector<std::string> keys;
    std::map<std::string, DockIcon *> icons;
    std::vector<FolderEntry> piled;
    for (int row = 0; row < folders.count(); ++row) {
        const DockFolder &folder = folders.at(row);
        keys.push_back(folder.path);
        DockIcon *icon = folderIcon(folder.path);
        if (!icon) {
            icon = m_panel->addChild<DockIcon>(this, DockIcon::Kind::Folder);
            icon->setKey(folder.path);
            icon->setDraggable(true);
        }
        icon->setIcon(folder.iconName);
        icon->setToolTip(folder.name);
        const std::vector<FolderEntry> shown = pileOf(folder);
        piled.insert(piled.end(), shown.begin(), shown.end());
        icons[folder.path] = icon;
    }
    for (const auto &[path, icon] : m_folderIcons) {
        if (!icons.contains(path))
            icons[path] = icon;
    }
    m_folderIcons = std::move(icons);
    m_folders->setKeys(keys);
    if (m_thumbnails->setSources({keys.begin(), keys.end()}))
        m_shell->releaseFreedMemorySoon();
    showPiles();
    // An open stack's own request stays ahead of the piles'.
    if (!m_stack || !m_stack->window())
        m_thumbnails->request(piled);

    if (m_stack && m_stack->isOpen()) {
        if (const DockFolder *folder = folders.find(m_stack->path()))
            m_stack->update(*folder);
        else
            m_stack->close(false);
    }
}

void DockWindow::folderClicked(DockIcon *icon)
{
    const DockFolder *folder = m_dock->folders().find(icon->key());
    if (!folder || folder->missing)
        return;
    callLaunchpad(m_shell->bus(), "hide");
    // The press that sent a folder's entries away is not one to bring them back.
    if (m_stack && m_stack->wasJustDismissed(folder->path))
        return;
    if (folder->file) {
        DockFolders::open(folder->path, false);
        return;
    }
    if (!folder->listed) {
        DockFolders::open(folder->path, true);
        return;
    }
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    if (DockFolders::shownView(*folder, bottom) == DockFolder::View::List)
        popupFolderList(icon);
    else
        openStack(icon);
}

void DockWindow::openStack(DockIcon *icon)
{
    const DockFolder *folder = m_dock->folders().find(icon->key());
    if (!folder)
        return;
    hideTooltip();
    if (!m_stack) {
        m_stack = std::make_unique<DockStack>(this, m_shell, m_thumbnails.get());
        m_stack->onClosed = [this](const std::string &path) {
            m_magnifier.setHeld(false);
            resumeMagnification(true);
            if (DockIcon *owner = folderIcon(path))
                owner->setStackOpen(false);
            updateInputRegion();
        };
    }
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const ui::RectF slot = icon->geometry();
    const ui::RectF rect = icon->magnifiedIconRect();
    DockStack::Anchor anchor;
    anchor.icon = {slot.x + rect.x, slot.y + rect.y, rect.width, rect.height};
    anchor.farSide = farSide(icon);
    m_magnifier.setHeld(true);
    m_stack->open(*folder, DockFolders::shownView(*folder, bottom), anchor);
    icon->setStackOpen(m_stack->isOpen());
    if (!m_stack->isOpen()) {
        m_magnifier.setHeld(false);
        resumeMagnification(true);
    }
    updateInputRegion();
}

void DockWindow::popupFolderList(DockIcon *icon)
{
    const DockFolder *folder = m_dock->folders().find(icon->key());
    if (!folder)
        return;
    auto menu = std::make_unique<ui::Menu>();
    auto state = std::make_shared<ListState>();
    fillList(state, *menu, folder->path, folder->entries);
    addFolderChoices(*menu->addSubmenu(tr("Options")), m_dock->folders(), *folder);
    // The menu's closures keep what its submenus read with.
    menu->onAboutToShow = [state] {};
    popupMenu(icon, std::move(menu));
}

namespace {

void addHeading(ui::Menu &menu, const char *text)
{
    menu.setItemEnabled(menu.addItem(tr(text), nullptr), false);
}

// How a folder is sorted, shown and opened, each under its heading.
void addFolderChoices(ui::Menu &menu, DockFolders &folders, const DockFolder &folder)
{
    const std::string path = folder.path;
    addHeading(menu, i18n::trNoop("Sort By"));
    static constexpr std::pair<FolderOrder, const char *> kOrders[] = {
            {FolderOrder::Name, i18n::trNoop("Name")},
            {FolderOrder::DateAdded, i18n::trNoop("Date Added")},
            {FolderOrder::DateModified, i18n::trNoop("Date Modified")},
            {FolderOrder::DateCreated, i18n::trNoop("Date Created")},
            {FolderOrder::Kind, i18n::trNoop("Kind")},
    };
    for (const auto &[value, name] : kOrders) {
        const size_t index = menu.addItem(tr(name), [&folders, path, value] { folders.setOrder(path, value); });
        menu.setItemChecked(index, folder.order == value);
    }

    menu.addSeparator();
    addHeading(menu, i18n::trNoop("Display As"));
    static constexpr std::pair<DockFolder::Display, const char *> kDisplays[] = {
            {DockFolder::Display::Folder, i18n::trNoop("Folder")},
            {DockFolder::Display::Stack, i18n::trNoop("Stack")},
    };
    for (const auto &[value, name] : kDisplays) {
        const size_t index = menu.addItem(tr(name), [&folders, path, value] { folders.setDisplay(path, value); });
        menu.setItemChecked(index, folder.display == value);
    }

    menu.addSeparator();
    addHeading(menu, i18n::trNoop("View Content As"));
    static constexpr std::pair<DockFolder::View, const char *> kViews[] = {
            {DockFolder::View::Fan, i18n::trNoop("Fan")},
            {DockFolder::View::Grid, i18n::trNoop("Grid")},
            {DockFolder::View::List, i18n::trNoop("List")},
            {DockFolder::View::Automatic, i18n::trNoop("Automatic")},
    };
    for (const auto &[value, name] : kViews) {
        const size_t index = menu.addItem(tr(name), [&folders, path, value] { folders.setView(path, value); });
        menu.setItemChecked(index, folder.view == value);
    }
}

} // namespace

void DockWindow::addFolderMenu(ui::Menu &menu, const std::string &path)
{
    DockFolders &folders = m_dock->folders();
    const DockFolder *folder = folders.find(path);
    if (!folder)
        return;
    const bool file = folder->file;
    if (!file) {
        addFolderChoices(menu, folders, *folder);
        menu.addSeparator();
    }
    ui::Menu *options = menu.addSubmenu(tr("Options"));
    options->addItem(tr("Remove from Dock"), [&folders, path] { folders.remove(path); });
    const size_t shown = options->addItem(tr("Show in Files"), [this, path] { showInFiles(path); });
    options->setItemEnabled(shown, !folder->missing);
    const size_t open = menu.addItem(i18n::format(tr("Open “{name}”"), {{"name", folder->name}}),
                                     [path, file] { DockFolders::open(path, !file); });
    menu.setItemEnabled(open, !folder->missing);
}

void DockWindow::showInFiles(const std::string &path)
{
    if (!m_shell->bus())
        return;
    const base::dbus::Proxy fileManager(m_shell->bus(), "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
                                        "org.freedesktop.FileManager1");
    m_calls.track([&](std::function<void()> finished) {
        return fileManager.callAsync(
                "ShowItems",
                [path, finished](const base::dbus::Reply &reply) {
                    // Without a file manager to ask, open the folder it is in.
                    if (reply.isError())
                        base::Process::startDetached("xdg-open", {std::filesystem::path(path).parent_path().string()});
                    finished();
                },
                std::vector<std::string> {base::url::fromLocalFile(path)}, std::string());
    });
}

bool DockWindow::dropsFolders() const
{
    return m_drop.folder || (m_drop.files && m_drop.fileTypes && m_drop.keepable);
}

namespace {

// Where the folders' slots start with one held open, and how many there are
// then. The same whether the slot is open yet or not, so opening it moves no
// boundary under the pointer.
struct FolderSlots {
    double start = 0;
    int count = 0;
};

} // namespace

static FolderSlots folderSlots(double settledStart, double pitch, const DockPresentation &folders, int rows)
{
    const bool open = folders.placeholder() >= 0;
    const int own = folders.removedRow() >= 0 ? 1 : 0;
    return {settledStart - (open ? 0 : pitch / 2), rows - own + 1};
}

bool DockWindow::inFolderArea(const ui::PointF &position) const
{
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const double along = bottom ? position.x : position.y;
    const double pitch = m_metrics.pitch();
    const double settled = std::floor((m_surfaceLength - m_restingLength) / 2) + m_metrics.lengthPadding
            + m_applications->targetLength() + m_applications->targetTrailingExtent() - m_metrics.iconGap / 2.0;
    const FolderSlots slots = folderSlots(settled, pitch, *m_folders, m_dock->folders().count());
    // A closed slot's far half lies over the next icon, which keeps most of itself.
    const double end = slots.start + slots.count * pitch - (m_folders->placeholder() >= 0 ? 0 : pitch / 4);
    // Files held over an application are that application's until a slot is open.
    if (m_folders->placeholder() < 0 && !m_drop.folder) {
        const DockIcon *under = iconAt(position);
        if (under && under->kind() == DockIcon::Kind::Application)
            return false;
    }
    return along >= slots.start - m_metrics.sectionExtent() && along < end;
}

// Whether files are held over the middle of a folder, to go into it; near its
// edges they are kept in the dock beside it. Where the folders rest decides,
// so a slot opening for the files moves no boundary under them.
bool DockWindow::ontoFolder(const ui::PointF &position) const
{
    if (m_drop.folder)
        return false;
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const double pitch = m_metrics.pitch();
    const double settled = std::floor((m_surfaceLength - m_restingLength) / 2) + m_metrics.lengthPadding
            + m_applications->targetLength() + m_applications->targetTrailingExtent() - m_metrics.iconGap / 2.0;
    const double slots = ((bottom ? position.x : position.y) - settled) / pitch;
    const int row = int(std::floor(slots));
    const double within = slots - row;
    const DockFolders &folders = m_dock->folders();
    return row >= 0 && row < folders.count() && within > 0.25 && within < 0.75
            && folders.takesFiles(folders.at(row).path);
}

uint32_t DockWindow::folderDropAction(const DockIcon *icon) const
{
    const DockFolder *folder = m_dock->folders().find(icon->key());
    // Near its edges they were meant for the dock, even when it has no room for them.
    if (!folder || !m_drop.offer || !m_dock->folders().takesFiles(icon->key()) || !ontoFolder(m_drop.position)
        || !m_drop.fileTypes || DockFolders::takenBy(folder->path, m_drop.loose).empty())
        return ui::NoAction;
    // As the file manager does: moved on one file system, copied from another.
    const uint32_t allowed = m_drop.offer->sourceActions();
    const bool copies = allowed & ui::CopyAction;
    if ((allowed & ui::MoveAction) && (!copies || (m_drop.device != 0 && m_drop.device == folder->device)))
        return ui::MoveAction;
    return copies ? ui::CopyAction : ui::NoAction;
}

void DockWindow::updateFolderDrop(const ui::PointF &position)
{
    if (!dropsFolders() || !inFolderArea(position) || ontoFolder(position)) {
        if (m_drop.inFolderArea)
            leaveFolderArea();
        return;
    }
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const double along = bottom ? position.x : position.y;
    if (!m_drop.inFolderArea) {
        m_drop.inFolderArea = true;
        m_drop.hasFolderPosition = false;
        if (!m_drop.folder)
            m_folders->beginDrag(-1, false);
    }
    // Layout animation must not change the slot under a stationary pointer.
    const double last = bottom ? m_drop.folderPosition.x : m_drop.folderPosition.y;
    if (m_drop.hasFolderPosition && std::abs(along - last) < 0.5)
        return;
    m_drop.folderPosition = position;
    m_drop.hasFolderPosition = true;

    const double pitch = m_metrics.pitch();
    const double settled = std::floor((m_surfaceLength - m_restingLength) / 2) + m_metrics.lengthPadding
            + m_applications->targetLength() + m_applications->targetTrailingExtent() - m_metrics.iconGap / 2.0;
    const FolderSlots slots = folderSlots(settled, pitch, *m_folders, m_dock->folders().count());
    m_drop.folderSlot = std::clamp(int(std::floor((along - slots.start) / pitch)), 0, slots.count - 1);
    m_folders->setDropSlot(m_drop.folderSlot, true);
    if (!m_drop.folder && !m_drop.folderGap) {
        m_drop.folderGap = true;
        resize(true);
    }
}

void DockWindow::leaveFolderArea()
{
    if (!m_drop.inFolderArea && !m_drop.folderGap)
        return;
    m_drop.inFolderArea = false;
    m_drop.folderSlot = -1;
    m_drop.hasFolderPosition = false;
    if (m_drop.folder)
        m_folders->setDropSlot(-1, true);
    else
        m_folders->endDrag();
    if (std::exchange(m_drop.folderGap, false)) {
        resize(true);
        announceGeometry();
    }
}

uint32_t DockWindow::dropFolders()
{
    DockFolders &folders = m_dock->folders();
    uint32_t action = ui::NoAction;
    if (m_drop.folder && m_drag) {
        // The row counts the dragged folder still in its old place.
        const int row = m_folders->sourceRowForSlot(m_drop.folderSlot);
        const int from = folders.indexOf(m_drag->key);
        if (from >= 0)
            folders.move(from, row > from ? row - 1 : row);
        action = ui::MoveAction;
    } else {
        int row = m_drop.folderSlot;
        for (const std::string &path : m_drop.paths) {
            if (folders.add(path, row))
                ++row;
        }
        // The folders stay where they are: the dock only points at them.
        action = ui::CopyAction;
    }
    m_folders->endDrag();
    m_drop.inFolderArea = false;
    m_drop.folderSlot = -1;
    m_drop.hasFolderPosition = false;
    if (std::exchange(m_drop.folderGap, false)) {
        resize(true);
        announceGeometry();
    }
    return action;
}

} // namespace cutefish::shell
