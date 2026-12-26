// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_RECENT_DOCUMENTS_H_
#define CUTEFISH_SHELL_DOCK_RECENT_DOCUMENTS_H_

#include <string>
#include <string_view>
#include <vector>

#include "base/file_watcher.h"
#include "base/signal.h"
#include "base/thread_pool.h"
#include "base/timer.h"

namespace cutefish::base {
struct DesktopEntry;
}

namespace cutefish::shell {

// The recently used files and folders of the desktop bookmark spec
// (recently-used.xbel), which GTK's GtkRecentManager and other toolkits
// write: the dock lists an application's own under its icon, also while the
// application is not running.
class RecentDocuments
{
public:
    struct Application {
        std::string name;
        std::string exec;
        // ISO 8601, as the file has it: later times sort after earlier ones.
        std::string modified;
    };

    struct Document {
        std::string path;
        std::string mimeType;
        std::string modified;
        std::vector<Application> applications;
    };

    // `file` empty for $XDG_DATA_HOME/recently-used.xbel.
    explicit RecentDocuments(std::string file = {});
    ~RecentDocuments();

    RecentDocuments(const RecentDocuments &) = delete;
    RecentDocuments &operator=(const RecentDocuments &) = delete;

    const std::vector<Document> &documents() const { return m_documents; }

    // The local files and folders `entry`'s application used, most recent
    // first, at most `limit`.
    std::vector<const Document *> forApplication(const base::DesktopEntry &entry, size_t limit) const;

    base::Signal<> changed;

    // Any thread. The bookmarks of local files, in the file's order.
    static std::vector<Document> parse(std::string_view xbel);
    // Any thread. `parse` of the file, without the paths that are gone.
    static std::vector<Document> load(const std::string &file);
    static bool matches(const Application &application, const base::DesktopEntry &entry);

private:
    void refresh();

    std::string m_file;
    std::vector<Document> m_documents;
    base::FileWatch m_watch;
    base::Timer m_debounce;
    base::Job m_load;
    bool m_pending = false;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_RECENT_DOCUMENTS_H_
