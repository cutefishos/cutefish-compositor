// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_preview.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <vector>

#include "base/geometry.h"
#include "compositor/compositor.h"
#include "core/main_loop.h"
#include "render/renderer.h"
#include "scene/node.h"
#include "shell/common/task_windows.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_model.h"
#include "shell/dock/dock_settings.h"
#include "shell/dock/dock_tooltip.h"
#include "shell/dock/dock_window.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "ui/bitmap.h"
#include "ui/bubble_shape.h"
#include "ui/embedded_window.h"
#include "ui/event.h"
#include "ui/frame_client.h"
#include "ui/icon_image.h"
#include "ui/image.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/view.h"
#include "ui/window.h"
#include "wm/window.h"
#include "wm/window_manager.h"

namespace cutefish::shell {

using namespace std::chrono_literals;

namespace {

constexpr int kDefaultWidth = 240;
constexpr int kPad = 12;
constexpr int kGap = 12;
constexpr int kHeader = 28;
constexpr int kCaption = 24;
constexpr int kFooter = 32;
constexpr int kRadius = 20;
constexpr int kCloseOffset = 16;
constexpr int kDockGap = 8;
constexpr int kPage = 6;
constexpr int kDelayMs = 280;
constexpr int kLeaveMs = 320;
constexpr double kTransitionMs = 200;

enum class Action { None, Activate, Close, Prev, Next };

struct Hit {
    Action action = Action::None;
    int index = -1;
};

struct Grid {
    base::Rect popup;
    std::array<base::Rect, kPage> tile {};
    std::array<base::Rect, kPage> image {};
    int count = 0;
    int first = 0;
    int total = 0;
    int capacity = 0;
};

ui::RectF toRectF(const base::Rect &r)
{
    return {double(r.x()), double(r.y()), double(r.width()), double(r.height())};
}

ui::RectF lerpRect(const ui::RectF &a, const ui::RectF &b, double t)
{
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
            std::max(1.0, a.width + (b.width - a.width) * t),
            std::max(1.0, a.height + (b.height - a.height) * t)};
}

double easeOutCubic(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    const double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

int centered(int c, int length, int start, int limit)
{
    return std::max(start, std::min(c - length / 2, start + limit - length));
}

base::Rect fitRect(const base::Rect &box, int width, int height)
{
    if (width <= 0 || height <= 0 || box.width() <= 0 || box.height() <= 0)
        return {};
    const double scale = std::min(double(box.width()) / width, double(box.height()) / height);
    const int w = std::max(1, int(std::lround(width * scale)));
    const int h = std::max(1, int(std::lround(height * scale)));
    return base::Rect(box.x() + (box.width() - w) / 2, box.y() + (box.height() - h) / 2, w, h);
}

base::Size captureSize(const base::Rect &tile, double scale, int width, int height)
{
    const double ratio = std::min(1.5, std::max(1.0, scale));
    const base::Rect scaled(0, 0, int(tile.width() * ratio), int(tile.height() * ratio));
    const base::Rect fitted = fitRect(scaled, width, height);
    return fitted.size();
}

uint32_t unpremultiplyChannel(uint32_t c, uint32_t a)
{
    return a ? std::min<uint32_t>(255, (c * 255 + a / 2) / a) : 0;
}

ui::Image toUiImage(const ui::Bitmap &bitmap)
{
    if (bitmap.isNull())
        return {};
    const ui::Bitmap rgba = bitmap.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
    ui::Image image(rgba.width(), rgba.height());
    for (int y = 0; y < rgba.height(); ++y) {
        const uint8_t *src = rgba.constScanLine(y);
        uint32_t *dst = image.bits() + size_t(y) * rgba.width();
        for (int x = 0; x < rgba.width(); ++x, src += 4) {
            const uint32_t a = src[3];
            dst[x] = (a << 24) | (unpremultiplyChannel(src[0], a) << 16)
                    | (unpremultiplyChannel(src[1], a) << 8) | unpremultiplyChannel(src[2], a);
        }
    }
    return image;
}

bool computeLayout(Grid &g, int width, int total, int page, DockSettings::Direction edge,
                   const base::Rect &work, int center, int side, bool captions,
                   const std::vector<base::Size> &sizes)
{
    g = Grid {};
    if (total < 1)
        return false;
    const bool bottom = edge == DockSettings::Bottom;
    const int maxw = bottom             ? work.width()
            : edge == DockSettings::Left ? work.x() + work.width() - side - kDockGap
                                         : side - kDockGap - work.x();
    const int maxh = (bottom ? side - kDockGap - work.y() : work.height()) - kHeader;
    const int label = captions ? kCaption : 0;
    int footer = 0;
    int tw = 0;
    int th = 0;
    int capacity = 0;
    for (;;) {
        tw = std::min(width, std::min(maxw - kPad * 2, (maxh - kPad * 2 - label - footer) * 8 / 5));
        if (tw < 96)
            return false;
        th = tw * 5 / 8 + label;
        const int room = bottom ? maxw : maxh - footer;
        capacity = std::min(kPage, (room - kPad * 2 + kGap) / ((bottom ? tw : th) + kGap));
        if (total <= capacity || footer)
            break;
        footer = kFooter;
    }
    if (capacity < 1)
        return false;
    const int slots = std::min(total, capacity);
    g.total = total;
    g.capacity = capacity;
    g.first = std::max(0, std::min(page, (total - 1) / capacity)) * capacity;
    g.count = std::min(slots, total - g.first);
    int pw = kPad * 2 + tw + (bottom ? (slots - 1) * (tw + kGap) : 0);
    int ph = kPad * 2 + kHeader + th + footer + (bottom ? 0 : (slots - 1) * (th + kGap));

    std::array<int, kPage> spans {};
    for (int i = 0; i < g.count; ++i)
        spans[size_t(i)] = bottom ? tw : th;
    if (!sizes.empty() && !footer) {
        int cross = 0;
        int length = (slots - 1) * kGap;
        for (int i = 0; i < slots; ++i) {
            base::Rect image(0, 0, tw, th - label);
            if (i < int(sizes.size()) && sizes[size_t(i)].width() > 0 && sizes[size_t(i)].height() > 0)
                image = fitRect(image, sizes[size_t(i)].width(), sizes[size_t(i)].height());
            const int w = std::max(96, image.width());
            const int h = std::max(60, image.height()) + label;
            spans[size_t(i)] = bottom ? w : h;
            cross = std::max(cross, bottom ? h : w);
            length += spans[size_t(i)];
        }
        pw = kPad * 2 + (bottom ? length : cross);
        ph = kPad * 2 + kHeader + (bottom ? cross : length);
    }
    const int px = bottom            ? centered(center, pw, work.x(), work.width())
            : edge == DockSettings::Left ? side + kDockGap
                                         : side - kDockGap - pw;
    const int py = bottom ? side - kDockGap - ph : centered(center, ph, work.y(), work.height());
    g.popup = base::Rect(px, py, pw, ph);

    int pos = (slots - g.count) * ((bottom ? tw : th) + kGap) / 2;
    for (int i = 0; i < g.count; ++i) {
        const base::Rect tile(kPad + (bottom ? pos : 0), kPad + kHeader + (bottom ? 0 : pos),
                              bottom ? spans[size_t(i)] : pw - 2 * kPad,
                              bottom ? ph - kHeader - 2 * kPad - footer : spans[size_t(i)]);
        g.tile[size_t(i)] = tile;
        g.image[size_t(i)] = base::Rect(tile.x(), tile.y(), tile.width(), tile.height() - label);
        pos += spans[size_t(i)] + kGap;
    }
    return true;
}

Hit hitTest(const Grid &g, double x, double y)
{
    for (int i = 0; i < g.count; ++i) {
        const base::Rect &r = g.tile[size_t(i)];
        if (x < r.x() || x >= r.x() + r.width() || y < r.y() || y >= r.y() + r.height())
            continue;
        const base::Rect &img = g.image[size_t(i)];
        const double u = x - img.x() - kCloseOffset;
        const double v = y - img.y() - kCloseOffset;
        return {u * u + v * v <= 13 * 13 ? Action::Close : Action::Activate, i};
    }
    if (g.total > g.capacity && y >= g.popup.height() - 36 && y < g.popup.height() - 4) {
        const double dx = x - g.popup.width() / 2.0;
        if (dx >= -70 && dx <= -34 && g.first > 0)
            return {Action::Prev, -1};
        if (dx >= 34 && dx <= 70 && g.first + g.count < g.total)
            return {Action::Next, -1};
    }
    return {};
}

} // namespace

class DockPreview::Strip final : public ui::View
{
public:
    Strip(DockPreview *owner, const Grid &grid, const std::vector<DockModel::WindowInfo> &list,
          const DockItem &app, bool captions)
        : m_owner(owner)
        , m_grid(grid)
    {
        setTracksHover(true);

        auto *icon = addChild<ui::IconImage>(app.iconName, 36);
        icon->setFallbackName("application-x-desktop");
        icon->setGeometry({double(kPad), double(kPad), 18, 18});
        m_contentViews.push_back(icon);
        addCaption(app.visibleName.empty() ? app.id : app.visibleName,
                   {double(kPad + 24), double(kPad - 1), double(m_grid.popup.width() - 2 * kPad - 24), 20},
                   true);

        m_items.reserve(size_t(m_grid.count));
        for (int i = 0; i < m_grid.count; ++i) {
            const DockModel::WindowInfo &info = list[size_t(m_grid.first + i)];
            Item &item = m_items.emplace_back(Item {info.id, info.active, ui::Image {}});
            if (const ui::Bitmap *saved = m_owner->m_shell->taskWindows().minimizedSnapshot(info.id))
                item.image = toUiImage(*saved);
            fitImage(i);
            const ui::RectF r = toRectF(m_grid.tile[size_t(i)]);
            if (captions) {
                addCaption(info.title,
                           {r.x + 4, r.bottom() - double(kCaption) + 3, r.width - 8, double(kCaption)});
            }
        }
        if (m_grid.total > m_grid.capacity) {
            addCaption(std::to_string(m_grid.first / m_grid.capacity + 1) + " / "
                               + std::to_string((m_grid.total - 1) / m_grid.capacity + 1),
                       {m_grid.popup.width() * 0.5 - 34, double(m_grid.popup.height() - 34), 68, 28});
        }
        if (m_owner->m_shell->compositor()) {
            m_frame = m_owner->m_shell->compositor()->outputRendered.connect(
                    [this](render::Renderer &renderer) { capture(renderer); });
        }
    }

