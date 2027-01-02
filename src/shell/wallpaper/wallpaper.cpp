// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/wallpaper/wallpaper.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "base/settings.h"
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

Wallpaper::Wallpaper(Shell *shell, std::string cacheDirectory, std::string servicesSettings)
    : m_shell(shell)
    , m_cache(std::move(cacheDirectory))
    , m_servicesSettings(servicesSettings.empty() ? preferencesFile("services") : std::move(servicesSettings))
{
    m_outputsChanged = m_shell->outputsChanged.connect([this] { updateOutputs(); });
    m_themeChanged = ui::Theme::changed().connect([this] { updateGradient(); });
    updateOutputs();
    if (m_shell->bus()) {
        m_ownAppearance = std::make_unique<appearance::Appearance>();
        followAppearance(m_ownAppearance.get());
    }
}

Wallpaper::~Wallpaper()
{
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
    if (m_hasBackground && background == m_background)
        return;
    m_background = background;
    m_hasBackground = true;
    for (const std::unique_ptr<Screen> &screen : m_screens)
        reload(*screen);
    backgroundChanged();
}

void Wallpaper::updateOutputs()
{
    const std::vector<Shell::Output> &outputs = m_shell->outputs();
    bool layoutChanged = false;
    std::erase_if(m_screens, [&](const std::unique_ptr<Screen> &screen) {
        const bool gone = std::none_of(outputs.begin(), outputs.end(), [&](const Shell::Output &output) {
            return output.name == screen->output.name;
        });
        if (!gone)
            return false;
        layoutChanged = true;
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
        if (fresh || output.bounds != screen->output.bounds)
            layoutChanged = true;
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
    if (layoutChanged)
        backdropChanged();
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
        backdropChanged();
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
    return m_cache.loadPicture(path, deviceSize, barRowsFor(size, deviceSize), std::move(done));
}

std::string Wallpaper::sampleKey(const std::string &path, const base::Size &size, int barRows)
{
    return path + '\n' + std::to_string(size.width()) + 'x' + std::to_string(size.height()) + '\n'
            + std::to_string(barRows);
}

void Wallpaper::decoded(Screen &screen, const std::shared_ptr<scene::WallpaperPicture> &picture)
{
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
            backdropChanged();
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
        screen.node->setPicture(screen.pendingPicture);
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
    backdropChanged();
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

std::optional<BarBackdrop::Sample> Wallpaper::sampleArea(const base::Rect &globalRect,
                                                         const std::string &outputName) const
{
    if (globalRect.isEmpty())
        return std::nullopt;
    const Screen *target = nullptr;
    if (!outputName.empty()) {
        for (const std::unique_ptr<Screen> &screen : m_screens) {
            if (screen->output.name == outputName) {
                target = screen.get();
                break;
            }
        }
    }
    if (!target) {
        for (const std::unique_ptr<Screen> &screen : m_screens) {
            if (!screen->output.bounds.intersected(globalRect).isEmpty()) {
                target = screen.get();
                if (screen->output.primary)
                    break;
            }
        }
    }
    if (!target)
        return std::nullopt;
    const base::Rect &bounds = target->output.bounds;
    const base::Rect intersected = globalRect.intersected(bounds);
    if (bounds.isEmpty() || intersected.isEmpty())
        return std::nullopt;

    if (target->showingColor) {
        const render::Color opaque = opaqueColor(m_background.color);
        BarBackdrop::Sample sample;
        sample.valid = true;
        sample.red = double(opaque.r) * 255.0;
        sample.green = double(opaque.g) * 255.0;
        sample.blue = double(opaque.b) * 255.0;
        return sample;
    }
    if (!target->showingImage)
        return std::nullopt;
    const std::shared_ptr<scene::WallpaperPicture> picture = target->node->picture();
    if (!picture)
        return std::nullopt;
    const ui::Bitmap &thumbnail = picture->thumbnail();
    if (thumbnail.isNull() || thumbnail.width() <= 0 || thumbnail.height() <= 0)
        return std::nullopt;

    const base::Rect local = intersected.translated(-bounds.topLeft());
    const int thumbW = thumbnail.width();
    const int thumbH = thumbnail.height();
    const int outW = bounds.width();
    const int outH = bounds.height();
    const int x0 = std::clamp(int(std::floor(double(local.left()) * thumbW / outW)), 0, thumbW - 1);
    const int x1 = std::clamp(int(std::ceil(double(local.right()) * thumbW / outW)), x0 + 1, thumbW);
    const int y0 = std::clamp(int(std::floor(double(local.top()) * thumbH / outH)), 0, thumbH - 1);
    const int y1 = std::clamp(int(std::ceil(double(local.bottom()) * thumbH / outH)), y0 + 1, thumbH);

    int64_t red = 0;
    int64_t green = 0;
    int64_t blue = 0;
    for (int y = y0; y < y1; ++y) {
        const auto *line = reinterpret_cast<const uint32_t *>(thumbnail.constScanLine(y));
        for (int x = x0; x < x1; ++x) {
            const uint32_t pixel = line[x] | 0xff000000u;
            red += (pixel >> 16) & 0xff;
            green += (pixel >> 8) & 0xff;
            blue += pixel & 0xff;
        }
    }
    const int64_t pixels = int64_t(x1 - x0) * (y1 - y0);
    if (pixels <= 0)
        return std::nullopt;
    BarBackdrop::Sample sample;
    sample.valid = true;
    sample.red = double(red) / pixels;
    sample.green = double(green) / pixels;
    sample.blue = double(blue) / pixels;
    return sample;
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
