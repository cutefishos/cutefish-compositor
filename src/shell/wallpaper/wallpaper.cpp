// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/wallpaper/wallpaper.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <ctime>
#include <filesystem>

#include <cutefish/wallpaper/heic_asset.h>

#include "base/file_watcher.h"
#include "base/paths.h"
#include "base/settings.h"
#include "base/timer.h"
#include "session/session_controller.h"
#include "base/strings.h"
#include "base/url.h"
#include "compositor/capture_source.h"
#include "compositor/compositor.h"
#include "core/preferences.h"
#include "cutefish/appearance/appearance.h"
#include "render/renderer.h"
#include "ui/theme.h"
#include "scene/node.h"
#include "scene/wallpaper_node.h"
#include "wm/overview/overview_controller.h"
#include "wm/window.h"
#include "wm/window_manager.h"

namespace cutefish::shell {

static const char kDefaultWallpaper[] = "/usr/share/backgrounds/cutefishos/default.jpg";
static const char kDefaultBackgroundColor[] = "#2B8ADA";
static constexpr render::Color kBlack {0, 0, 0, 1};
static constexpr size_t kMaxSamples = 8;

// Alpha first; invalid otherwise.
static std::optional<ui::Color> parseColor(std::string_view text)
{
    if (text.empty() || text.front() != '#')
        return std::nullopt;
    text.remove_prefix(1);
    const std::optional<uint64_t> value = base::strings::toNumber<uint64_t>(text, 16);
    if (!value || text.find_first_of("+-") != std::string_view::npos)
        return std::nullopt;
    switch (text.size()) {
    case 3:
        return ui::Color {uint8_t(((*value >> 8) & 0xf) * 17), uint8_t(((*value >> 4) & 0xf) * 17),
                          uint8_t((*value & 0xf) * 17), 255};
    case 6:
        return ui::Color::rgb(uint32_t(*value));
    case 8:
        return ui::Color::fromArgb(uint32_t(*value));
    default:
        return std::nullopt;
    }
}

// The desktop is opaque, so a translucent colour goes over its black.
static render::Color opaqueColor(const ui::Color &color)
{
    const float alpha = color.a / 255.0f;
    return {color.r / 255.0f * alpha, color.g / 255.0f * alpha, color.b / 255.0f * alpha, 1};
}

static std::string localFile(const std::string &setting)
{
    return base::url::toLocalFile(setting).value_or(setting);
}

class Wallpaper::CaptureNode final : public scene::Node
{
public:
    CaptureNode(const scene::WallpaperNode *wallpaper, wm::WindowManager *manager)
        : Node("desktop-capture")
        , m_wallpaper(wallpaper)
        , m_manager(manager)
    {
    }

    void setDesktop(uint64_t window) { m_desktop = window; }

    void render(render::Renderer &renderer) const override
    {
        m_wallpaper->render(renderer);
        const wm::Window *desktop = m_manager && m_desktop ? m_manager->windowById(m_desktop) : nullptr;
        if (desktop && desktop->node())
            desktop->node()->render(renderer);
    }

    bool acceptsInput(const base::PointF &) const override { return false; }

private:
    const scene::WallpaperNode *m_wallpaper;
    wm::WindowManager *m_manager;
    uint64_t m_desktop = 0;
};

struct Wallpaper::Screen {
    Shell::Output output;
    base::Size device;
    int barRows = 0;
    scene::WallpaperNode *node = nullptr;
    // When there is no scene to put it in.
    std::unique_ptr<scene::WallpaperNode> ownedNode;
    std::unique_ptr<CaptureNode> captureNode;
    std::shared_ptr<compositor::CaptureSource> captureSource;

