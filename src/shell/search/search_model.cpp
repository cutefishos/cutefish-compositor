// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/search/search_model.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <deque>
#include <filesystem>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "base/application_registry.h"
#include "base/paths.h"
#include "core/main_loop.h"

namespace cutefish::shell {

namespace {

bool containsIgnoringCase(std::string_view text, std::string_view needle)
{
    if (needle.empty())
        return true;
    const auto it = std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                                [](char left, char right) {
                                    return std::tolower(static_cast<unsigned char>(left))
                                            == std::tolower(static_cast<unsigned char>(right));
                                });
    return it != text.end();
}

std::vector<std::string> wordsOf(const std::string &text)
{
    std::vector<std::string> words;
    std::string current;
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!current.empty())
                words.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty())
        words.push_back(std::move(current));
    return words;
}

// Every word has to be in the text, as the file manager's own search asks.
bool matchesAll(const std::string &text, const std::vector<std::string> &words)
{
    for (const std::string &word : words) {
        if (!containsIgnoringCase(text, word))
            return false;
    }
    return true;
}

bool startsWithIgnoringCase(std::string_view text, std::string_view prefix)
{
    if (prefix.size() > text.size())
        return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[i]))
            != std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    }
    return true;
}

// How well an application answers the words typed: 0 when its name starts
// with them, 1 when its name holds them, 2 from its generic name or comment.
// -1 when it does not answer them at all. Ids are left out: every Cutefish
// entry is called "cutefish-…", so "cut" would answer the whole desktop.
int applicationRank(const base::DesktopEntry &entry, const std::string &query,
                    const std::vector<std::string> &words)
{
    if (startsWithIgnoringCase(entry.name, query))
        return 0;
    if (containsIgnoringCase(entry.name, query))
        return 1;
    if (matchesAll(entry.name, words))
        return 2;
    const std::string details = entry.genericName + " " + entry.comment;
    return matchesAll(details, words) ? 3 : -1;
}

constexpr std::array<std::string_view, 8> kIgnoredDirectories = {
        "CMakeFiles", "__pycache__", "build", "dist", "node_modules", "target", "vendor", "venv",
};

std::string shortenedPath(const std::string &path)
{
    const std::string home = base::paths::home();
    if (path.size() < home.size() || path.compare(0, home.size(), home) != 0)
        return path;
    return "~" + path.substr(home.size());
}

std::string folderOf(const std::string &path)
{
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : shortenedPath(path.substr(0, slash));
}

std::string iconForFile(const std::string &name, bool isDir)
{
    if (isDir)
        return "folder";
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= name.size())
        return "text-x-generic";
    std::string ext = name.substr(dot + 1);
    for (char &c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (ext == "pdf")
        return "application-pdf";
    if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "webp" || ext == "gif"
        || ext == "svg" || ext == "bmp" || ext == "ico")
        return "image-x-generic";
    if (ext == "mp4" || ext == "mkv" || ext == "mov" || ext == "avi" || ext == "webm")
        return "video-x-generic";
    if (ext == "mp3" || ext == "wav" || ext == "flac" || ext == "ogg" || ext == "m4a")
        return "audio-x-generic";
    if (ext == "zip" || ext == "tar" || ext == "gz" || ext == "xz" || ext == "bz2"
        || ext == "7z" || ext == "rar" || ext == "zst")
        return "package-x-generic";
    if (ext == "deb" || ext == "appimage")
        return "application-x-executable";
    if (ext == "sh" || ext == "py" || ext == "js" || ext == "ts" || ext == "tsx"
        || ext == "jsx" || ext == "cpp" || ext == "cc" || ext == "c" || ext == "h"
        || ext == "hpp" || ext == "rs" || ext == "go" || ext == "java" || ext == "json"
        || ext == "yaml" || ext == "yml" || ext == "toml" || ext == "html" || ext == "css")
        return "text-x-script";
    return "text-x-generic";
}

int fileMatchRank(const std::string &name, const std::string &query,
                  const std::vector<std::string> &words)
{
    if (startsWithIgnoringCase(name, query))
        return 0;
    if (containsIgnoringCase(name, query))
        return 1;
    if (matchesAll(name, words))
        return 2;
    return -1;
}

