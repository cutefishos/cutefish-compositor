// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "runtime_directory.h"

#include <fcntl.h>
#include <filesystem>
#include <sys/file.h>
#include <unistd.h>

namespace cutefish::xwayland {

static void removeLeftovers(const std::string& parent)
{
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(parent, error)) {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with(RuntimeDirectory::prefix) || !entry.is_directory(error)
                || entry.is_symlink(error))
            continue;
        const int fd = open(entry.path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            continue;
        // A directory without Xauthority may belong to a compositor that has
        // created it but not locked it yet.
        if (flock(fd, LOCK_EX | LOCK_NB) == 0
                && std::filesystem::exists(entry.path() / "Xauthority", error))
            std::filesystem::remove_all(entry.path(), error);
        close(fd);
    }
}

RuntimeDirectory::~RuntimeDirectory()
{
    remove();
}

bool RuntimeDirectory::create(const std::string& parent)
{
    remove();
    removeLeftovers(parent);
    std::string pattern = parent + '/' + prefix + "XXXXXX";
    if (!mkdtemp(pattern.data()))
        return false;
    const int fd = open(pattern.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || flock(fd, LOCK_EX) != 0) {
        if (fd >= 0)
            close(fd);
        std::error_code error;
        std::filesystem::remove_all(pattern, error);
        return false;
    }
    m_path = pattern;
    m_lock = fd;
    return true;
}

void RuntimeDirectory::remove()
{
    if (!m_path.empty()) {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
        m_path.clear();
    }
    if (m_lock >= 0) {
        close(m_lock);
        m_lock = -1;
    }
}

} // namespace cutefish::xwayland
