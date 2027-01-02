// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_FOLDER_LISTING_H_
#define CUTEFISH_SHELL_DOCK_FOLDER_LISTING_H_

#include <cstdint>
#include <string>
#include <vector>

namespace cutefish::shell {

struct FolderEntry {
    std::string name;
    std::string path;
    std::string iconName;
    bool directory = false;
    // Whether the file itself can stand for its icon.
    bool image = false;
    // Seconds since the epoch; 0 when the file system does not say.
    double modified = 0;
    double created = 0;
    // When the entry last changed place or name.
    double added = 0;

    bool operator==(const FolderEntry &) const = default;
};

enum class FolderOrder {
    Name = 0,
    DateAdded,
    DateModified,
    DateCreated,
    Kind,
};

// The entries a folder shows, unsorted; hidden ones are left out. Touches the
// disk: call it on the file thread or a worker.
std::vector<FolderEntry> readFolder(const std::string &path);
// One file or folder by itself, as readFolder() describes it.
FolderEntry readEntry(const std::string &path);
// The file system a path is on; 0 when it cannot be read.
uint64_t deviceOf(const std::string &path);

// Dates sort the newest first.
void sortFolder(std::vector<FolderEntry> &entries, FolderOrder order);

// The icon of a directory: their own for the user's standard directories.
std::string folderIconName(const std::string &path);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_FOLDER_LISTING_H_