struct SettingsEntry
{
    std::string_view id;
    std::string_view title;
    std::string_view subtitle;
    std::string_view icon;
    std::string_view keywords;
};

constexpr std::array<SettingsEntry, 35> kSettingsEntries = {{
        {"wlan", "Wi-Fi", "System Settings", "network-wireless",
         "wireless wlan network internet password dns ip address wifi"},
        {"ethernet", "Ethernet", "System Settings", "network-wired",
         "wired lan network internet cable ip address"},
        {"bluetooth", "Bluetooth", "System Settings", "bluetooth",
         "wireless devices pairing headphones"},
        {"network", "Network", "System Settings", "preferences-system-network",
         "vpn proxy hotspot tethering internet"},
        {"battery", "Battery", "System Settings", "battery",
         "charge charging limit battery health capacity history percentage"},
        {"general", "General", "System Settings", "preferences-system", "general system"},
        {"appearance", "Appearance", "System Settings", "preferences-desktop-theme",
         "theme dark mode light mode accent color dim wallpaper"},
        {"dock", "Dock & Desktop", "System Settings", "preferences-desktop",
         "taskbar position size auto hide glass effect"},
        {"display", "Display", "System Settings", "preferences-desktop-display",
         "monitor screen resolution refresh rate scaling brightness rotation"},
        {"menubar", "Menu Bar", "System Settings", "preferences-desktop",
         "top bar controls wifi bluetooth battery sound volume"},
        {"background", "Wallpaper", "System Settings", "preferences-desktop-wallpaper",
         "background desktop picture image"},
        {"notifications", "Notifications", "System Settings", "preferences-desktop-notification",
         "do not disturb banners alerts"},
        {"sound", "Sound", "System Settings", "preferences-desktop-sound",
         "audio volume speakers headphones microphone input output"},
        {"privacy", "Privacy", "System Settings", "preferences-desktop-user-password",
         "computer control agents allowed apps permissions"},
        {"power", "Power", "System Settings", "preferences-system-power",
         "energy performance power saving sleep turn off display"},
        {"fingerprint", "Fingerprint", "System Settings", "fingerprint",
         "fingerprint reader sensor biometrics unlock authenticate scan finger"},
        {"accounts", "Users", "System Settings", "system-users",
         "accounts password login administrator avatar"},
        {"keyboard", "Keyboard", "System Settings", "preferences-desktop-keyboard",
         "input method key repeat keyboard style fcitx"},
        {"mouse", "Mouse", "System Settings", "input-mouse",
         "pointer speed acceleration natural scrolling left-handed"},
        {"touchpad", "Touchpad", "System Settings", "input-touchpad",
         "trackpad tap to click natural scrolling secondary click pointer speed"},
        {"touchscreen", "Touchscreen", "System Settings", "input-tablet",
         "touch touch screen touch panel"},
        {"about", "About", "Settings › General", "help-about",
         "system version kernel processor memory storage hardware"},
        {"language", "Language & Region", "Settings › General", "preferences-desktop-locale",
         "region locale system language country formats measurement temperature"},
        {"datetime", "Date & Time", "Settings › General", "preferences-system-time",
         "clock time zone 24-hour time ntp sync"},
        {"defaultapps", "Default Apps", "Settings › General", "preferences-desktop-default-applications",
         "web browser email client terminal"},
        {"softwareupdate", "Software Update", "Settings › General", "system-software-update",
         "updates upgrade packages security install restart"},
        {"vpn", "VPN", "Settings › Network", "network-vpn",
         "vpn wireguard openvpn tunnel network"},
        {"proxy", "Proxy", "Settings › Network", "preferences-system-network",
         "http https socks ftp pac network"},
        {"hotspot", "Hotspot", "Settings › Network", "network-wireless-hotspot",
         "tethering share internet access point wifi wireless"},
        {"appearance", "Fonts", "Settings › Appearance", "preferences-desktop-font",
         "fonts general font fixed font font size anti-aliasing hinting"},
        {"appearance", "Icon Theme", "Settings › Appearance", "preferences-desktop-icons",
         "icontheme icon theme icons"},
        {"appearance", "Cursor Style", "Settings › Appearance", "preferences-desktop-cursors",
         "cursortheme cursor theme cursor size pointer"},
        {"keyboard", "Keyboard Layout", "Settings › Keyboard", "preferences-desktop-keyboard",
         "keyboardlayout input source layout"},
        {"hotcorners", "Hot Corners", "Settings › Dock & Desktop", "preferences-desktop",
         "screen corners show desktop show all windows"},
        {"keyboard", "Keyboard Shortcuts", "Settings › Keyboard", "preferences-desktop-keyboard-shortcuts",
         "shortcuts hotkeys key bindings shortcut"},
}};

