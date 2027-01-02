// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/folder_thumbnails.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>

#include "base/mime_database.h"
#include "base/paths.h"
#include "base/url.h"
#include "ui/image_info.h"

namespace cutefish::shell {

namespace {

// A picture file larger than this is left as its icon.
constexpr uintmax_t kLargestFile = 48u * 1024 * 1024;
// Nor is one with more pixels, which some formats decode whole.
constexpr uint64_t kMostPixels = 100u * 1000 * 1000;
constexpr size_t kBatch = 4;

double modifiedTime(const std::string &path)
{
    std::error_code error;
    const auto time = std::filesystem::last_write_time(path, error);
    if (error)
        return -1;
    const auto system = std::chrono::file_clock::to_sys(time);
    return std::chrono::duration<double>(system.time_since_epoch()).count();
}

} // namespace

FolderThumbnails::FolderThumbnails() = default;

FolderThumbnails::~FolderThumbnails()
{
    *m_alive = false;
}

std::string FolderThumbnails::md5(const std::string &text)
{
    static constexpr std::array<uint32_t, 64> kShift = {
            7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
            14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static constexpr std::array<uint32_t, 64> kSine = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
            0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
            0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
            0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
            0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};

    std::string message = text;
    const uint64_t bits = uint64_t(text.size()) * 8;
    message.push_back(char(0x80));
    while (message.size() % 64 != 56)
        message.push_back(0);
    for (int i = 0; i < 8; ++i)
        message.push_back(char((bits >> (8 * i)) & 0xff));

    uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
    for (size_t offset = 0; offset < message.size(); offset += 64) {
        uint32_t words[16];
        for (int i = 0; i < 16; ++i) {
            const auto *bytes = reinterpret_cast<const unsigned char *>(message.data() + offset + size_t(i) * 4);
            words[i] = uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16
                    | uint32_t(bytes[3]) << 24;
        }
        uint32_t a = a0, b = b0, c = c0, d = d0;
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t f = 0;
            uint32_t g = 0;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) % 16;
            }
            f += a + kSine[i] + words[g];
            a = d;
            d = c;
            c = b;
            b += (f << kShift[i]) | (f >> (32 - kShift[i]));
        }
        a0 += a;
        b0 += b;
        c0 += c;
        d0 += d;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string digest;
    for (uint32_t word : {a0, b0, c0, d0}) {
        for (int i = 0; i < 4; ++i) {
            const uint32_t byte = (word >> (8 * i)) & 0xff;
            digest.push_back(kHex[byte >> 4]);
            digest.push_back(kHex[byte & 0xf]);
        }
    }
    return digest;
}

std::string FolderThumbnails::cacheFile(const std::string &path, const char *flavour)
{
    return base::paths::cacheHome() + "/thumbnails/" + flavour + '/' + md5(base::url::fromLocalFile(path)) + ".png";
}

ui::Image FolderThumbnails::imageOf(const ui::Bitmap &bitmap)
{
    ui::Image image(bitmap.width(), bitmap.height());
    for (int y = 0; y < bitmap.height(); ++y) {
        for (int x = 0; x < bitmap.width(); ++x) {
            const uint32_t pixel = bitmap.pixel(x, y);
            const uint32_t alpha = pixel >> 24;
            if (alpha == 0)
                continue;
            const auto plain = [alpha](uint32_t channel) { return uint8_t(std::min(255u, channel * 255 / alpha)); };
            image.setPixel(x, y,
                           ui::Color {plain((pixel >> 16) & 0xff), plain((pixel >> 8) & 0xff), plain(pixel & 0xff),
                                      uint8_t(alpha)});
        }
    }
    return image;
}

ui::Image FolderThumbnails::load(const std::string &path)
{
    const ui::ImageInfo info = ui::readImageInfo(path, base::mime::typeForFile(path));
    if (!info.vector && uint64_t(info.width) * uint64_t(info.height) > kMostPixels)
        return {};
    // A small one keeps its size.
    const int longer = std::max(info.width, info.height);
    const base::Size box = longer > 0 && longer <= kSide && !info.vector ? base::Size() : base::Size(kSide, kSide);
    return imageOf(ui::Bitmap::decodeFile(path, box, ui::Bitmap::Scaling::Fit, true));
}