    void setContentOpacity(double opacity)
    {
        opacity = std::clamp(opacity, 0.0, 1.0);
        if (std::abs(opacity - m_contentOpacity) < 1e-4)
            return;
        m_contentOpacity = opacity;
        for (ui::View *view : m_contentViews)
            view->setOpacity(opacity);
        requestPaint();
    }

    bool acceptsPointer() const override { return true; }

protected:
    void hoverChanged() override
    {
        if (isHovered()) {
            m_owner->m_dismissTimer.stop();
        } else {
            m_hot = {};
            requestPaint();
            m_owner->leave();
        }
    }

    void hoverMove(const ui::PointerEvent &event) override
    {
        const Hit hit = hitTest(m_grid, event.position.x, event.position.y);
        if (m_hot.index != hit.index || m_hot.action != hit.action) {
            m_hot = hit;
            requestPaint();
        }
    }

    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button == ui::MouseButton::Left)
            m_down = hitTest(m_grid, event.position.x, event.position.y);
    }

    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left)
            return;
        const Hit hit = hitTest(m_grid, event.position.x, event.position.y);
        const Hit down = m_down;
        m_down = {};
        if (hit.action == Action::None || hit.action != down.action || hit.index != down.index)
            return;
        if (hit.action == Action::Prev || hit.action == Action::Next) {
            m_owner->deferPage(m_owner->m_page + (hit.action == Action::Prev ? -1 : 1));
            return;
        }
        if (hit.index >= 0 && hit.index < int(m_items.size()))
            m_owner->select(m_items[size_t(hit.index)].id, hit.action == Action::Close);
    }

    void paint(ui::Painter &p) override
    {
        const ui::Theme &t = ui::Theme::current();
        const ui::Color transparent = ui::Color::fromArgb(0);
        const ui::RectF outer = localRect();
        const double radius = std::min(double(kRadius), std::min(outer.width, outer.height) / 2.0);
        p.drawSmoothRectangle(outer, radius, t.background.withAlpha(0.46), 1,
                              t.text.withAlpha(0.14));
        if (m_contentOpacity <= 0.01)
            return;
        p.save();
        p.multiplyOpacity(m_contentOpacity);
        for (int i = 0; i < m_grid.count; ++i) {
            const Item &item = m_items[size_t(i)];
            const base::Rect &r = m_grid.image[size_t(i)];
            const bool hover = i == m_hot.index;
            if (!item.image.isNull()) {
                const ui::RectF target = toRectF(r);
                p.drawShadow(target, 10, 3, ui::Color::fromArgb(0x25000000), {0, 1});
                p.save();
                p.clipRoundedRect(target, 10, ui::Corners::Continuous);
                p.drawImage(item.image, target);
                p.restore();
                p.drawSmoothRectangle(target, 10, transparent, 1, t.text.withAlpha(0.12));
            } else {
                const double x = r.x() + r.width() * 0.5;
                const double y = r.y() + r.height() * 0.5;
                p.drawSmoothRectangle(toRectF(r), 10, t.text.withAlpha(0.045));
                p.drawSmoothRectangle({x - 19, y - 14, 38, 28}, 6, transparent, 2,
                                      t.text.withAlpha(0.32));
                p.drawSmoothRectangle({x - 18, y - 7, 36, 2}, 1, t.text.withAlpha(0.32));
            }
            if (hover || item.active) {
                const ui::RectF ring {double(r.x() - 3), double(r.y() - 3), double(r.width() + 6),
                                      double(r.height() + 6)};
                p.drawSmoothRectangle(ring, 13, transparent, hover ? 2 : 1,
                                      t.highlight.withAlpha(hover ? 0.92 : 0.42));
            }
            if (hover) {
                const double x = r.x() + kCloseOffset;
                const double y = r.y() + kCloseOffset;
                const ui::RectF plate {x - 9, y - 9, 18, 18};
                p.drawShadow(plate, 9, 3, ui::Color::fromArgb(0x55000000), {0, 1});
                p.drawRoundedRect(plate, {9},
                                  ui::Color::rgb(m_hot.action == Action::Close ? 0xe33340 : 0xff535d));
                for (double sign : {-1.0, 1.0}) {
                    p.drawLine({x - 3.5, y - 3.5 * sign}, {x + 3.5, y + 3.5 * sign},
                               ui::Color::rgb(0xffffff), 1.8 * p.scale());
                }
            }
        }
        if (m_grid.total > m_grid.capacity) {
            for (int dir : {-1, 1}) {
                const double x = m_grid.popup.width() * 0.5 + dir * 52;
                const double y = m_grid.popup.height() - 20;
                const bool enabled = dir < 0 ? m_grid.first > 0
                                             : m_grid.first + m_grid.count < m_grid.total;
                if (m_hot.action == (dir < 0 ? Action::Prev : Action::Next))
                    p.drawSmoothRectangle({x - 16, y - 13, 32, 26}, 8, t.highlight.withAlpha(0.2));
                for (double sign : {-1.0, 1.0}) {
                    p.drawLine({x - dir * 2, y + sign * 5}, {x + dir * 3, y},
                               t.text.withAlpha(enabled ? 0.9 : 0.2), 1.6 * p.scale());
                }
            }
        }
        p.restore();
    }