int settingsRank(const SettingsEntry &entry, const std::string &query,
                 const std::vector<std::string> &words)
{
    if (startsWithIgnoringCase(entry.title, query))
        return 0;
    if (containsIgnoringCase(entry.title, query))
        return 1;
    if (matchesAll(std::string(entry.title), words))
        return 2;
    const std::string details = std::string(entry.id) + " " + std::string(entry.keywords);
    return matchesAll(details, words) ? 3 : -1;
}

} // namespace

SearchModel::SearchModel()
    : m_loop(*core::mainLoop())
    , m_debounce(&m_loop)
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(std::chrono::milliseconds(90));
    m_debounce.onTimeout = [this] { run(); };
}

SearchModel::~SearchModel()
{
    *m_alive = false;
    cancelFileSearch();
}

bool SearchModel::isIgnoredPath(std::string_view path, std::string_view root)
{
    if (!root.empty() && path.size() > root.size() && path.starts_with(root)
        && (root.back() == '/' || path[root.size()] == '/'))
        path.remove_prefix(root.size());
    size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/')
            ++pos;
        if (pos >= path.size())
            break;
        const size_t end = path.find('/', pos);
        const std::string_view segment =
                path.substr(pos, end == std::string_view::npos ? path.size() - pos : end - pos);
        if (segment.starts_with('.')
            || std::binary_search(kIgnoredDirectories.begin(), kIgnoredDirectories.end(), segment))
            return true;
        if (end == std::string_view::npos)
            break;
        pos = end + 1;
    }
    return false;
}

void SearchModel::cancelFileSearch()
{
    ++m_searchGeneration;
    if (m_fileSearchCancel) {
        m_fileSearchCancel->store(true, std::memory_order_relaxed);
        m_fileSearchCancel.reset();
    }
}

void SearchModel::stop()
{
    m_debounce.stop();
    cancelFileSearch();
    setSearching(false);
}

void SearchModel::setQuery(const std::string &text)
{
    std::string trimmed;
    bool space = false;
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            space = !trimmed.empty();
            continue;
        }
        if (space)
            trimmed.push_back(' ');
        space = false;
        trimmed.push_back(c);
    }
    if (trimmed == m_query)
        return;
    m_query = std::move(trimmed);
    m_debounce.stop();
    cancelFileSearch();

    if (m_query.empty()) {
        m_answer.reset();
        m_applications.clear();
        m_settings.clear();
        m_files.clear();
        setSearching(false);
        rebuild();
        return;
    }
    setSearching(true);
    m_debounce.start();
}

