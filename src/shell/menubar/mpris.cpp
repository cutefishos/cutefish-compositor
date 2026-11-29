// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/mpris.h"

#include <algorithm>
#include <cmath>

#include "base/strings.h"

namespace cutefish::shell {

namespace dbus = base::dbus;

static constexpr const char *kPrefix = "org.mpris.MediaPlayer2.";
static constexpr const char *kPath = "/org/mpris/MediaPlayer2";
static constexpr const char *kRootInterface = "org.mpris.MediaPlayer2";
static constexpr const char *kPlayerInterface = "org.mpris.MediaPlayer2.Player";

// How often the position clock is set right again against the player, while
// the track plays and something asks for the position.
constexpr std::chrono::seconds kPositionPollInterval {2};

MprisPlayer::MprisPlayer(dbus::Connection *bus, std::string service)
    : m_bus(bus)
    , m_service(std::move(service))
    , m_root(bus, m_service, kPath, kRootInterface)
    , m_player(bus, m_service, kPath, kPlayerInterface)
    , m_sender(bus, m_service)
{
    if (m_bus) {
        dbus::MatchRule rule;
        rule.sender = m_service;
        rule.path = kPath;
        rule.interface = "org.freedesktop.DBus.Properties";
        rule.member = "PropertiesChanged";
        m_matches.push_back(m_bus->subscribe(rule, [this](const dbus::Message &message) {
            std::string interface;
            dbus::VariantMap changed;
            std::vector<std::string> invalidated;
            if (!m_sender.accepts(message) || !message.read(interface, changed, invalidated))
                return;
            if (interface != kRootInterface && interface != kPlayerInterface)
                return;
            apply(interface, changed);
            if (!invalidated.empty())
                load(interface);
        }));
        // Seeked, the player's own word on where it is. It follows a seek of
        // ours, one made in the player itself, and anything the position
        // clock cannot have guessed: without it every seek of ours would
        // leave the panel showing the place asked for while the player plays
        // at the place it went to.
        dbus::MatchRule seeked;
        seeked.sender = m_service;
        seeked.path = kPath;
        seeked.interface = kPlayerInterface;
        seeked.member = "Seeked";
        m_matches.push_back(m_bus->subscribe(seeked, [this](const dbus::Message &message) {
            if (!m_sender.accepts(message))
                return;
            // x by the spec; some players say d.
            double seconds = -1;
            if (const auto position = message.argument<int64_t>())
                seconds = double(*position) / 1e6;
            else if (const auto asDouble = message.argument<double>())
                seconds = *asDouble;
            if (seconds < 0)
                return;
            m_basePosition = seconds;
            m_baseTime = std::chrono::steady_clock::now();
            changed();
        }));
    }
    load(kRootInterface);
    load(kPlayerInterface);
}

MprisPlayer::~MprisPlayer() = default;

void MprisPlayer::load(const std::string &interface)
{
    const dbus::Proxy &proxy = interface == kRootInterface ? m_root : m_player;
    m_calls.track([&](std::function<void()> finished) {
        return proxy.getAllAsync([this, interface, finished](const dbus::Reply &reply) {
            if (interface == kRootInterface)
                m_rootReady = true;
            else
                m_playerReady = true;
            apply(interface, reply.value<dbus::VariantMap>().value_or(dbus::VariantMap()));
            finished();
        });
    });
}

static std::string stringOf(const dbus::VariantMap &properties, const char *name);
static std::string trackIdOf(const dbus::VariantMap &metadata);

void MprisPlayer::apply(const std::string &interface, const dbus::VariantMap &properties)
{
    const bool root = interface == kRootInterface;
    dbus::VariantMap &stored = root ? m_rootProperties : m_playerProperties;
    const PlaybackStatus status = playbackStatus();
    const double before = position();
    const std::string track = trackIdOf(m_metadata) + stringOf(m_metadata, "xesam:title");
    bool positioned = false;
    for (const auto &[name, value] : properties) {
        stored[name] = value;
        if (!root && name == "Metadata")
            m_metadata = value.value<dbus::VariantMap>();
        if (!root && name == "Position") {
            m_basePosition = double(value.value<int64_t>()) / 1e6;
            m_baseTime = std::chrono::steady_clock::now();
            positioned = true;
        }
    }
    if (!root && !positioned) {
        // A new track starts at its beginning; a pause or play keeps the
        // place reached.
        const std::string now = trackIdOf(m_metadata) + stringOf(m_metadata, "xesam:title");
        m_basePosition = now != track ? 0 : before;
        m_baseTime = std::chrono::steady_clock::now();
    }
    changed();
    if (playbackStatus() != status)
        playbackStatusChanged();
}

static std::string stringOf(const dbus::VariantMap &properties, const char *name)
{
    const auto it = properties.find(name);
    return it == properties.end() ? std::string() : it->second.value<std::string>();
}

// mpris:trackid, as the player wrote it: an object path by the spec, a plain
// string by a few.
static std::string trackIdOf(const dbus::VariantMap &metadata)
{
    const auto it = metadata.find("mpris:trackid");
    if (it == metadata.end())
        return {};
    if (const auto path = it->second.get<dbus::ObjectPath>())
        return path->path;
    return it->second.get<std::string>().value_or(std::string());
}

static bool flagOf(const dbus::VariantMap &properties, const char *name, bool fallback)
{
    const auto it = properties.find(name);
    return it == properties.end() ? fallback : it->second.value<bool>(fallback);
}

std::string MprisPlayer::identity() const
{
    return stringOf(m_rootProperties, "Identity");
}

MprisPlayer::PlaybackStatus MprisPlayer::playbackStatus() const
{
    const std::string status = stringOf(m_playerProperties, "PlaybackStatus");
    if (status == "Playing")
        return PlaybackStatus::Playing;
    if (status == "Paused")
        return PlaybackStatus::Paused;
    return PlaybackStatus::Stopped;
}

bool MprisPlayer::playerFlag(const char *name, bool fallback) const
{
    return flagOf(m_playerProperties, name, fallback);
}

bool MprisPlayer::canControl() const
{
    return playerFlag("CanControl");
}

bool MprisPlayer::canGoNext() const
{
    return playerFlag("CanGoNext");
}

bool MprisPlayer::canGoPrevious() const
{
    return playerFlag("CanGoPrevious");
}

bool MprisPlayer::canPlay() const
{
    return playerFlag("CanPlay");
}

bool MprisPlayer::canPause() const
{
    return playerFlag("CanPause");
}

bool MprisPlayer::canSeek() const
{
    return playerFlag("CanSeek");
}

std::string MprisPlayer::title() const
{
    return stringOf(m_metadata, "xesam:title");
}

std::string MprisPlayer::artist() const
{
    const auto it = m_metadata.find("xesam:artist");
    if (it == m_metadata.end())
        return {};
    // A list by the spec; some players send one string.
    if (auto artists = it->second.get<std::vector<std::string>>())
        return base::strings::join(*artists, ", ");
    return it->second.value<std::string>();
}

std::string MprisPlayer::artUrl() const
{
    return stringOf(m_metadata, "mpris:artUrl");
}

double MprisPlayer::length() const
{
    const auto it = m_metadata.find("mpris:length");
    if (it == m_metadata.end())
        return 0;
    // Microseconds, as a signed or an unsigned 64-bit number by the player.
    if (auto signedValue = it->second.get<int64_t>())
        return double(*signedValue) / 1e6;
    if (auto unsignedValue = it->second.get<uint64_t>())
        return double(*unsignedValue) / 1e6;
    return 0;
}

void MprisPlayer::seekTo(double seconds)
{
    if (!canControl() || !canSeek() || !std::isfinite(seconds))
        return;
    const double total = length();
    const double target = total > 0 ? std::clamp(seconds, 0.0, total) : std::max(0.0, seconds);
    // SetPosition names the place in the track itself. A Seek counts the
    // offset from wherever the player is, which the position clock can only
    // estimate: every estimate a bit off would land every seek beside the
    // place asked for, VLC's and Chrome's and Firefox's alike. A player that
    // does not take SetPosition - or names no track to set it on - is asked
    // with a Seek by the difference instead, and its Seeked sets the clock
    // right once it has moved.
    const std::string trackId = trackIdOf(m_metadata);
    if (!trackId.empty()) {
        m_calls.track([&](std::function<void()> finished) {
            return m_player.callAsync("SetPosition",
                                      [this, target, finished](const dbus::Reply &reply) {
                                          if (reply.isError())
                                              m_player.send("Seek",
                                                            int64_t(std::llround((target - position()) * 1e6)));
                                          finished();
                                      },
                                      dbus::ObjectPath{trackId}, int64_t(std::llround(target * 1e6)));
        });
    } else {
        m_player.send("Seek", int64_t(std::llround((target - position()) * 1e6)));
    }
    // The clock runs from the place asked for until the player's Seeked, or
    // the next poll, says where the track really is now.
    ++m_pollGeneration;
    m_basePosition = target;
    m_baseTime = std::chrono::steady_clock::now();
}

double MprisPlayer::rate() const
{
    const auto it = m_playerProperties.find("Rate");
    if (it == m_playerProperties.end())
        return 1;
    const double rate = it->second.get<double>().value_or(1);
    return rate > 0 ? rate : 1;
}

double MprisPlayer::position() const
{
    pollPosition();
    double position = m_basePosition;
    if (playbackStatus() == PlaybackStatus::Playing)
        position += std::chrono::duration<double>(std::chrono::steady_clock::now() - m_baseTime).count()
                * rate();
    const double total = length();
    return total > 0 ? std::min(position, total) : position;
}

void MprisPlayer::pollPosition() const
{
    if (m_positionPending || !isReady() || playbackStatus() != PlaybackStatus::Playing
        || std::chrono::steady_clock::now() - m_pollAt < kPositionPollInterval)
        return;
    m_pollAt = std::chrono::steady_clock::now();
    m_positionPending = true;
    const uint64_t generation = m_pollGeneration;
    // Tracked, so a reply outliving the player never reaches it.
    m_calls.track([&](std::function<void()> finished) {
        return m_player.getPropertyAsync("Position",
                                         [this, generation, finished](const dbus::Reply &reply) {
                                             m_positionPending = false;
                                             finished();
                                             // A seek went out while this was on its way: the
                                             // player's Seeked, or the next ask, says where
                                             // things stand now.
                                             if (generation != m_pollGeneration)
                                                 return;
                                             std::optional<int64_t> position;
                                             if (!reply.isError())
                                                 if (const auto value = reply.value<dbus::Variant>())
                                                     position = value->get<int64_t>();
                                             if (!position || *position < 0)
                                                 return;
                                             m_basePosition = double(*position) / 1e6;
                                             m_baseTime = std::chrono::steady_clock::now();
                                             changed();
                                         });
    });
}

void MprisPlayer::callPlayer(const char *method)
{
    if (canControl())
        m_player.send(method);
}

void MprisPlayer::play()
{
    callPlayer("Play");
}

void MprisPlayer::pause()
{
    callPlayer("Pause");
}

void MprisPlayer::playPause()
{
    callPlayer("PlayPause");
}

void MprisPlayer::stop()
{
    callPlayer("Stop");
}

void MprisPlayer::next()
{
    callPlayer("Next");
}

void MprisPlayer::previous()
{
    callPlayer("Previous");
}

static bool playing(const MprisPlayer &player)
{
    return player.playbackStatus() == MprisPlayer::PlaybackStatus::Playing;
}

MprisManager::MprisManager(dbus::Connection *bus)
    : m_bus(bus)
{
    if (!m_bus)
        return;

    dbus::MatchRule rule;
    rule.sender = "org.freedesktop.DBus";
    rule.path = "/org/freedesktop/DBus";
    rule.interface = "org.freedesktop.DBus";
    rule.member = "NameOwnerChanged";
    m_nameOwnerChanged = m_bus->subscribe(rule, [this](const dbus::Message &message) {
        std::string name, oldOwner, newOwner;
        if (!message.read(name, oldOwner, newOwner) || !name.starts_with(kPrefix))
            return;
        if (oldOwner.empty())
            add(name);
        else if (newOwner.empty())
            remove(name);
    });

    const dbus::Proxy daemon(m_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus");
    m_calls.track([&](std::function<void()> finished) {
        return daemon.callAsync("ListNames", [this, finished](const dbus::Reply &reply) {
            for (const std::string &name : reply.value<std::vector<std::string>>().value_or(std::vector<std::string>())) {
                if (name.starts_with(kPrefix))
                    add(name);
            }
            finished();
        });
    });
}

MprisManager::~MprisManager() = default;

std::string MprisManager::currentService() const
{
    return m_current ? m_current->service() : std::string();
}

std::vector<std::string> MprisManager::availableServices() const
{
    std::vector<const Entry *> others;
    for (const Entry &entry : m_entries) {
        if (entry.player != m_current)
            others.push_back(&entry);
    }
    std::sort(others.begin(), others.end(), [](const Entry *a, const Entry *b) { return a->active > b->active; });

    std::vector<std::string> services;
    if (present(m_current))
        services.push_back(m_current->service());
    for (const Entry *entry : others)
        services.push_back(entry->player->service());
    return services;
}

MprisManager::Entry *MprisManager::entry(const std::string &service)
{
    const auto found = std::find_if(m_entries.begin(), m_entries.end(),
                                    [&service](const Entry &entry) { return entry.player->service() == service; });
    return found == m_entries.end() ? nullptr : &*found;
}

bool MprisManager::present(const std::shared_ptr<MprisPlayer> &player) const
{
    return player && std::any_of(m_entries.begin(), m_entries.end(),
                                 [&player](const Entry &entry) { return entry.player == player; });
}

void MprisManager::add(const std::string &service)
{
    if (Entry *known = entry(service)) {
        known->active = ++m_clock;
        return;
    }

    Entry added;
    added.player = std::make_shared<MprisPlayer>(m_bus, service);
    added.active = ++m_clock;
    added.statusChanged = added.player->playbackStatusChanged.connect([this, service] { statusChanged(service); });
    m_entries.push_back(std::move(added));

    if (!m_current || !playing(*m_current))
        show(m_entries.back().player);
}

void MprisManager::remove(const std::string &service)
{
    std::erase_if(m_entries, [&service](const Entry &entry) { return entry.player->service() == service; });
    if (m_current && m_current->service() == service)
        show(choose());
}

void MprisManager::statusChanged(const std::string &service)
{
    Entry *changed = entry(service);
    if (!changed)
        return;

    if (playing(*changed->player))
        changed->active = ++m_clock;
    show(choose());
}

std::shared_ptr<MprisPlayer> MprisManager::choose() const
{
    if (present(m_current) && playing(*m_current))
        return m_current;

    const Entry *latestPlaying = nullptr;
    const Entry *latest = nullptr;
    for (const Entry &entry : m_entries) {
        if (playing(*entry.player) && (!latestPlaying || entry.active > latestPlaying->active))
            latestPlaying = &entry;
        if (!latest || entry.active > latest->active)
            latest = &entry;
    }

    if (latestPlaying)
        return latestPlaying->player;
    if (present(m_current))
        return m_current;
    return latest ? latest->player : nullptr;
}

void MprisManager::show(std::shared_ptr<MprisPlayer> player)
{
    if (player == m_current)
        return;

    m_current = std::move(player);
    m_currentSubscription = m_current ? m_current->changed.connect([this] { currentPlayerChanged(); })
                                      : base::Subscription();
    currentChanged();
}

} // namespace cutefish::shell