    std::string pendingPath;
    base::Size pendingSize;
    std::shared_ptr<void> request;
    // A decode again, for a strip of the bar's new height.
    std::shared_ptr<void> restrip;
    bool pendingDone = false;
    std::shared_ptr<scene::WallpaperPicture> pendingPicture;
    base::Job sampling;
    std::string shownPath;
    base::Size shownSize;
    bool showingImage = false;
    bool showingColor = false;
};

struct Wallpaper::Phases {
    explicit Phases(cutefish::wallpaper::Asset registered) : asset(std::move(registered)) {}
    cutefish::wallpaper::Asset asset;
    std::string current;
    base::FileWatch location, files;
    std::unique_ptr<base::Timer> clock;
};

Wallpaper::Wallpaper(Shell *shell, std::string cacheDirectory, std::string servicesSettings,
                     std::string managedRoot)
    : m_shell(shell)
    , m_cache(std::move(cacheDirectory))
    , m_servicesSettings(servicesSettings.empty() ? preferencesFile("services") : std::move(servicesSettings))
    , m_managedRoot(managedRoot.empty() ? base::paths::dataHome() + "/backgrounds/cutefish/user/medusa-heic"
                                        : std::move(managedRoot))
{
    m_outputsChanged = m_shell->outputsChanged.connect([this] { updateOutputs(); });
    m_themeChanged = ui::Theme::changed().connect([this] {
        refreshPhase();
        updateGradient();
    });
    updateOutputs();
    if (m_shell->bus()) {
        m_ownAppearance = std::make_unique<appearance::Appearance>();
        followAppearance(m_ownAppearance.get());
    }
}

Wallpaper::~Wallpaper()
{
    followSession(nullptr);
    m_phases.reset();
    m_appearanceChanged.reset();
    m_outputsChanged.reset();
    m_themeChanged.reset();
    if (wm::WindowManager *manager = m_shell->windowManager())
        manager->overview()->setWallpaperNodes({});
    for (const std::unique_ptr<Screen> &screen : m_screens) {
        if (screen->captureSource) {
            screen->captureSource->node = nullptr;
            screen->captureSource->active = false;
        }
        if (!screen->ownedNode && screen->node->parent())
            screen->node->parent()->removeChild(screen->node);
    }
    m_screens.clear();
}

void Wallpaper::followSession(session::SessionController *session)
{
    if (m_session == session)
        return;
    if (m_session) {
        m_session->removeObserver(this);
        if (auto *secure = m_session->secureContainer())
            secure->setPictureLoader({});
    }
    m_session = session;
    if (!session)
        return;
    if (auto *secure = session->secureContainer()) {
        secure->setPictureLoader([this](const std::string &path, const base::Size &size,
                                        const base::Size &deviceSize, auto done) {
            return loadPicture(path, size, deviceSize, std::move(done));
        });
        if (m_phases)
            secure->refreshSharedPicture(m_selection.path, m_background.path, m_servicesSettings);
    }
    onSessionSleepingChanged(session->isSleeping());
    session->addObserver(this);
}

void Wallpaper::onSessionSleepingChanged(bool sleeping)
{
    m_sleeping = sleeping;
    if (!m_phases)
        return;
    if (sleeping) {
        if (m_phases->clock)
            m_phases->clock->stop();
    } else {
        refreshPhase();
    }
}

void Wallpaper::onSessionStateChanged(session::SessionState state)
{
    if (!m_phases || !m_session || m_sleeping || state == session::SessionState::Login)
        return;
    if (state == session::SessionState::Locking || state == session::SessionState::Locked) {
        refreshPhase();
        if (auto *secure = m_session->secureContainer())
            secure->refreshSharedPicture(m_selection.path, m_background.path, m_servicesSettings);
    }
}

void Wallpaper::followAppearance(appearance::Appearance *appearance)
{
    m_appearanceChanged.reset();
    m_appearance = appearance;
    if (!m_appearance)
        return;
    m_appearanceChanged = m_appearance->changed.connect([this] { reloadAppearance(); });
    reloadAppearance();
}

void Wallpaper::reloadAppearance()
{
    // Until the service answers, its settings file names what it will; one
    // that goes away leaves the desktop as it is.
    if (!m_appearance->isAvailable()) {
        if (!m_hasBackground)
            readServicesSettings();
        return;
    }
    m_settingsJob.cancel();
    Background background;
    background.type = m_appearance->backgroundType();
    background.path = localFile(m_appearance->wallpaper());
    background.color = parseColor(m_appearance->backgroundColor()).value_or(ui::Color {0, 0, 0, 255});
    setBackground(background);
}

void Wallpaper::readServicesSettings()
{
    if (m_settingsJob.isPending())
        return;
    m_settingsJob = base::ThreadPool::global().run(
            [path = m_servicesSettings] {
                const base::Settings settings(path);
                Background background;
                background.type = int(settings.intValue("Appearance/BackgroundType", 0));
                background.path = localFile(settings.stringValue("Appearance/Wallpaper", kDefaultWallpaper));
                background.color =
                        parseColor(settings.stringValue("Appearance/BackgroundColor", kDefaultBackgroundColor))
                                .value_or(ui::Color {0, 0, 0, 255});
                return background;
            },
            [this](Background background) {
                // A background given meanwhile, by the service or directly, wins.
                if (!m_hasBackground)
                    setBackground(background);
            });
}

void Wallpaper::setBackground(const Background &background)
{
    if (m_hasBackground && background == m_selection)
        return;
    m_hasBackground = true;
    m_selection = background;
    m_phases.reset();
    if (background.type == 0) {
        if (auto asset = cutefish::wallpaper::Asset::load(background.path, m_managedRoot)) {
            m_phases = std::make_unique<Phases>(std::move(*asset));
            if (auto *loop = base::EventLoop::current()) {
                if (m_phases->asset.needsClock()) {
                    m_phases->clock = std::make_unique<base::Timer>(loop);
                    m_phases->clock->onTimeout = [this] { refreshPhase(); };
                }
                if (!m_phases->asset.solar.empty())
                    m_phases->location = base::FileWatch::file(preferencesFile("wallpaper"),
                                                               [this] { refreshPhase(); }, loop);
                const auto dir = std::filesystem::path(background.path).parent_path().string();
                m_phases->files = base::FileWatch::directory(dir, [this](const std::string &name) {
                    // A phase that previously failed to decode may now be readable.
                    if (!m_sleeping && m_phases && m_background.path == m_selection.path
                        && name == std::filesystem::path(m_phases->current).filename())
                        m_phases->current.clear();
                    refreshPhase();
                }, loop);
            }
            refreshPhase(true);
            return;
        }
    }
    applyPhase(background, true);
}

void Wallpaper::refreshPhase(bool force)
{
    if (!m_phases || (m_sleeping && !force))
        return;
    // Session-owned timers and file watches exist only for a registered asset.
    // Re-read local civil time and the timezone; never request network location.
    std::optional<std::pair<double, double>> latLon;
    if (!m_phases->asset.solar.empty()) {
        const base::Settings settings(preferencesFile("wallpaper"));
        const double lat = settings.doubleValue("WallpaperSolar/Latitude", 999);
        const double lon = settings.doubleValue("WallpaperSolar/Longitude", 999);
        if (std::abs(lat) <= 90 && std::abs(lon) <= 180)
            latLon.emplace(lat, lon);
    }
    ::tzset();
    const std::string phase = m_phases->asset.select(std::time(nullptr), ui::Theme::current().darkMode, latLon);
    if (m_phases->clock && !m_sleeping && !m_phases->clock->isActive())
        m_phases->clock->start(std::chrono::minutes(1));
    if (!force && phase == m_phases->current)
        return;
    m_phases->current = phase;
    Background next = m_selection;
    next.path = phase;
    applyPhase(next, force);
}

void Wallpaper::applyPhase(const Background &background, bool force)
{
    if (!force && m_background == background)
        return;
    m_background = background;
    for (const std::unique_ptr<Screen> &screen : m_screens)
        reload(*screen);
    if (m_session && m_session->secureContainer())
        m_session->secureContainer()->refreshSharedPicture(
                m_phases ? m_selection.path : std::string(), m_background.path, m_servicesSettings);
    backgroundChanged();
}

void Wallpaper::updateOutputs()
{
    const std::vector<Shell::Output> &outputs = m_shell->outputs();
    std::erase_if(m_screens, [&](const std::unique_ptr<Screen> &screen) {
        const bool gone = std::none_of(outputs.begin(), outputs.end(), [&](const Shell::Output &output) {
            return output.name == screen->output.name;
        });
        if (!gone)
            return false;
        if (screen->captureSource) {
            screen->captureSource->node = nullptr;
            screen->captureSource->active = false;
            screen->captureSource->changed();
        }
        if (!screen->ownedNode && screen->node->parent())
            screen->node->parent()->removeChild(screen->node);
        return true;
    });

    scene::Node *container = m_shell->compositor() ? m_shell->compositor()->surfaceContainer() : nullptr;
    std::vector<Screen *> changed;
    for (const Shell::Output &output : outputs) {
        auto it = std::find_if(m_screens.begin(), m_screens.end(), [&](const std::unique_ptr<Screen> &screen) {
            return screen->output.name == output.name;
        });
        Screen *screen = it != m_screens.end() ? it->get() : nullptr;
        const bool fresh = !screen;
        if (fresh) {
            screen = m_screens.emplace_back(std::make_unique<Screen>()).get();
            auto node = std::make_unique<scene::WallpaperNode>();
            if (container) {
                screen->node = static_cast<scene::WallpaperNode *>(container->addChild(std::move(node)));
                // Under everything the window manager stacks: the desktop
                // layer's own bottom.
                container->lower(screen->node);
            } else {
                screen->ownedNode = std::move(node);
                screen->node = screen->ownedNode.get();
            }
            screen->node->setColor(kBlack);
            screen->captureNode = std::make_unique<CaptureNode>(screen->node, m_shell->windowManager());
        }
        const int barRows = barRowsFor(output.bounds.size(), output.pixelSize);
        const bool reloads = fresh || output.pixelSize != screen->device || barRows != screen->barRows
                || output.primary != screen->output.primary;
        screen->output = output;
        screen->device = output.pixelSize;
        screen->barRows = barRows;
        screen->node->setGeometry(output.bounds);
        screen->captureNode->setGeometry(output.bounds);
        if (reloads)
            changed.push_back(screen);
    }
    for (Screen *screen : changed)
        reload(*screen);
    updateGradient();

    if (wm::WindowManager *manager = m_shell->windowManager())
        manager->overview()->setWallpaperNodes(nodes());
    updateShownPictures();
}

void Wallpaper::reload(Screen &screen)
{
    screen.request.reset();
    screen.restrip.reset();
    screen.sampling.cancel();
    screen.pendingDone = false;
    screen.pendingPicture.reset();
    if (!m_hasBackground)
        return;

    const Background &background = m_background;
    if (background.type != 0) {
        screen.pendingPath.clear();
        screen.pendingSize = {};
        screen.shownPath.clear();
        screen.shownSize = {};
        screen.showingImage = false;
        screen.showingColor = true;
        screen.node->setPicture(nullptr);
        screen.node->setColor(opaqueColor(background.color));
        if (screen.output.primary)
            publish(true, BarBackdrop::styleForSample(BarBackdrop::sampleColor(background.color)));
        updateGradient();
        updateShownPictures();
        return;
    }
    if (screen.device.isEmpty())
        return;

    screen.pendingPath = background.path;
    screen.pendingSize = screen.device;
    if (screen.pendingPath != screen.shownPath || screen.pendingSize != screen.shownSize) {
        updateShownPictures();
        screen.request = m_cache.loadPicture(
                screen.pendingPath, screen.pendingSize, screen.barRows,
                [this, &screen](const std::shared_ptr<scene::WallpaperPicture> &picture) { decoded(screen, picture); });
        return;
    }
    tryCommit(screen);
}

int Wallpaper::barRowsFor(const base::Size &size, const base::Size &deviceSize)
{
    return int(std::lround(double(BarBackdrop::kBarHeight) * deviceSize.height() / std::max(1, size.height())));
}

std::shared_ptr<void> Wallpaper::loadPicture(const std::string &path, const base::Size &size,
                                             const base::Size &deviceSize, WallpaperCache::PictureDone done)
{
    const int rows = barRowsFor(size, deviceSize);
    std::error_code equivalentError;
    const bool sameCover = path == m_selection.path
            || (m_phases && std::filesystem::equivalent(path, m_selection.path, equivalentError));
    if (!m_phases || !sameCover || path == m_background.path)
        return m_cache.loadPicture(path, deviceSize, rows, std::move(done));

    // Keep both asynchronous requests cancellable, also when the lock's decode
    // precedes the desktop's. A cache hit can call done before loadPicture returns.
    struct Request { std::shared_ptr<void> variant, cover; };
    auto request = std::make_shared<Request>();
    request->variant = m_cache.loadPicture(m_background.path, deviceSize, rows,
        [this, weak = std::weak_ptr<Request>(request), done = std::move(done), path, rows, deviceSize]
        (const std::shared_ptr<scene::WallpaperPicture> &picture) {
            if (auto active = weak.lock()) {
                if (picture)
                    done(picture);
                else
                    active->cover = m_cache.loadPicture(path, deviceSize, rows, done);
            }
        });
    return request;
}

std::string Wallpaper::sampleKey(const std::string &path, const base::Size &size, int barRows)
{
    return path + '\n' + std::to_string(size.width()) + 'x' + std::to_string(size.height()) + '\n'
            + std::to_string(barRows);
}

void Wallpaper::decoded(Screen &screen, const std::shared_ptr<scene::WallpaperPicture> &picture)
{
    if (!picture && m_phases && screen.pendingPath == m_background.path && m_background.path != m_selection.path) {
        // A broken registered poster must not strand the bar, desktop, lock or
        // launchpad on a broken path. Do not retry every minute within this phase.
        applyPhase(m_selection);
        return;
    }
    screen.pendingDone = true;
    screen.pendingPicture = picture;
    tryCommit(screen);
}

void Wallpaper::tryCommit(Screen &screen)
{
    const Background &background = m_background;
    if (!m_hasBackground || background.type != 0)
        return;

    const bool swap = screen.pendingPath != screen.shownPath || screen.pendingSize != screen.shownSize;
    if (swap && !screen.pendingDone)
        return;

    // A picture that cannot be read replaces nothing: what is up stays up,
    // and a screen with nothing up yet shows the colour instead.
    if (swap && !screen.pendingPicture) {
        if (!screen.showingImage) {
            screen.showingColor = true;
            screen.node->setColor(opaqueColor(background.color));
            updateGradient();
        }
        return;
    }

    // On the primary output the bar must know how to read against it first.
    if (screen.output.primary) {
        const std::string key = sampleKey(screen.pendingPath, screen.pendingSize, screen.barRows);
        if (!m_samples.count(key)) {
            if (screen.sampling.isPending() || screen.restrip)
                return;
            const std::shared_ptr<scene::WallpaperPicture> picture = swap ? screen.pendingPicture
                                                                          : screen.node->picture();
            if (picture && picture->barRows() != screen.barRows) {
                restrip(screen, picture);
                return;
            }
            const ui::Bitmap strip = picture ? picture->barStrip() : ui::Bitmap();
            screen.sampling = base::ThreadPool::global().run(
                    [strip] { return BarBackdrop::sampleStrip(strip); },
                    [this, &screen, key](BarBackdrop::Sample sample) {
                        if (m_samples.size() >= kMaxSamples)
                            m_samples.clear();
                        m_samples[key] = sample;
                        tryCommit(screen);
                    });
            return;
        }
    }

    if (swap) {
        // Only managed HEIC frames crossfade; the first valid image and
        // ordinary static wallpaper changes retain their original behavior.
        const bool phaseFade = m_phases && screen.showingImage
                && screen.pendingPath != screen.shownPath && screen.pendingSize == screen.shownSize;
        screen.node->setPicture(screen.pendingPicture, phaseFade);
        screen.shownPath = screen.pendingPath;
        screen.shownSize = screen.pendingSize;
        screen.pendingPicture.reset();
        m_shell->releaseFreedMemorySoon();
    }
    screen.showingImage = true;
    screen.showingColor = false;
    if (screen.output.primary)
        present(screen);
    updateGradient();
    updateShownPictures();
}

void Wallpaper::restrip(Screen &screen, const std::shared_ptr<scene::WallpaperPicture> &picture)
{
    const int barRows = screen.barRows;
    const auto cut = [this, &screen, picture, barRows](const ui::Bitmap &image) {
        screen.sampling = base::ThreadPool::global().run(
                [image, barRows] { return BarBackdrop::strip(image, barRows); },
                [this, &screen, picture, barRows](ui::Bitmap strip) {
                    screen.restrip.reset();
                    // One that cannot be read again is judged from the strip it has.
                    picture->setBarStrip(strip.isNull() ? picture->barStrip() : std::move(strip), barRows);
                    tryCommit(screen);
                });
    };
    screen.restrip = m_cache.load(screen.pendingPath, screen.pendingSize, cut);
}

void Wallpaper::updateShownPictures()
{
    std::vector<std::pair<std::string, base::Size>> pictures;
    for (const std::unique_ptr<Screen> &screen : m_screens) {
        if (screen->showingImage)
            pictures.emplace_back(screen->shownPath, screen->shownSize);
        if (!screen->pendingPath.empty())
            pictures.emplace_back(screen->pendingPath, screen->pendingSize);
    }
    m_cache.setShown(pictures);
}

void Wallpaper::present(const Screen &screen)
{
    const auto it = m_samples.find(sampleKey(screen.shownPath, screen.shownSize, screen.barRows));
    if (it == m_samples.end())
        return;
    publish(it->second.valid, BarBackdrop::styleForSample(it->second));
}

void Wallpaper::publish(bool judged, const BarBackdrop::Style &style)
{
    if (judged == m_judged && style == m_style)
        return;
    m_judged = judged;
    m_style = style;
    updateGradient();
    judgementChanged();
}

void Wallpaper::setGradientSuppressed(bool suppressed)
{
    if (suppressed == m_gradientSuppressed)
        return;
    m_gradientSuppressed = suppressed;
    updateGradient();
}

void Wallpaper::updateGradient()
{
    for (const std::unique_ptr<Screen> &screen : m_screens) {
        const bool shows = screen->output.primary && m_judged && m_style.gradientVisible && !m_gradientSuppressed
                && !render::opaqueBackdrop()
                && (screen->showingImage || screen->showingColor);
        screen->node->setGradient(shows ? std::optional<scene::WallpaperNode::Gradient>(
                                                  {m_style.gradientColor, BarBackdrop::kGradientHeight})
                                        : std::nullopt);
    }
}

bool Wallpaper::isReady() const
{
    if (!m_hasBackground || m_screens.empty())
        return false;
    if (m_background.type != 0)
        return true;
    return std::all_of(m_screens.begin(), m_screens.end(), [](const std::unique_ptr<Screen> &screen) {
        const bool committed = screen->pendingPath == screen->shownPath && screen->pendingSize == screen->shownSize
                && screen->showingImage;
        const bool failed = screen->pendingDone && !screen->pendingPicture;
        return committed || failed || screen->showingColor;
    });
}

scene::WallpaperNode *Wallpaper::node(const std::string &output) const
{
    for (const std::unique_ptr<Screen> &screen : m_screens) {
        if (screen->output.name == output)
            return screen->node;
    }
    return nullptr;
}

std::vector<const scene::Node *> Wallpaper::nodes() const
{
    std::vector<const scene::Node *> result;
    for (const std::unique_ptr<Screen> &screen : m_screens)
        result.push_back(screen->node);
    return result;
}

std::shared_ptr<compositor::CaptureSource> Wallpaper::desktopCaptureSource(wm::Window *desktop,
                                                                           const std::string &output)
{
    const auto it = std::find_if(m_screens.begin(), m_screens.end(), [&](const std::unique_ptr<Screen> &screen) {
        return screen->output.name == output;
    });
    if (it == m_screens.end())
        return nullptr;
    Screen &screen = **it;
    screen.captureNode->setDesktop(desktop ? desktop->id() : 0);
    if (!screen.captureSource) {
        screen.captureSource = std::make_shared<compositor::CaptureSource>();
        screen.captureSource->kind = compositor::CaptureSource::Kind::Window;
        screen.captureSource->node = screen.captureNode.get();
    }
    screen.captureSource->bounds = screen.output.bounds;
    screen.captureSource->scale = screen.output.scale;
    screen.captureSource->outputName = screen.output.name;
    if (const compositor::Compositor *compositor = m_shell->compositor()) {
        // A render context names the wl_output whose composition carries it.
        for (const compositor::Compositor::OutputView &view : compositor->outputViews()) {
            if (view.waylandName == screen.output.name || view.id == screen.output.name
                || (screen.output.name.empty() && view.bounds == screen.output.bounds)) {
                screen.captureSource->outputName = view.waylandName.empty() ? view.id : view.waylandName;
                break;
            }
        }
    }
    return screen.captureSource;
}

} // namespace cutefish::shell
