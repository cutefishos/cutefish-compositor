// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/recent_documents.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>

#include "base/desktop_entry.h"
#include "base/file.h"
#include "base/paths.h"
#include "base/url.h"

namespace fs = std::filesystem;

namespace cutefish::shell {

namespace {

constexpr std::string_view kFileName = "recently-used.xbel";
// GTK saves the file through a temporary one it renames: one refresh for the
// burst of events.
constexpr std::chrono::milliseconds kDebounce(200);

std::string lowered(std::string_view text)
{
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    return result;
}

// The XML entities and character references the file can hold.
std::string unescaped(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '&') {
            result += text[i];
            continue;
        }
        const size_t end = text.find(';', i);
        if (end == std::string_view::npos) {
            result += text.substr(i);
            break;
        }
        const std::string_view name = text.substr(i + 1, end - i - 1);
        if (name == "amp")
            result += '&';
        else if (name == "lt")
            result += '<';
        else if (name == "gt")
            result += '>';
        else if (name == "quot")
            result += '"';
        else if (name == "apos")
            result += '\'';
        else if (name.size() > 1 && name[0] == '#') {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const std::string digits(name.substr(hex ? 2 : 1));
            char *parsed = nullptr;
            const unsigned long code = std::strtoul(digits.c_str(), &parsed, hex ? 16 : 10);
            if (digits.empty() || *parsed || code == 0 || code > 0x10ffff) {
                result += text.substr(i, end - i + 1);
            } else if (code < 0x80) {
                result += char(code);
            } else if (code < 0x800) {
                result += char(0xc0 | (code >> 6));
                result += char(0x80 | (code & 0x3f));
            } else if (code < 0x10000) {
                result += char(0xe0 | (code >> 12));
                result += char(0x80 | ((code >> 6) & 0x3f));
                result += char(0x80 | (code & 0x3f));
            } else {
                result += char(0xf0 | (code >> 18));
                result += char(0x80 | ((code >> 12) & 0x3f));
                result += char(0x80 | ((code >> 6) & 0x3f));
                result += char(0x80 | (code & 0x3f));
            }
        } else {
            result += text.substr(i, end - i + 1);
        }
        i = end;
    }
    return result;
}

// The value of `name` in the start tag `tag`, unescaped.
std::optional<std::string> attribute(std::string_view tag, std::string_view name)
{
    size_t from = 0;
    while (true) {
        const size_t at = tag.find(name, from);
        if (at == std::string_view::npos)
            return std::nullopt;
        from = at + name.size();
        // The whole name: after a space, before `=`.
        if (at == 0 || !std::isspace((unsigned char)tag[at - 1]))
            continue;
        size_t i = from;
        while (i < tag.size() && std::isspace((unsigned char)tag[i]))
            ++i;
        if (i >= tag.size() || tag[i] != '=')
            continue;
        ++i;
        while (i < tag.size() && std::isspace((unsigned char)tag[i]))
            ++i;
        if (i >= tag.size() || (tag[i] != '"' && tag[i] != '\''))
            return std::nullopt;
        const char quote = tag[i];
        const size_t end = tag.find(quote, i + 1);
        if (end == std::string_view::npos)
            return std::nullopt;
        return unescaped(tag.substr(i + 1, end - i - 1));
    }
}

// Each start tag named `name` in `text`, without the `<` and `>`.
template<typename Each>
void forEachTag(std::string_view text, std::string_view name, Each each)
{
    const std::string open = "<" + std::string(name);
    size_t from = 0;
    while (true) {
        const size_t at = text.find(open, from);
        if (at == std::string_view::npos)
            return;
        const size_t after = at + open.size();
        if (after >= text.size())
            return;
        const size_t end = text.find('>', after);
        if (end == std::string_view::npos)
            return;
        from = end + 1;
        if (!std::isspace((unsigned char)text[after]) && text[after] != '/' && text[after] != '>')
            continue;
        each(text.substr(at + 1, end - at - 1));
    }
}

// The program of an Exec line, without its directory: `'rscode %u'` is `rscode`.
std::string program(std::string_view exec)
{
    // GTK writes the whole command in single quotes.
    if (exec.size() >= 2 && exec.front() == '\'' && exec.back() == '\'')
        exec = exec.substr(1, exec.size() - 2);
    const std::vector<std::string> command = base::DesktopEntry::parseExec(std::string(exec));
    if (command.empty())
        return {};
    return lowered(fs::path(command.front()).filename().string());
}

} // namespace

