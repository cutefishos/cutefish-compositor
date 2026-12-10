// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <string>

namespace cutefish::xwayland {

// A private directory for the X server's files. It stays locked while it is in
// use, so the next one created in the same parent removes any that a crashed
// compositor left behind.
class RuntimeDirectory
{
public:
    static constexpr const char* prefix = "cutefish-xwayland-";

    RuntimeDirectory() = default;
    RuntimeDirectory(const RuntimeDirectory&) = delete;
    RuntimeDirectory& operator=(const RuntimeDirectory&) = delete;
    ~RuntimeDirectory();

    bool create(const std::string& parent);
    void remove();

    const std::string& path() const { return m_path; }

private:
    std::string m_path;
    int m_lock = -1;
};

} // namespace cutefish::xwayland