void SearchModel::run()
{
    const std::vector<std::string> words = wordsOf(m_query);
    m_answer = answerFor(m_query);

    struct Match
    {
        int rank;
        SearchResult result;
    };
    std::vector<Match> matches;
    if (!words.empty()) {
        const auto &applications = base::ApplicationRegistry::instance().applications();
        for (const auto &entry : applications) {
            if (!entry || entry->name.empty())
                continue;
            const int rank = applicationRank(*entry, m_query, words);
            if (rank < 0)
                continue;
            matches.push_back({rank, {.kind = SearchResult::Kind::Application,
                                      .title = entry->name,
                                      .subtitle = entry->genericName.empty() ? entry->comment
                                                                             : entry->genericName,
                                      .icon = entry->icon,
                                      .appId = entry->id}});
        }
    }
    // A name that starts with the words first, the rest as they were.
    std::stable_sort(matches.begin(), matches.end(),
                     [](const Match &left, const Match &right) { return left.rank < right.rank; });
    m_applications.clear();
    for (const Match &match : matches) {
        m_applications.push_back(match.result);
        if (int(m_applications.size()) >= kMaxApplications)
            break;
    }

    std::vector<Match> settingMatches;
    if (!words.empty()) {
        for (const SettingsEntry &entry : kSettingsEntries) {
            const int rank = settingsRank(entry, m_query, words);
            if (rank < 0)
                continue;
            settingMatches.push_back({rank, {.kind = SearchResult::Kind::Setting,
                                             .title = std::string(entry.title),
                                             .subtitle = std::string(entry.subtitle),
                                             .icon = std::string(entry.icon),
                                             .appId = std::string(entry.id)}});
        }
    }
    std::stable_sort(settingMatches.begin(), settingMatches.end(),
                     [](const Match &left, const Match &right) { return left.rank < right.rank; });
    m_settings.clear();
    for (const Match &match : settingMatches) {
        m_settings.push_back(match.result);
        if (int(m_settings.size()) >= kMaxSettings)
            break;
    }

    m_files.clear();
    rebuild();

    if (words.empty()) {
        cancelFileSearch();
        setSearching(false);
        return;
    }
    setSearching(true);
    startFileSearch(m_query, words);
}