private:
    struct Item {
        uint64_t id = 0;
        bool active = false;
        ui::Image image;
    };

    void addCaption(const std::string &title, const ui::RectF &r, bool heading = false)
    {
        auto *label = addChild<ui::Label>(title);
        label->setGeometry(r);
        label->setElide(ui::Label::Elide::Middle);
        label->setFontSize(heading ? 13 : 12);
        label->setWeight(heading ? 600 : 500);
        label->setTextAlignment(heading ? ui::Label::TextAlignment::Left
                                        : ui::Label::TextAlignment::Center);
        label->setVerticallyCentered(true);
        m_contentViews.push_back(label);
    }

    void fitImage(int i)
    {
        const ui::Image &image = m_items[size_t(i)].image;
        if (!image.isNull())
            m_grid.image[size_t(i)] = fitRect(m_grid.image[size_t(i)], image.width(), image.height());
    }

    void capture(render::Renderer &renderer)
    {
        while (m_nextImage < m_grid.count) {
            const int i = m_nextImage++;
            Item &item = m_items[size_t(i)];
            if (!item.image.isNull())
                continue;
            wm::Window *w = m_owner->m_shell->windowManager()->windowById(item.id);
            if (!w || w->isShellWindow() || !w->node() || w->node()->isExcludedFromCapture()
                || !w->node()->isVisible() || w->bounds().isEmpty()) {
                continue;
            }
            auto ctx = renderer.outputContext();
            const base::Rect bounds = w->bounds();
            const base::Size fit = captureSize(m_grid.image[size_t(i)], ctx.scale, bounds.width(),
                                               bounds.height());
            if (fit.isEmpty())
                continue;
            ctx.logicalViewport = bounds;
            ctx.nativeTargetSize = fit;
            ctx.nativeContentRect = base::Rect(base::Point(), fit);
            ctx.scale = double(fit.width()) / bounds.width();
            ctx.transform = 0;
            item.image = toUiImage(renderer.captureImage(ctx, fit,
                                                         [&] { w->node()->renderForCapture(renderer); }));
            fitImage(i);
            requestPaint();
            break;
        }
        if (m_nextImage >= m_grid.count)
            m_frame.reset();
    }

    DockPreview *m_owner;
    Grid m_grid;
    std::vector<Item> m_items;
    std::vector<ui::View *> m_contentViews;
    double m_contentOpacity = 1.0;
    Hit m_hot;
    Hit m_down;
    base::Subscription m_frame;
    int m_nextImage = 0;
};

