// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_FOLDER_THUMBNAILS_H_
#define CUTEFISH_SHELL_DOCK_FOLDER_THUMBNAILS_H_

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/signal.h"
#include "base/thread_pool.h"
#include "shell/dock/folder_listing.h"
#include "ui/bitmap.h"
#include "ui/image.h"

namespace cutefish::shell {

// Small pictures of a folder's entries, to stand for their icons: the one the
// shared thumbnail cache holds for a file, or a picture file itself scaled
// down. Read on other threads, a few at a time.
class FolderThumbnails
{
public:
    // The longer side of a picture kept.
    static constexpr int kSide = 256;
    static constexpr size_t kMost = 400;

    FolderThumbnails();
    ~FolderThumbnails();

    // The folders and the files to hold pictures of; only these are read. Those
    // of anything else go: true when there were some.
    bool setSources(std::set<std::string> paths);
    // Null until read, and for a file that has none. Past the most, those
    // looked up longest ago go first.
    std::shared_ptr<const ui::Image> find(const std::string &path, double modified);
    // Reads those not read yet, the first first and ahead of what waits.
    void request(const std::vector<FolderEntry> &entries);

    // How many files are held, with a picture or known to have none.
    size_t count() const { return m_kept.size(); }

    // Some arrived.
    base::Signal<> changed;

    // The shared cache's file for `path` in the `flavour` directory.
    static std::string cacheFile(const std::string &path, const char *flavour);
    static std::string md5(const std::string &text);
    // A picture file no larger than kSide; null when it cannot be read or is
    // too large to decode. On any thread.
    static ui::Image load(const std::string &path);
    static ui::Image imageOf(const ui::Bitmap &bitmap);

private:
    struct Wanted {
        std::string path;
        double modified = 0;
        bool image = false;
    };
    struct Read {
        std::string path;
        double modified = 0;
        ui::Image image;
    };
    struct Kept {
        double modified = 0;
        std::shared_ptr<const ui::Image> image;
        uint64_t used = 0;
    };

    bool isWanted(const std::string &path) const;
    void next();
    static Read read(const Wanted &wanted);

    std::set<std::string> m_sources;
    std::map<std::string, Kept> m_kept;
    uint64_t m_uses = 0;
    std::deque<Wanted> m_queue;
    base::Job m_job;
    bool m_busy = false;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_FOLDER_THUMBNAILS_H_
