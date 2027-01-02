// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/wallpaper/wallpaper_cache.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

#include "base/hash.h"
#include "base/paths.h"
#include "shell/wallpaper/bar_backdrop.h"
#include "ui/geometry.h"

namespace cutefish::shell {

static constexpr char kMagic[4] = {'C', 'F', 'W', 'P'};
static constexpr int kMaxDecodeSide = 16384;

// A cache file: the magic, the key's length and the key, width, height and
// row stride, then the rows of premultiplied 0xAARRGGBB pixels.
struct FileHeader {
    char magic[4];
    uint32_t keyLength;
};

struct ImageHeader {
    int32_t width;
    int32_t height;
    uint32_t stride;
};

static bool readAll(int fd, void *data, size_t size)
{
    auto *bytes = static_cast<uint8_t *>(data);
    while (size > 0) {
        const ssize_t got = ::read(fd, bytes, size);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return false;
        bytes += got;
        size -= size_t(got);
    }
    return true;
}

static bool writeAll(int fd, const void *data, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    while (size > 0) {
        const ssize_t put = ::write(fd, bytes, size);
        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return false;
        bytes += put;
        size -= size_t(put);
    }
    return true;
}

static std::string cacheFilePath(const std::string &directory, const std::string &key)
{
    return directory + '/' + base::CryptographicHash::hashHex(key, base::CryptographicHash::Algorithm::Sha1);
}

static ui::Bitmap readCacheFile(const std::string &fileName, const std::string &key)
{
    const int fd = ::open(fileName.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    struct stat info;
    FileHeader header;
    std::string storedKey;
    ImageHeader image {};
    bool ok = ::fstat(fd, &info) == 0 && readAll(fd, &header, sizeof(header))
            && std::memcmp(header.magic, kMagic, sizeof(kMagic)) == 0 && header.keyLength < 65536;
    if (ok) {
        storedKey.resize(header.keyLength);
        ok = readAll(fd, storedKey.data(), storedKey.size());
    }
    // Another key with the same hash is not this picture, but not broken either.
    if (ok && storedKey != key) {
        ::close(fd);
        return {};
    }
    ui::Bitmap bitmap;
    if (ok && readAll(fd, &image, sizeof(image)) && image.width > 0 && image.height > 0
        && image.width <= kMaxDecodeSide && image.height <= kMaxDecodeSide
        && image.stride == uint32_t(image.width) * 4
        && off_t(sizeof(header) + header.keyLength + sizeof(image)) + off_t(image.stride) * image.height
                == info.st_size) {
        bitmap = ui::Bitmap(image.width, image.height, ui::Bitmap::Format::Argb32Premultiplied);
        for (int y = 0; !bitmap.isNull() && y < image.height; ++y) {
            if (!readAll(fd, bitmap.scanLine(y), image.stride))
                bitmap = {};
        }
    }
    ::close(fd);
    if (bitmap.isNull()) {
        ::unlink(fileName.c_str());
        return {};
    }
    // Recently used files survive the trim.
    ::utimensat(AT_FDCWD, fileName.c_str(), nullptr, 0);
    return bitmap;
}

static bool makeDirectories(const std::string &path)
{
    for (size_t slash = path.find('/', 1);; slash = path.find('/', slash + 1)) {
        const std::string part = path.substr(0, slash);
        if (::mkdir(part.c_str(), 0700) != 0 && errno != EEXIST)
            return false;
        if (slash == std::string::npos)
            return true;
    }
}

static void trimDirectory(const std::string &directory)
{
    DIR *dir = ::opendir(directory.c_str());
    if (!dir)
        return;
    std::vector<std::pair<int64_t, std::string>> files;
    while (const dirent *entry = ::readdir(dir)) {
        const std::string path = directory + '/' + entry->d_name;
        struct stat info;
        if (entry->d_name[0] == '.' || ::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
            continue;
        files.emplace_back(int64_t(info.st_mtim.tv_sec) * 1000000000 + info.st_mtim.tv_nsec, path);
    }
    ::closedir(dir);
    std::sort(files.begin(), files.end(), std::greater<>());
    for (size_t i = WallpaperCache::kMaxCachedFiles; i < files.size(); ++i)
        ::unlink(files[i].second.c_str());
}

static void writeCacheFile(const std::string &directory, const std::string &fileName, const std::string &key,
                           const ui::Bitmap &bitmap)
{
    if (bitmap.format() != ui::Bitmap::Format::Argb32Premultiplied || !makeDirectories(directory))
        return;
    // Written whole or not at all: a crash leaves no half file to read.
    std::string temporary = fileName + ".XXXXXX";
    const int fd = ::mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0)
        return;
    FileHeader header;
    std::memcpy(header.magic, kMagic, sizeof(kMagic));
    header.keyLength = uint32_t(key.size());
    const ImageHeader image {bitmap.width(), bitmap.height(), uint32_t(bitmap.width()) * 4};
    bool ok = writeAll(fd, &header, sizeof(header)) && writeAll(fd, key.data(), key.size())
            && writeAll(fd, &image, sizeof(image));
    for (int y = 0; ok && y < bitmap.height(); ++y)
        ok = writeAll(fd, bitmap.constScanLine(y), image.stride);
    ok = ::close(fd) == 0 && ok;
    if (!ok || ::rename(temporary.c_str(), fileName.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return;
    }
    trimDirectory(directory);
}

WallpaperCache::WallpaperCache(std::string directory)
    : m_directory(directory.empty() ? defaultDirectory() : std::move(directory))
{
}

WallpaperCache::~WallpaperCache() = default;

std::string WallpaperCache::defaultDirectory()
{
    return base::paths::cacheHome() + "/cutefish/wallpapers";
}

std::string WallpaperCache::cacheKey(const std::string &path, const base::Size &deviceSize)
{
    char resolved[PATH_MAX];
    struct stat info;
    if (!::realpath(path.c_str(), resolved) || ::stat(resolved, &info) != 0 || !S_ISREG(info.st_mode))
        return {};
    const int64_t modified = int64_t(info.st_mtim.tv_sec) * 1000 + info.st_mtim.tv_nsec / 1000000;
    return std::string(resolved) + '\n' + std::to_string(int64_t(info.st_size)) + '\n' + std::to_string(modified)
            + '\n' + std::to_string(deviceSize.width()) + 'x' + std::to_string(deviceSize.height()) + '\n'
            + std::to_string(kCacheVersion);
}

ui::Bitmap WallpaperCache::decode(const std::string &path, const base::Size &deviceSize)
{
    if (path.empty() || deviceSize.isEmpty() || deviceSize.width() > kMaxDecodeSide
        || deviceSize.height() > kMaxDecodeSide)
        return {};
    ui::Bitmap image = ui::Bitmap::decodeFile(path, deviceSize, ui::Bitmap::Scaling::Cover, true);
    if (image.isNull())
        return {};
    // Integer rounding can leave the cover a pixel short of the target.
    const base::Size cover(std::max(image.width(), deviceSize.width()),
                           std::max(image.height(), deviceSize.height()));
    if (image.size() != cover)
        image = image.scaled(cover);
    if (image.size() != deviceSize) {
        image = image.copy(base::Rect((cover.width() - deviceSize.width()) / 2,
                                      (cover.height() - deviceSize.height()) / 2, deviceSize.width(),
                                      deviceSize.height()));
    }
    if (image.format() != ui::Bitmap::Format::Argb32Premultiplied)
        image = image.converted(ui::Bitmap::Format::Argb32Premultiplied);
    return image;
}

ui::Bitmap WallpaperCache::cachedOrDecode(const std::string &path, const base::Size &deviceSize,
                                          const std::string &directory)
{
    const std::string key = cacheKey(path, deviceSize);
    if (key.empty() || deviceSize.isEmpty() || directory.empty())
        return decode(path, deviceSize);

    const std::string fileName = cacheFilePath(directory, key);
    ui::Bitmap image = readCacheFile(fileName, key);
    if (!image.isNull())
        return image;

    image = decode(path, deviceSize);
    // Off the decode's path: everyone waiting gets the picture first.
    if (!image.isNull()) {
        base::ThreadPool::global().post([directory, fileName, key, image] {
            writeCacheFile(directory, fileName, key, image);
        });
    }
    return image;
}

std::shared_ptr<scene::WallpaperPicture> WallpaperCache::cached(const std::string &path,
                                                               const base::Size &deviceSize) const
{
    const Key key {path, deviceSize.width(), deviceSize.height()};
    for (const auto &[entry, picture] : m_pictures) {
        if (entry == key)
            return picture;
    }
    return nullptr;
}

std::shared_ptr<void> WallpaperCache::loadPicture(const std::string &path, const base::Size &deviceSize,
                                                  int barRows, PictureDone done)
{
    const Key key {path, deviceSize.width(), deviceSize.height()};
    for (auto it = m_pictures.begin(); it != m_pictures.end(); ++it) {
        if (it->first == key) {
            m_pictures.splice(m_pictures.begin(), m_pictures, it);
            // Decoded for its pixels alone, it has no strip yet, and no texture either.
            if (it->second->barStrip().isNull() && !it->second->image().isNull()) {
                const ui::Bitmap image = it->second->image();
                it->second = std::make_shared<scene::WallpaperPicture>(
                        image, BarBackdrop::strip(image, barRows), barRows, it->second->thumbnail());
            }
            const std::shared_ptr<scene::WallpaperPicture> picture = it->second;
            scheduleExpiry(true);
            done(picture);
            return nullptr;
        }
    }
    return request(key, barRows, Request {{}, std::move(done)});
}

std::shared_ptr<void> WallpaperCache::load(const std::string &path, const base::Size &deviceSize, Done done)
{
    const Key key {path, deviceSize.width(), deviceSize.height()};
    for (auto it = m_pictures.begin(); it != m_pictures.end(); ++it) {
        if (it->first == key && !it->second->image().isNull()) {
            m_pictures.splice(m_pictures.begin(), m_pictures, it);
            const ui::Bitmap image = it->second->image();
            scheduleExpiry(true);
            done(image);
            return nullptr;
        }
    }
    return request(key, 0, Request {std::move(done), {}});
}

std::shared_ptr<void> WallpaperCache::request(const Key &key, int barRows, Request request)
{
    auto shared = std::make_shared<Request>(std::move(request));
    auto inFlight = m_inFlight.find(key);
    if (inFlight == m_inFlight.end()) {
        inFlight = m_inFlight.emplace(key, InFlight()).first;
        inFlight->second.jobRows = barRows;
        inFlight->second.job = base::ThreadPool::global().run(
                [path = key.path, deviceSize = base::Size(key.width, key.height), directory = m_directory, barRows] {
                    Decoded decoded;
                    decoded.image = cachedOrDecode(path, deviceSize, directory);
                    if (barRows > 0)
                        decoded.barStrip = BarBackdrop::strip(decoded.image, barRows);
                    decoded.thumbnail = scene::WallpaperPicture::makeThumbnail(decoded.image);
                    return decoded;
                },
                [this, key](Decoded decoded) { finish(key, decoded); });
    }
    if (barRows > 0)
        inFlight->second.barRows = barRows;
    inFlight->second.requests.push_back(shared);
    return shared;
}

void WallpaperCache::finish(const Key &key, const Decoded &decoded)
{
    const auto it = m_inFlight.find(key);
    if (it == m_inFlight.end())
        return;
    std::vector<std::weak_ptr<Request>> requests = std::move(it->second.requests);
    ui::Bitmap barStrip = decoded.barStrip;
    const int barRows = it->second.barRows;
    if (barRows > 0 && barRows != it->second.jobRows)
        barStrip = BarBackdrop::strip(decoded.image, barRows);
    it->second.job.detach();
    m_inFlight.erase(it);

    // A decode asked for again after its picture was uploaded leaves that picture in place.
    std::shared_ptr<scene::WallpaperPicture> picture = cached(key.path, base::Size(key.width, key.height));
    if (!picture && !decoded.image.isNull()) {
        picture = std::make_shared<scene::WallpaperPicture>(decoded.image, barStrip, barRows, decoded.thumbnail);
        m_pictures.emplace_front(key, picture);
        trimPictures();
        scheduleExpiry(true);
    }
    for (const std::weak_ptr<Request> &weak : requests) {
        const std::shared_ptr<Request> request = weak.lock();
        if (!request)
            continue;
        if (request->pictureDone)
            request->pictureDone(picture);
        else
            request->done(decoded.image);
    }
}

std::pair<int, size_t> WallpaperCache::memory() const
{
    int images = 0;
    size_t bytes = 0;
    for (const auto &[key, picture] : m_pictures) {
        if (picture->image().isNull())
            continue;
        ++images;
        bytes += picture->image().stride() * size_t(picture->image().height());
    }
    return {images, bytes};
}

void WallpaperCache::setShown(const std::vector<std::pair<std::string, base::Size>> &pictures)
{
    m_shown.clear();
    for (const auto &[path, size] : pictures)
        m_shown.push_back({path, size.width(), size.height()});
    trimPictures();
    scheduleExpiry(false);
}

bool WallpaperCache::isShown(const Key &key) const
{
    return std::find(m_shown.begin(), m_shown.end(), key) != m_shown.end();
}

void WallpaperCache::trimPictures()
{
    int remaining = m_shown.empty() ? kMaxCachedImages : 1;
    m_pictures.remove_if([&](const auto &entry) {
        return !isShown(entry.first) && remaining-- <= 0;
    });
}

void WallpaperCache::scheduleExpiry(bool restart)
{
    const bool unshown = std::any_of(m_pictures.begin(), m_pictures.end(), [this](const auto &entry) {
        return !isShown(entry.first);
    });
    if (!unshown) {
        if (m_expiry)
            m_expiry->stop();
        return;
    }
    if (!m_expiry) {
        m_expiry = std::make_unique<base::Timer>();
        m_expiry->setSingleShot(true);
        m_expiry->onTimeout = [this] {
            m_pictures.remove_if([this](const auto &entry) {
                return !isShown(entry.first);
            });
        };
    }
    if (restart || !m_expiry->isActive())
        m_expiry->start(m_expiryDelay);
}

} // namespace cutefish::shell