class DockPreview::Animator final : public ui::FrameClient
{
public:
    Animator(ui::Window *window, DockPreview *owner)
        : ui::FrameClient(window)
        , m_owner(owner)
    {
    }

    void begin()
    {
        m_startNs = 0;
        startTicking();
    }

    void stop() { stopTicking(); }

protected:
    void tick(uint64_t frameTimeNs) override
    {
        if (m_startNs == 0)
            m_startNs = frameTimeNs;
        const double elapsedMs = double(frameTimeNs - m_startNs) / 1e6;
        const double t = std::clamp(elapsedMs / kTransitionMs, 0.0, 1.0);
        const double e = easeOutCubic(t);
        const ui::RectF bounds = lerpRect(m_owner->m_fromBounds, m_owner->m_targetBounds, e);
        const double contentStart = m_owner->m_fromPreview ? 0.35 : 0.0;
        const double contentT = m_owner->m_fromPreview ? e : std::clamp((t - 0.15) / 0.85, 0.0, 1.0);
        const double contentOpacity = contentStart + (1.0 - contentStart) * easeOutCubic(contentT);
        m_owner->applyBounds(bounds, contentOpacity);
        if (t >= 1.0)
            stopTicking();
    }

private:
    DockPreview *m_owner;
    uint64_t m_startNs = 0;
};

