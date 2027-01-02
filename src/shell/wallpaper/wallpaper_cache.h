// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_WALLPAPER_WALLPAPER_CACHE_H_
#define CUTEFISH_SHELL_WALLPAPER_WALLPAPER_CACHE_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/geometry.h"
#include "base/thread_pool.h"
#include "base/timer.h"
#include "scene/wallpaper_picture.h"
#include "ui/bitmap.h"

namespace cutefish::shell {

// One picture per path and device size is shared by every user, the last few stay
// in memory, and decodes go to a disk cache for the next session.
class WallpaperCache
{
public:
    // Bump when decode() draws a different picture, so old cache files miss.
    static constexpr uint32_t kCacheVersion = 1;
    // Pictures kept in memory: those on show, and until kExpiry after the last
    // request the one before, so switching back meanwhile is instant.
    static constexpr int kMaxCachedImages = 2;
    // How long a picture no screen shows stays after the last request; then it
    // comes back from the disk cache.
    static constexpr std::chrono::seconds kExpiry {60};
    static constexpr int kMaxCachedFiles = 4;

    using Done = std::function<void(const ui::Bitmap &image)>;
    using PictureDone = std::function<void(const std::shared_ptr<scene::WallpaperPicture> &picture)>;

    // Empty `directory` is ~/.cache/cutefish/wallpapers.
    explicit WallpaperCache(std::string directory = {});
    ~WallpaperCache();

    WallpaperCache(const WallpaperCache &) = delete;
    WallpaperCache &operator=(const WallpaperCache &) = delete;

    // Null when the file cannot be read. A picture in memory is handed over before this
    // returns; otherwise `done` runs on the loop while the returned handle is kept.
    // `barRows` is the bar's height in device pixels, for the picture's bar strip.
    [[nodiscard]] std::shared_ptr<void> loadPicture(const std::string &path, const base::Size &deviceSize,
                                                    int barRows, PictureDone done);
    // The same for the decode itself, decoded again once the picture in memory is uploaded.
    [[nodiscard]] std::shared_ptr<void> load(const std::string &path, const base::Size &deviceSize, Done done);

    // Null for none.
    std::shared_ptr<scene::WallpaperPicture> cached(const std::string &path, const base::Size &deviceSize) const;
    // The pictures that still hold their decode, and its bytes.
    std::pair<int, size_t> memory() const;
    // Those pictures stay in memory however long ago they were asked for.
    void setShown(const std::vector<std::pair<std::string, base::Size>> &pictures);

    // On any thread.
    static ui::Bitmap decode(const std::string &path, const base::Size &deviceSize);
    static ui::Bitmap cachedOrDecode(const std::string &path, const base::Size &deviceSize,
                                     const std::string &directory);
    // An edit or a replacement misses; empty for a file that is not there.
    static std::string cacheKey(const std::string &path, const base::Size &deviceSize);
    static std::string defaultDirectory();

private:
    friend class WallpaperCacheTestAccess;

    struct Key {
        std::string path;
        int width = 0;
        int height = 0;

        auto operator<=>(const Key &) const = default;
    };

    struct Request {
        Done done;
        PictureDone pictureDone;
    };

    struct Decoded {
        ui::Bitmap image;
        ui::Bitmap barStrip;
        ui::Bitmap thumbnail;
    };

    struct InFlight {
        base::Job job;
        std::vector<std::weak_ptr<Request>> requests;
        // The bar rows the job cuts a strip for, and those a picture asks for;
        // none for the decode alone.
        int jobRows = 0;
        int barRows = 0;
    };

    std::shared_ptr<void> request(const Key &key, int barRows, Request request);
    void finish(const Key &key, const Decoded &decoded);
    bool isShown(const Key &key) const;
    void trimPictures();
    // With `restart` false, only when it is not counting already.
    void scheduleExpiry(bool restart);

    std::string m_directory;
    std::map<Key, InFlight> m_inFlight;
    // Most recent first.
    std::list<std::pair<Key, std::shared_ptr<scene::WallpaperPicture>>> m_pictures;
    std::vector<Key> m_shown;
    std::unique_ptr<base::Timer> m_expiry;
    std::chrono::milliseconds m_expiryDelay = kExpiry;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_WALLPAPER_WALLPAPER_CACHE_H_
