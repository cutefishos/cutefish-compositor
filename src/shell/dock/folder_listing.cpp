// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/folder_listing.h"

#include <algorithm>
#include <filesystem>

#include <fcntl.h>
#include <sys/stat.h>

#include "base/collator.h"
#include "base/paths.h"
#include "shell/common/mime_icons.h"

namespace cutefish::shell {

namespace {

double seconds(const struct statx_timestamp &time)
{
    return double(time.tv_sec) + double(time.tv_nsec) / 1e9;
}

std::string withoutTrailingSlash(std::string path)
{
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}

} // namespace

std::string folderIconName(const std::string &path)
{
    using base::paths::UserDirectory;
    static constexpr std::pair<UserDirectory, const char *> kStandard[] = {
            {UserDirectory::Desktop, "folder-desktop"},     {UserDirectory::Documents, "folder-documents"},
            {UserDirectory::Downloads, "folder-download"},  {UserDirectory::Music, "folder-music"},
            {UserDirectory::Pictures, "folder-pictures"},   {UserDirectory::PublicShare, "folder-publicshare"},
            {UserDirectory::Templates, "folder-templates"}, {UserDirectory::Videos, "folder-videos"},
    };
    const std::string folder = withoutTrailingSlash(path);
    if (folder == withoutTrailingSlash(base::paths::home()))
        return "folder-home";
    for (const auto &[directory, icon] : kStandard) {
        if (folder == withoutTrailingSlash(base::paths::userDirectory(directory)))
            return icon;
    }
    return "folder";
}

std::vector<FolderEntry> readFolder(const std::string &path)
{
    std::vector<FolderEntry> entries;
    std::error_code error;
    for (std::filesystem::directory_iterator it(path, std::filesystem::directory_options::skip_permission_denied,
                                                error);
         !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
        const std::string name = it->path().filename().string();
        if (name.empty() || name.front() == '.')
            continue;
        entries.push_back(readEntry(it->path().string()));
    }
    return entries;
}

FolderEntry readEntry(const std::string &path)
{
    FolderEntry entry;
    entry.name = std::filesystem::path(path).filename().string();
    entry.path = path;
    std::error_code ignored;
    entry.directory = std::filesystem::is_directory(path, ignored);
    struct statx status {};
    if (statx(AT_FDCWD, entry.path.c_str(), 0, STATX_MTIME | STATX_CTIME | STATX_BTIME, &status) == 0) {
        if (status.stx_mask & STATX_MTIME)
            entry.modified = seconds(status.stx_mtime);
        if (status.stx_mask & STATX_CTIME)
            entry.added = seconds(status.stx_ctime);
        entry.created = (status.stx_mask & STATX_BTIME) ? seconds(status.stx_btime) : entry.modified;
    }
    entry.iconName = entry.directory ? folderIconName(entry.path) : mimeIconNameForFile(entry.path);
    entry.image = !entry.directory && entry.iconName.starts_with("image-");
    return entry;
}

uint64_t deviceOf(const std::string &path)
{
    struct stat status {};
    return stat(path.c_str(), &status) == 0 ? uint64_t(status.st_dev) : 0;
}

void sortFolder(std::vector<FolderEntry> &entries, FolderOrder order)
{
    base::Collator names;
    names.setNumericMode(true);
    names.setCaseSensitive(false);
    const auto byName = [&names](const FolderEntry &a, const FolderEntry &b) {
        const int compared = names.compare(a.name, b.name);
        return compared != 0 ? compared < 0 : a.name < b.name;
    };
    const auto byDate = [&byName](double FolderEntry::*date) {
        return [date, &byName](const FolderEntry &a, const FolderEntry &b) {
            return a.*date != b.*date ? a.*date > b.*date : byName(a, b);
        };
    };
    switch (order) {
    case FolderOrder::Name:
        std::sort(entries.begin(), entries.end(), byName);
        break;
    case FolderOrder::DateAdded:
        std::sort(entries.begin(), entries.end(), byDate(&FolderEntry::added));
        break;
    case FolderOrder::DateModified:
        std::sort(entries.begin(), entries.end(), byDate(&FolderEntry::modified));
        break;
    case FolderOrder::DateCreated:
        std::sort(entries.begin(), entries.end(), byDate(&FolderEntry::created));
        break;
    case FolderOrder::Kind:
        std::sort(entries.begin(), entries.end(), [&byName](const FolderEntry &a, const FolderEntry &b) {
            if (a.directory != b.directory)
                return a.directory;
            return a.iconName != b.iconName ? a.iconName < b.iconName : byName(a, b);
        });
        break;
    }
}

} // namespace cutefish::shell
