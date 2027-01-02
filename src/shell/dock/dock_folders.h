// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_FOLDERS_H_
#define CUTEFISH_SHELL_DOCK_DOCK_FOLDERS_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/dbus.h"
#include "base/file_watcher.h"
#include "base/signal.h"
#include "base/thread_pool.h"
#include "base/timer.h"
#include "shell/common/list_model.h"
#include "shell/dock/folder_listing.h"

namespace cutefish::shell {

struct DockFolder {
    // What stands for the folder in the dock: its first entries piled up, or
    // the folder's own icon.
    enum class Display {
        Stack = 0,
        Folder,
    };

    // How a click shows the entries. Automatic fans a few out and puts many in
    // a grid.
    enum class View {
        Automatic = 0,
        Fan,
        Grid,
        List,
    };

    std::string path;
    std::string name;
    std::string iconName;
    Display display = Display::Stack;
    View view = View::Automatic;
    FolderOrder order = FolderOrder::Name;
    bool missing = false;
    // A file kept in the dock by itself: a click opens it.
    bool file = false;
    // The file itself, for one that is.
    FolderEntry self;
    // The file system it is on; 0 until it was read.
    uint64_t device = 0;
    // False until the folder was read once.
    bool listed = false;
    // In `order`.
    std::vector<FolderEntry> entries;
};

// Gives an entry whose icon the theme lacks the plain file's or folder's, as
// the file manager shows it. On the UI thread.
void resolveFolderIcons(std::vector<FolderEntry> &entries);

// The folders, and the files, kept in the dock, in order, under Dock/Folders in shell.conf
// with each one's options under Dock/FolderOptions. Folders are read on
// workers, since a slow mount must not hold the compositor.
class DockFolders : public ListModelSignals
{
public:
    // The most entries a fan shows before Automatic turns to the grid.
    static constexpr int kFanLimit = 10;
    // More leave the dock's icons too small to use.
    static constexpr int kMost = 20;

    explicit DockFolders(std::string settingsPath);
    ~DockFolders();

    DockFolders(const DockFolders &) = delete;
    DockFolders &operator=(const DockFolders &) = delete;

    bool isLoaded() const { return m_loaded; }

    int count() const { return int(m_slots.size()); }
    const DockFolder &at(int row) const { return m_slots[size_t(row)]->folder; }
    // -1 for none.
    int indexOf(const std::string &path) const;
    const DockFolder *find(const std::string &path) const;
    // Whether files can be put into what is kept at `path`.
    bool takesFiles(const std::string &path) const;

    // Whether all of these can be kept too: none is yet and there is room.
    bool canAdd(const std::vector<std::string> &paths) const;
    // At `row`, or last for -1. False for a folder already there and once the
    // dock holds the most.
    bool add(const std::string &path, int row = -1);
    void remove(const std::string &path);
    void move(int from, int to);

    void setDisplay(const std::string &path, DockFolder::Display display);
    void setView(const std::string &path, DockFolder::View view);
    void setOrder(const std::string &path, FolderOrder order);

    // The view a click opens: Automatic resolved, and the fan only along the
    // bottom edge.
    static DockFolder::View shownView(const DockFolder &folder, bool bottom);

    static void open(const std::string &path, bool directory);
    // Those of `paths` that can go into the folder: not itself or a folder
    // around it, nor what is in it already.
    static std::vector<std::string> takenBy(const std::string &folder, const std::vector<std::string> &paths);
    // Into the folder, as dropping them on its icon does.
    static void bringInto(const std::string &folder, const std::vector<std::string> &paths, bool move,
                          base::dbus::Connection *bus = base::dbus::Connection::session());

    static std::string encodeOptions(const DockFolder &folder);
    static void decodeOptions(const std::string &options, DockFolder &folder);

    base::Signal<> loaded;
    // A folder that was already read got an entry more.
    base::Signal<const std::string &> entryAdded;

private:
    struct Slot {
        DockFolder folder;
        base::FileWatch contents;
        base::FileWatch presence;
        base::Job job;
        base::Timer debounce;
        bool pending = false;
    };
    struct Saved {
        std::vector<std::string> paths;
        std::vector<std::string> options;
    };
    struct Listing {
        bool exists = false;
        bool file = false;
        uint64_t device = 0;
        FolderEntry self;
        FolderOrder order = FolderOrder::Name;
        std::vector<FolderEntry> entries;
    };

    Slot *slot(const std::string &path) const;
    std::unique_ptr<Slot> makeSlot(const std::string &path);
    void watch(Slot *slot, bool contents);
    void schedule(Slot *slot);
    void refresh(Slot *slot);
    void listed(const std::string &path, Listing listing);
    void changed(const std::string &path);
    void save();

    std::string m_settingsPath;
    std::vector<std::unique_ptr<Slot>> m_slots;
    bool m_loaded = false;
    base::Job m_load;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_FOLDERS_H_