DockPreview::DockPreview(DockWindow *dock, Shell *shell, DockTooltip *tooltip)
    : m_dock(dock)
    , m_shell(shell)
    , m_tooltip(tooltip)
    , m_showTimer(core::mainLoop())
    , m_dismissTimer(core::mainLoop())
    , m_actionTimer(core::mainLoop())
{
    m_actionTimer.setSingleShot(true);
    m_showTimer.setSingleShot(true);
    m_showTimer.onTimeout = [this] { present(); };
    m_dismissTimer.setSingleShot(true);
    m_dismissTimer.onTimeout = [this] { hide(); };
}

DockPreview::~DockPreview()
{
    hide();
}

bool DockPreview::isShown() const
{
    return m_popup && !m_popup->isHidden();
}

bool DockPreview::isAnimating() const
{
    return m_animator && m_animator->isTicking();
}

std::optional<ui::RectF> DockPreview::currentBounds() const
{
    if (!isShown() || m_currentBounds.width <= 0 || m_currentBounds.height <= 0)
        return std::nullopt;
    return m_currentBounds;
}

bool DockPreview::arm(const std::string &appId, int center, int side)
{
    if (m_dock->isDraggingIcon()) {
        hide();
        return false;
    }
    const DockModel &model = m_dock->dock().applications();
    const int row = appId.empty() ? -1 : model.indexOf(appId);
    const bool hasWindows = row >= 0 && !model.at(row).windows.empty();

    if (m_popup) {
        if (!hasWindows)
            return false;
        m_center = center;
        m_side = side;
        m_dismissTimer.stop();
        if (appId != m_key) {
            m_key = appId;
            m_page = 0;
            m_showTimer.start(0ms);
        }
        return true;
    }

    if (appId != m_key)
        hide();
    if (!hasWindows)
        return false;
    m_center = center;
    m_side = side;
    m_dismissTimer.stop();
    if (!m_showTimer.isActive()) {
        m_key = appId;
        m_showTimer.start(std::chrono::milliseconds(kDelayMs));
    }
    return false;
}