bool FolderThumbnails::isWanted(const std::string &path) const
{
    return m_sources.contains(path) || m_sources.contains(std::filesystem::path(path).parent_path().string());
}

bool FolderThumbnails::setSources(std::set<std::string> paths)
{
    if (paths == m_sources)
        return false;
    m_sources = std::move(paths);
    std::erase_if(m_queue, [this](const Wanted &wanted) { return !isWanted(wanted.path); });
    return std::erase_if(m_kept, [this](const auto &kept) { return !isWanted(kept.first); }) > 0;
}

std::shared_ptr<const ui::Image> FolderThumbnails::find(const std::string &path, double modified)
{
    const auto it = m_kept.find(path);
    if (it == m_kept.end() || it->second.modified != modified)
        return nullptr;
    it->second.used = ++m_uses;
    return it->second.image;
}

void FolderThumbnails::request(const std::vector<FolderEntry> &entries)
{
    std::deque<Wanted> queue;
    for (const FolderEntry &entry : entries) {
        if (entry.directory || queue.size() >= kMost || !isWanted(entry.path))
            continue;
        const auto it = m_kept.find(entry.path);
        if (it != m_kept.end() && it->second.modified == entry.modified)
            continue;
        queue.push_back({entry.path, entry.modified, entry.image});
    }
    for (Wanted &waiting : m_queue) {
        const bool asked = std::any_of(queue.begin(), queue.end(),
                                       [&waiting](const Wanted &wanted) { return wanted.path == waiting.path; });
        if (!asked && queue.size() < kMost)
            queue.push_back(std::move(waiting));
    }
    m_queue = std::move(queue);
    next();
}

void FolderThumbnails::next()
{
    if (m_busy || m_queue.empty())
        return;
    std::vector<Wanted> batch;
    while (!m_queue.empty() && batch.size() < kBatch) {
        batch.push_back(std::move(m_queue.front()));
        m_queue.pop_front();
    }
    m_busy = true;
    m_job = base::runInThread(
            [batch] {
                std::vector<Read> results;
                for (const Wanted &wanted : batch)
                    results.push_back(read(wanted));
                return results;
            },
            [this, alive = m_alive](std::vector<Read> results) {
                if (!*alive)
                    return;
                m_busy = false;
                bool any = false;
                for (Read &result : results) {
                    if (!isWanted(result.path))
                        continue;
                    Kept kept;
                    kept.modified = result.modified;
                    kept.used = ++m_uses;
                    if (!result.image.isNull()) {
                        kept.image = std::make_shared<const ui::Image>(std::move(result.image));
                        any = true;
                    }
                    m_kept[result.path] = std::move(kept);
                }
                while (m_kept.size() > kMost) {
                    m_kept.erase(std::min_element(m_kept.begin(), m_kept.end(), [](const auto &a, const auto &b) {
                        return a.second.used < b.second.used;
                    }));
                }
                if (any)
                    changed();
                next();
            });
}

FolderThumbnails::Read FolderThumbnails::read(const Wanted &wanted)
{
    Read result;
    result.path = wanted.path;
    result.modified = wanted.modified;
    // One made after the file last changed still shows it.
    const double modified = modifiedTime(wanted.path);
    for (const char *flavour : {"large", "x-large", "normal"}) {
        const std::string file = cacheFile(wanted.path, flavour);
        const double made = modifiedTime(file);
        if (made < 0 || made < modified)
            continue;
        result.image = load(file);
        if (!result.image.isNull())
            return result;
    }
    if (!wanted.image)
        return result;
    std::error_code error;
    const uintmax_t size = std::filesystem::file_size(wanted.path, error);
    if (error || size > kLargestFile)
        return result;
    result.image = load(wanted.path);
    return result;
}

} // namespace cutefish::shell