void SearchModel::startFileSearch(const std::string &query, const std::vector<std::string> &words)
{
    cancelFileSearch();
    const uint64_t generation = m_searchGeneration;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_fileSearchCancel = cancel;

    const std::string home = base::paths::home();
    std::weak_ptr<bool> alive = m_alive;
    base::EventLoop *loop = &m_loop;

    std::thread([this, alive, loop, cancel, generation, home, query, words]() {
        namespace fs = std::filesystem;
        struct QueueEntry
        {
            fs::path dir;
            int depth;
        };
        struct ScoredFile
        {
            int rank;
            int depth;
            SearchResult result;
        };

        std::deque<QueueEntry> queue;
        std::unordered_set<std::string> visitedDirs;
        std::vector<ScoredFile> found;
        found.reserve(kMaxFiles * 2);

        std::error_code ec;
        const fs::path homePath(home);

        // Check top-level entries in home first, prioritizing common user folders.
        static constexpr std::array<std::string_view, 6> kPriorityDirs = {
                "Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos",
        };
        std::vector<fs::path> otherTopDirs;

        auto inspectEntry = [&](const fs::directory_entry &entry, int depth) -> bool {
            if (cancel->load(std::memory_order_relaxed))
                return false;
            const fs::path p = entry.path();
            const std::string name = p.filename().string();
            if (name.empty() || name[0] == '.')
                return true;
            if (std::binary_search(kIgnoredDirectories.begin(), kIgnoredDirectories.end(),
                                   std::string_view(name)))
                return true;

            std::error_code typeEc;
            const bool isSymlink = entry.is_symlink(typeEc);
            const bool isDir = !isSymlink && entry.is_directory(typeEc);

            const int rank = fileMatchRank(name, query, words);
            if (rank >= 0) {
                const std::string fullPath = p.string();
                found.push_back({rank, depth,
                                 {.kind = SearchResult::Kind::File,
                                  .title = name,
                                  .subtitle = folderOf(fullPath),
                                  .icon = iconForFile(name, isDir),
                                  .path = fullPath,
                                  .isDirectory = isDir}});
            }

            if (isDir && depth < 6) {
                const std::string dirStr = p.string();
                if (visitedDirs.insert(dirStr).second) {
                    if (depth == 0) {
                        const bool isPriority = std::find(kPriorityDirs.begin(), kPriorityDirs.end(),
                                                          std::string_view(name))
                                != kPriorityDirs.end();
                        if (isPriority)
                            queue.push_front({p, depth + 1});
                        else
                            otherTopDirs.push_back(p);
                    } else {
                        queue.push_back({p, depth + 1});
                    }
                }
            }
            return true;
        };

        auto publishSnapshot = [&](bool done) {
            if (cancel->load(std::memory_order_relaxed))
                return;
            std::vector<ScoredFile> sorted = found;
            std::stable_sort(sorted.begin(), sorted.end(),
                             [](const ScoredFile &a, const ScoredFile &b) {
                                 if (a.rank != b.rank)
                                     return a.rank < b.rank;
                                 return a.depth < b.depth;
                             });
            std::vector<SearchResult> results;
            const size_t limit = std::min(sorted.size(), size_t(kMaxFiles));
            results.reserve(limit);
            for (size_t i = 0; i < limit; ++i)
                results.push_back(std::move(sorted[i].result));

            loop->post([this, alive, generation, results = std::move(results), done]() mutable {
                if (alive.expired() || generation != m_searchGeneration)
                    return;
                m_files = std::move(results);
                const bool finished = done && m_searching;
                if (done)
                    m_searching = false;
                rebuild();
                if (finished)
                    changed();
            });
        };

        if (fs::exists(homePath, ec) && fs::is_directory(homePath, ec)) {
            visitedDirs.insert(homePath.string());
            for (const auto &entry :
                 fs::directory_iterator(homePath, fs::directory_options::skip_permission_denied, ec)) {
                if (!inspectEntry(entry, 0))
                    return;
            }
            for (const auto &d : otherTopDirs)
                queue.push_back({d, 1});
            if (!found.empty())
                publishSnapshot(false);
        }

        constexpr int kMaxDirsVisited = 3000;
        constexpr int kMaxEntriesScanned = 40000;
        int dirsVisited = 0;
        int entriesScanned = 0;
        size_t lastPublishedCount = found.size();

        while (!queue.empty() && dirsVisited < kMaxDirsVisited && entriesScanned < kMaxEntriesScanned) {
            if (cancel->load(std::memory_order_relaxed))
                return;
            const QueueEntry current = std::move(queue.front());
            queue.pop_front();
            ++dirsVisited;

            std::error_code dirEc;
            fs::directory_iterator it(current.dir, fs::directory_options::skip_permission_denied, dirEc);
            if (dirEc)
                continue;
            for (const auto &entry : it) {
                ++entriesScanned;
                if (!inspectEntry(entry, current.depth))
                    return;
                if (entriesScanned >= kMaxEntriesScanned)
                    break;
            }
            if (found.size() > lastPublishedCount
                && (found.size() >= size_t(kMaxFiles) || dirsVisited % 60 == 0)) {
                lastPublishedCount = found.size();
                publishSnapshot(false);
            }
            // Stop early once we have plenty of high-quality matches.
            if (found.size() >= size_t(kMaxFiles * 2))
                break;
        }

        publishSnapshot(true);
    }).detach();
}

void SearchModel::setSearching(bool searching)
{
    if (m_searching == searching)
        return;
    m_searching = searching;
    changed();
}

void SearchModel::rebuild()
{
    std::vector<SearchResult> results;
    results.reserve(1 + m_applications.size() + m_settings.size() + m_files.size());
    if (m_answer)
        results.push_back({.kind = SearchResult::Kind::Answer, .title = m_answer->value,
                           .subtitle = m_answer->expression});
    results.insert(results.end(), m_applications.begin(), m_applications.end());
    results.insert(results.end(), m_settings.begin(), m_settings.end());
    results.insert(results.end(), m_files.begin(), m_files.end());
    // The rest of the best-matching name; an exact match offers nothing.
    std::string completion;
    if (!m_query.empty()) {
        const auto top = std::find_if(results.begin(), results.end(), [](const SearchResult &result) {
            return result.kind != SearchResult::Kind::Answer;
        });
        if (top != results.end() && top->title.size() > m_query.size()
            && startsWithIgnoringCase(top->title, m_query))
            completion = top->title.substr(m_query.size());
    }
    const bool completionChanged = completion != m_completion;
    m_completion = std::move(completion);

    if (results == m_results && !completionChanged)
        return;
    m_results = std::move(results);
    changed();
}

} // namespace cutefish::shell