bool DockPreview::leave()
{
    if (!m_popup) {
        m_showTimer.stop();
        return false;
    }
    if (!m_popup->contentView()->isHovered())
        m_dismissTimer.start(std::chrono::milliseconds(kLeaveMs));
    return true;
}

void DockPreview::hide()
{
    m_removed.reset();
    m_added.reset();
    m_outputs.reset();
    m_key.clear();
    m_page = 0;
    m_strip = nullptr;
    m_animator.reset();
    m_currentBounds = {};
    if (m_popup) {
        std::unique_ptr<ui::Window> old = std::move(m_popup);
        old->hide();
        old.reset();
        m_shell->releaseFreedMemorySoon();
    }
    m_dismissTimer.stop();
    m_showTimer.stop();
}

void DockPreview::select(uint64_t target, bool close)
{
    m_actionTimer.onTimeout = [this, target, close] {
        hide();
        if (!m_shell->taskWindows().window(target))
            return;
        if (close)
            m_shell->taskWindows().close(target);
        else
            m_dock->dock().applications().activateWindow(target);
    };
    m_actionTimer.start(0ms);
}

void DockPreview::deferPage(int nextPage)
{
    m_page = nextPage;
    m_showTimer.start(0ms);
}

void DockPreview::applyBounds(const ui::RectF &bounds, double contentOpacity)
{
    if (!m_popup)
        return;
    m_currentBounds = bounds;
    const double w = std::max(1.0, std::round(bounds.width));
    const double h = std::max(1.0, std::round(bounds.height));
    ui::PopupPlacement placement;
    placement.anchorRect = {std::round(bounds.x), std::round(bounds.y), 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    m_popup->resize({w, h});
    m_popup->setPopupPlacement(placement);
    if (m_strip)
        m_strip->setContentOpacity(contentOpacity);

    ShellWindow *host = m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_popup.get()));
    if (!host)
        return;
    ui::BubbleShape shape;
    shape.width = w;
    shape.height = h;
    shape.radius = std::min(double(kRadius), std::min(w, h) / 2.0);
    shape.arrowEdge = ui::BubbleShape::Edge::None;
    shape.continuousCorners = true;
    const bool dark = ui::Theme::current().darkMode;
    const render::GlassParams glass = componentGlass(
            ShellComponent::DockTooltip,
            dark ? popupGlass(0.17, 0.17, 0.19, 0.62) : popupGlass(1, 1, 1, 0.62), dark);
    host->setBackgroundBlur(base::Rect(0, 0, int(w), int(h)), 18, glass, shape.path());
}