RecentDocuments::RecentDocuments(std::string file)
    : m_file(file.empty() ? base::paths::dataHome() + "/" + std::string(kFileName) : std::move(file))
{
    m_debounce.setSingleShot(true);
    m_debounce.onTimeout = [this] { refresh(); };
    const fs::path path(m_file);
    const std::string name = path.filename().string();
    m_watch = base::FileWatch::directory(path.parent_path().string(), [this, name](const std::string &changedName) {
        if ((changedName.empty() || changedName == name) && !m_debounce.isActive())
            m_debounce.start(kDebounce);
    });
    refresh();
}

RecentDocuments::~RecentDocuments() = default;

void RecentDocuments::refresh()
{
    if (m_load.isPending()) {
        m_pending = true;
        return;
    }
    m_load = base::runInThread([file = m_file] { return load(file); }, [this](std::vector<Document> documents) {
        m_documents = std::move(documents);
        changed();
        if (std::exchange(m_pending, false))
            refresh();
    });
}

std::vector<RecentDocuments::Document> RecentDocuments::parse(std::string_view xbel)
{
    std::vector<Document> documents;
    size_t from = 0;
    while (true) {
        const size_t at = xbel.find("<bookmark", from);
        if (at == std::string_view::npos)
            break;
        const size_t tagEnd = xbel.find('>', at);
        if (tagEnd == std::string_view::npos)
            break;
        const char next = at + 9 < xbel.size() ? xbel[at + 9] : '\0';
        if (!std::isspace((unsigned char)next)) {
            from = at + 9;
            continue;
        }
        const std::string_view tag = xbel.substr(at + 1, tagEnd - at - 1);
        size_t end = tag.back() == '/' ? tagEnd : xbel.find("</bookmark>", tagEnd);
        if (end == std::string_view::npos)
            end = xbel.size();
        const std::string_view body = xbel.substr(tagEnd + 1, end - tagEnd - 1);
        from = end;

        const std::optional<std::string> href = attribute(tag, "href");
        if (!href)
            continue;
        const std::optional<std::string> path = base::url::toLocalFile(*href);
        if (!path || path->empty())
            continue;
        Document document;
        document.path = *path;
        document.modified = attribute(tag, "modified").value_or(std::string());
        forEachTag(body, "mime:mime-type", [&](std::string_view mime) {
            if (document.mimeType.empty())
                document.mimeType = attribute(mime, "type").value_or(std::string());
        });
        forEachTag(body, "bookmark:application", [&](std::string_view application) {
            Application entry;
            entry.name = attribute(application, "name").value_or(std::string());
            entry.exec = attribute(application, "exec").value_or(std::string());
            entry.modified = attribute(application, "modified").value_or(document.modified);
            if (!entry.name.empty() || !entry.exec.empty())
                document.applications.push_back(std::move(entry));
        });
        documents.push_back(std::move(document));
    }
    return documents;
}

std::vector<RecentDocuments::Document> RecentDocuments::load(const std::string &file)
{
    const std::optional<std::string> contents = base::file::read(file);
    if (!contents)
        return {};
    std::vector<Document> documents = parse(*contents);
    std::erase_if(documents, [](const Document &document) {
        std::error_code error;
        return !fs::exists(document.path, error);
    });
    return documents;
}

bool RecentDocuments::matches(const Application &application, const base::DesktopEntry &entry)
{
    std::vector<std::string> names;
    auto add = [&names](std::string_view name) {
        if (!name.empty())
            names.push_back(lowered(name));
    };
    std::string id = entry.id;
    if (id.ends_with(".desktop"))
        id.resize(id.size() - 8);
    add(id);
    // `com.example.Editor` is also `editor`.
    if (const size_t dot = id.rfind('.'); dot != std::string::npos)
        add(std::string_view(id).substr(dot + 1));
    add(entry.name);
    add(entry.startupWMClass);
    add(program(entry.exec));

    const std::string name = lowered(application.name);
    const std::string executable = program(application.exec);
    return std::any_of(names.begin(), names.end(), [&](const std::string &candidate) {
        return candidate == name || candidate == executable;
    });
}

std::vector<const RecentDocuments::Document *> RecentDocuments::forApplication(const base::DesktopEntry &entry,
                                                                               size_t limit) const
{
    std::vector<std::pair<std::string, const Document *>> used;
    for (const Document &document : m_documents) {
        for (const Application &application : document.applications) {
            if (matches(application, entry)) {
                used.emplace_back(application.modified, &document);
                break;
            }
        }
    }
    std::stable_sort(used.begin(), used.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::vector<const Document *> result;
    for (const auto &[modified, document] : used) {
        if (result.size() >= limit)
            break;
        result.push_back(document);
    }
    return result;
}

} // namespace cutefish::shell