void DockPreview::present()
{
    DockModel &model = m_dock->dock().applications();
    const int row = model.indexOf(m_key);
    if (row < 0) {
        hide();
        return;
    }
    const DockItem &app = model.at(row);
    const std::vector<DockModel::WindowInfo> list = model.windows(m_key);
    const bool captions = std::any_of(list.begin(), list.end(), [&](const DockModel::WindowInfo &w) {
        return !w.title.empty() && w.title != app.visibleName;
    });
    const Shell::Output *output = m_dock->targetOutput();
    if (list.empty() || !output || m_dock->openMenu() || m_dock->isDraggingIcon()) {
        hide();
        return;
    }
    const base::Rect area = m_shell->workArea(*output);
    const base::Rect parent = m_dock->window()->geometry();
    std::vector<base::Size> sizes;
    if (list.size() <= kPage) {
        sizes.resize(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            const uint64_t id = list[i].id;
            if (const ui::Bitmap *saved = m_shell->taskWindows().minimizedSnapshot(id))
                sizes[i] = {saved->width(), saved->height()};
            else if (const TaskWindow *task = m_shell->taskWindows().window(id))
                sizes[i] = task->geometry.size();
        }
    }
    Grid grid;
    if (!computeLayout(grid, kDefaultWidth, int(list.size()), m_page, m_dock->dock().settings().direction(),
                       {area.x() - parent.x(), area.y() - parent.y(), area.width(), area.height()},
                       m_center, m_side, captions, sizes)) {
        hide();
        return;
    }
    m_page = grid.first / grid.capacity;
    const ui::RectF box = toRectF(grid.popup);

    m_fromPreview = isShown() && m_currentBounds.width > 0 && m_currentBounds.height > 0;
    if (m_fromPreview) {
        m_fromBounds = m_currentBounds;
    } else if (const std::optional<ui::RectF> tip = m_tooltip->currentBounds()) {
        m_fromBounds = *tip;
    } else {
        m_fromBounds = {box.x + box.width * 0.12, box.y + box.height * 0.16, box.width * 0.76,
                        box.height * 0.76};
    }
    m_targetBounds = box;
    m_tooltip->hide();

    ui::PopupPlacement placement;
    placement.anchorRect = {std::round(m_fromBounds.x), std::round(m_fromBounds.y), 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    if (!m_popup) {
        m_popup = ui::Window::createPopup(m_dock->window()->window(), placement, false);
        m_animator = std::make_unique<Animator>(m_popup.get(), this);
        const auto refresh = [this](uint64_t) { deferPage(m_page); };
        m_removed = m_shell->taskWindows().windowRemoved.connect(refresh);
        m_added = m_shell->taskWindows().windowAdded.connect(refresh);
        m_outputs = m_shell->outputsChanged.connect([this] { hide(); });
    }
    auto strip = std::make_unique<Strip>(this, grid, list, app, captions);
    m_strip = strip.get();
    m_popup->setContentView(std::move(strip));
    m_popup->resize({std::max(1.0, std::round(m_fromBounds.width)),
                     std::max(1.0, std::round(m_fromBounds.height))});
    m_popup->setPopupPlacement(placement);
    m_popup->show();
    applyBounds(m_fromBounds, m_fromPreview ? 0.35 : 0.0);
    if (m_animator)
        m_animator->begin();
}

} // namespace cutefish::shell
