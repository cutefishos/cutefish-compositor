// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/overview_node.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <set>
#include <unordered_map>
#include <utility>

#include "base/geometry.h"
#include "render/shape_mask.h"
#include "ui/bitmap_painter.h"
#include "ui/path.h"
#include "ui/theme.h"
#include "scene/wallpaper_node.h"
#include "scene/window_animation.h"
#include "toolkit/close_button_style.h"

namespace cutefish::scene {

namespace {

constexpr render::Color kBlack {0, 0, 0, 1};
constexpr render::Color kWhite {1, 1, 1, 1};
constexpr render::Color kRingColor {1, 1, 1, 0.85f};
constexpr render::Color kSelectionColor {1, 1, 1, 0.55f};
constexpr render::Color kTitlePlateColor {1, 1, 1, 0.72f};
constexpr render::Color kTitleColor {0, 0, 0, 0.85f};
constexpr render::Color kButtonColor {1, 1, 1, 0.16f};
constexpr render::Color kButtonHighlightColor {1, 1, 1, 0.3f};
constexpr render::Color kPreviewOutlineColor {1, 1, 1, 0.22f};
constexpr render::Color kPressedDimColor {0, 0, 0, 0.25f};

constexpr int kTitlePixelSize = 13;
constexpr int kTitleMaxWidth = 360;
constexpr double kTitlePaddingX = 12;
constexpr double kTitlePaddingY = 6;
constexpr double kTitleRadius = 6;
constexpr double kRingWidth = 2;
constexpr double kRingOffset = 3;
constexpr double kLabelGap = 6;
constexpr double kPlusSize = 14;
constexpr double kCloseShadowSigma = 2;
constexpr double kCloseShadowOffset = 0.75;
constexpr double kCloseContactSigma = 1.5;
constexpr double kCloseContactOffset = 1;
constexpr int kShadowMargin = 64;
constexpr size_t kCacheLimit = 32;
constexpr motion::TimingCurve kLinear {0, 0, 1, 1};

double snap(double value, double scale)
{
    return scale > 0 ? std::round(value * scale) / scale : value;
}

base::RectF snapped(const base::RectF &rect, double scale)
{
    return base::RectF::fromEdges(snap(rect.left(), scale), snap(rect.top(), scale),
                                  snap(rect.right(), scale), snap(rect.bottom(), scale));
}

base::RectF lerp(const base::RectF &a, const base::RectF &b, double t)
{
    return base::RectF(a.x() + (b.x() - a.x()) * t, a.y() + (b.y() - a.y()) * t,
                  a.width() + (b.width() - a.width()) * t,
                  a.height() + (b.height() - a.height()) * t);
}

base::RectF mapped(const base::RectF &rect, const base::RectF &from, const base::RectF &to)
{
    if (from.isEmpty())
        return to;
    const double sx = to.width() / from.width();
    const double sy = to.height() / from.height();
    return base::RectF(to.x() + (rect.x() - from.x()) * sx, to.y() + (rect.y() - from.y()) * sy,
                  rect.width() * sx, rect.height() * sy);
}

render::Color faded(render::Color color, float opacity)
{
    color.a *= opacity;
    return color;
}

std::string colorKey(const render::Color &color)
{
    return std::format("{},{},{},{}", color.r, color.g, color.b, color.a);
}

std::function<int64_t()> steadyClock()
{
    return [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
    };
}

double frameNow(const render::Renderer &renderer, const std::function<int64_t()> &clock)
{
    return renderer.frameTime >= 0 ? renderer.frameTime : double(clock());
}

base::Rect viewportOf(const render::Renderer &renderer, const Node &node)
{
    const base::Rect viewport = renderer.outputContext().logicalViewport;
    return viewport.isEmpty() ? node.absoluteGeometry() : viewport;
}

std::pair<std::string, uintptr_t> previewKey(const OverviewDeskBarNode::Bar &bar, uintptr_t desk)
{
    return {std::format("{},{},{},{}", bar.output.x(), bar.output.y(), bar.output.width(),
                        bar.output.height()),
            desk};
}

bool sameDesk(const OverviewDeskBarNode::Desk &a, const OverviewDeskBarNode::Desk &b)
{
    return a.bounds == b.bounds && a.name == b.name && a.active == b.active
            && a.highlighted == b.highlighted && a.pressed == b.pressed && a.dragged == b.dragged
            && a.closeShown == b.closeShown && a.closeHovered == b.closeHovered
            && a.closePressed == b.closePressed && a.id == b.id;
}

bool sameBars(const std::vector<OverviewDeskBarNode::Bar> &a,
              const std::vector<OverviewDeskBarNode::Bar> &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto &x = a[i];
        const auto &y = b[i];
        if (x.output != y.output || x.bounds != y.bounds || x.newDesk != y.newDesk
            || x.newDeskHighlighted != y.newDeskHighlighted || x.desks.size() != y.desks.size())
            return false;
        for (size_t d = 0; d < x.desks.size(); ++d)
            if (!sameDesk(x.desks[d], y.desks[d]))
                return false;
    }
    return true;
}

base::RectF snappedFrom(const base::RectF &rect, const base::RectF &rest, double scale)
{
    const base::RectF base = snapped(rest, scale);
    return base::RectF(base.x() + snap(rect.x() - rest.x(), scale),
                  base.y() + snap(rect.y() - rest.y(), scale),
                  base.width() + snap(rect.width() - rest.width(), scale),
                  base.height() + snap(rect.height() - rest.height(), scale));
}

base::RectF scaledFromTop(const base::RectF &rect, double scale)
{
    if (scale == 1)
        return rect;
    return base::RectF(rect.center().x() - rect.width() * scale / 2, rect.top(), rect.width() * scale,
                  rect.height() * scale);
}

ui::Color rgba(double red, double green, double blue, double alpha)
{
    const auto channel = [](double value) {
        return uint8_t(std::lround(std::clamp(value, 0.0, 1.0) * 255));
    };
    return {channel(red), channel(green), channel(blue), channel(alpha)};
}

// The shell's popup glass, as the notification close button's.
render::GlassParams popupGlass(bool dark)
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 6;
    glass.displacement = 20;
    glass.chroma = 0.03f;
    glass.saturation = 1.2f;
    glass.tintRed = dark ? 0.17f : 1;
    glass.tintGreen = dark ? 0.17f : 1;
    glass.tintBlue = dark ? 0.19f : 1;
    glass.tintAlpha = float(toolkit::kCloseButtonGlassAlpha);
    return glass;
}

// Blurred disc coverage at `distance` past its edge.
double discShadow(double distance, double sigma)
{
    return 0.5 * std::erfc(distance / (sigma * std::sqrt(2.0)));
}

void fillRounded(render::Renderer &renderer, const base::RectF &rect, double radius,
                 const render::Color &color)
{
    renderer.pushRoundedClip(render::RoundedShape {rect, radius});
    renderer.fillRectF(rect, color);
    renderer.popRoundedClip();
}

} // namespace

render::Texture *OverviewChromeCache::find(const std::string &key, base::SizeF *size)
{
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        if (it->key != key)
            continue;
        m_entries.splice(m_entries.begin(), m_entries, it);
        if (size)
            *size = m_entries.front().size;
        return m_entries.front().texture.get();
    }
    return nullptr;
}

render::Texture *OverviewChromeCache::insert(render::Renderer &renderer, const std::string &key,
                                             const ui::Bitmap &image, const base::SizeF &size)
{
    auto texture = render::labelled(renderer.createTexture(image.size(), image.constBits(), int(image.stride()),
                                                           render::PixelFormat::Rgba8888),
                                    "overview");
    if (!texture)
        return nullptr;
    m_entries.push_front({key, std::move(texture), size});
    while (m_entries.size() > kCacheLimit)
        m_entries.pop_back();
    return m_entries.front().texture.get();
}

render::Texture *OverviewChromeCache::label(render::Renderer &renderer,
                                            const OverviewTextPainter &painter,
                                            const std::string &text, int pixelSize,
                                            const render::Color &color, int maxWidth,
                                            base::SizeF *size)
{
    if (!painter || text.empty())
        return nullptr;
    const double density = renderer.rasterScale();
    const std::string key = std::format("label|{}|{}|{}|{}|{}", text, pixelSize, colorKey(color),
                                        maxWidth, density);
    if (render::Texture *texture = find(key, size))
        return texture;
    ui::Bitmap image = painter(text, pixelSize, color, density, maxWidth);
    if (image.isNull())
        return nullptr;
    image = image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
    const base::SizeF logical(image.width() / density, image.height() / density);
    if (size)
        *size = logical;
    return insert(renderer, key, image, logical);
}

render::Texture *OverviewChromeCache::glyph(render::Renderer &renderer, Glyph glyph,
                                            const base::SizeF &size, const render::Color &color)
{
    const double density = renderer.rasterScale();
    const std::string key = std::format("glyph|{}|{}x{}|{}|{}", int(glyph), size.width(),
                                        size.height(), colorKey(color), density);
    if (render::Texture *texture = find(key, nullptr))
        return texture;
    const base::Size pixels(std::max(1, int(std::ceil(size.width() * density))),
                       std::max(1, int(std::ceil(size.height() * density))));
    ui::Bitmap image(pixels, ui::Bitmap::Format::Rgba8888Premultiplied);
    {
        ui::BitmapPainter painter(image);
        painter.setAntialiasing(true);
        const base::RectF bounds(0, 0, pixels.width(), pixels.height());
        const ui::Color stroke = render::toUiColor(color);
        const double width = std::max(1.0, 1.6 * density);
        switch (glyph) {
        case Glyph::Plus: {
            const base::PointF centre = bounds.center();
            const double half = std::min(bounds.width(), bounds.height()) / 2 - width;
            painter.drawLine(centre - base::PointF(half, 0), centre + base::PointF(half, 0), stroke, width,
                             ui::LineCap::Round);
            painter.drawLine(centre - base::PointF(0, half), centre + base::PointF(0, half), stroke, width,
                             ui::LineCap::Round);
            break;
        }
        }
    }
    return insert(renderer, key, image, size);
}

render::Texture *OverviewChromeCache::closeButton(render::Renderer &renderer, int diameter,
                                                  ButtonState state, int *padding)
{
    const double density = renderer.rasterScale();
    const ui::Theme &theme = ui::Theme::current();
    const bool dark = theme.darkMode;
    const int pad = int(std::ceil((3 * kCloseShadowSigma + kCloseShadowOffset) * density));
    *padding = pad;
    const std::string key = std::format("close|{}|{}|{}|{}|{},{},{},{}", diameter, int(state), density,
                                        dark, theme.text.r, theme.text.g, theme.text.b,
                                        theme.text.a);
    if (render::Texture *texture = find(key, nullptr))
        return texture;
    const int side = diameter + 2 * pad;
    ui::Bitmap image(base::Size(side, side), ui::Bitmap::Format::Rgba8888Premultiplied);
    const double radius = diameter / 2.0;
    const double centre = pad + radius;
    const double shadow = dark ? 0.36 : 0.14;
    const double contact = dark ? 0.22 : 0.07;
    for (int y = 0; y < side; ++y) {
        uint8_t *line = image.scanLine(y);
        for (int x = 0; x < side; ++x) {
            const double px = x + 0.5 - centre;
            const double py = y + 0.5 - centre;
            const auto past = [&](double offset) {
                return std::hypot(px, py - offset * density) - radius;
            };
            const double outside = std::clamp(std::hypot(px, py) - radius + 0.5, 0.0, 1.0);
            const double far = shadow * discShadow(past(kCloseShadowOffset), kCloseShadowSigma * density);
            const double near =
                    contact * discShadow(past(kCloseContactOffset), kCloseContactSigma * density);
            const double alpha = (1 - (1 - far) * (1 - near)) * outside;
            uint8_t *pixel = line + size_t(x) * 4;
            pixel[0] = pixel[1] = pixel[2] = 0;
            pixel[3] = uint8_t(std::lround(alpha * 255));
        }
    }
    {
        ui::BitmapPainter painter(image);
        painter.setAntialiasing(true);
        const base::RectF circle(pad, pad, diameter, diameter);
        // The glass behind supplies the base colour and the blur.
        const toolkit::CloseButtonColor fill = toolkit::closeButtonFill(
                dark, state == ButtonState::Pressed, state == ButtonState::Hovered);
        painter.fillEllipse(circle, rgba(fill.red, fill.green, fill.blue, fill.alpha));
        ui::Path border;
        border.addEllipse({pad + 0.5, pad + 0.5, diameter - 1.0, diameter - 1.0});
        const toolkit::CloseButtonColor edge = toolkit::closeButtonBorder(dark);
        painter.strokePath(border, rgba(edge.red, edge.green, edge.blue, edge.alpha), 1.0);

        const double half = diameter * 0.45 / 2;
        const double thickness = 0.5 * density;
        ui::Color ink = theme.text;
        ink.a = uint8_t(std::lround(ink.a * 0.72));
        for (const double sign : {1.0, -1.0}) {
            const double alongX = half / std::sqrt(2.0);
            const double alongY = sign * half / std::sqrt(2.0);
            const double acrossX = -sign * thickness / std::sqrt(2.0);
            const double acrossY = thickness / std::sqrt(2.0);
            ui::Path cross;
            cross.addPolygon({{centre - alongX - acrossX, centre - alongY - acrossY},
                              {centre + alongX - acrossX, centre + alongY - acrossY},
                              {centre + alongX + acrossX, centre + alongY + acrossY},
                              {centre - alongX + acrossX, centre - alongY + acrossY}});
            painter.fillPath(cross, ink);
        }
    }
    const base::SizeF logical(side / density, side / density);
    return insert(renderer, key, image, logical);
}

OverviewNode::OverviewNode(std::function<int64_t()> clock)
    : Node("overview")
    , m_now(clock ? std::move(clock) : steadyClock())
{
}

void OverviewNode::setBackdrop(std::vector<const Node *> nodes)
{
    m_backdrop = std::move(nodes);
    notifyChanged();
}

void OverviewNode::setFadingBackdrop(std::vector<const Node *> nodes)
{
    m_fadingBackdrop = std::move(nodes);
    notifyChanged();
}

void OverviewNode::setItems(std::vector<Item> items, bool animate)
{
    const double now = double(m_now());
    std::vector<base::RectF> from;
    from.reserve(items.size());
    if (animate) {
        const double t = layoutProgress(now);
        std::map<const WindowAnimation *, base::RectF> current;
        for (size_t i = 0; i < m_items.size(); ++i) {
            if (m_items[i].windows.empty())
                continue;
            current[m_items[i].windows.front()] = int(i) == m_dragged
                    ? m_dragRect
                    : lerp(m_layoutFrom[i], m_items[i].to, t);
        }
        for (const Item &item : items) {
            const auto it = item.windows.empty() ? current.end()
                                                 : current.find(item.windows.front());
            from.push_back(it == current.end() ? item.to : it->second);
        }
        m_layout = motion::Tween(now, 0, 1, kLayoutDurationMs);
    } else {
        for (const Item &item : items)
            from.push_back(item.to);
        m_layout.reset();
    }
    m_items = std::move(items);
    m_layoutFrom = std::move(from);
    m_dragged = -1;
    m_chrome = {};
    notifyChanged();
}

void OverviewNode::setDeskTransition(std::vector<Item> outgoing, std::vector<Item> incoming,
                                     double slide)
{
    m_deskTransition = DeskTransition {std::move(outgoing), std::move(incoming), slide};
    notifyChanged();
}

void OverviewNode::clearDeskTransition()
{
    if (!m_deskTransition)
        return;
    m_deskTransition.reset();
    notifyChanged();
}

void OverviewNode::setDragged(int index, const base::RectF &rect)
{
    m_dragged = index >= 0 && index < int(m_items.size()) ? index : -1;
    m_dragRect = rect;
    notifyChanged();
}

void OverviewNode::setChrome(const Chrome &chrome)
{
    if (chrome.hovered == m_chrome.hovered && chrome.selected == m_chrome.selected)
        return;
    m_chrome = chrome;
    notifyChanged();
}

double OverviewNode::progress(double timeMs) const
{
    switch (m_motion) {
    case Motion::Still:
        return m_position;
    case Motion::Tracking:
        if (m_coast && timeMs > m_coastStart)
            return m_coast->value(timeMs);
        return std::clamp(m_fingers.empty()
                                  ? m_position
                                  : m_fingers.position(timeMs
                                                       - motion::FingerTrack::kResampleLatencyMs),
                          0.0, 1.0);
    case Motion::Tween:
        return m_tween.value(timeMs);
    }
    return m_position;
}

double OverviewNode::target() const
{
    switch (m_motion) {
    case Motion::Still:
        return m_position;
    case Motion::Tracking:
        return m_position >= 0.5 ? 1 : 0;
    case Motion::Tween:
        return m_tween.target();
    }
    return m_position;
}

motion::Tween OverviewNode::tweenTo(double now, double from, double target,
                                    double velocity) const
{
    const double duration =
            kTransitionDurationMs * std::sqrt(std::min(std::abs(target - from), 1.0));
    return motion::Tween(now, from, target, duration, velocity, motion::kQuickStart);
}

void OverviewNode::settle(double now, double from, double target, double velocity)
{
    m_tween = tweenTo(now, from, target, velocity);
    m_motion = Motion::Tween;
    m_fingers.clear();
    m_coast.reset();
    m_shownAt = -1;
    notifyChanged();
}

void OverviewNode::animateTo(double target)
{
    const double now = double(m_now());
    if (m_motion == Motion::Still && m_position == target)
        return;
    const double velocity = m_motion == Motion::Tween ? m_tween.velocity(now) : 0;
    settle(now, progress(now), target, velocity);
}

void OverviewNode::jumpTo(double value)
{
    m_motion = Motion::Still;
    m_position = value;
    m_fingers.clear();
    m_coast.reset();
    m_shownAt = value >= 1 ? double(m_now()) : -1;
    notifyChanged();
}

void OverviewNode::startTracking()
{
    m_position = progress(double(m_now()));
    m_motion = Motion::Tracking;
    m_fingers.clear();
    m_coast.reset();
    m_shownAt = -1;
    notifyChanged();
}

void OverviewNode::updateTracking(double delta, double timeMs)
{
    const bool coasted = m_motion == Motion::Tracking && m_coast
            && timeMs > m_coastStart - motion::FingerTrack::kResampleLatencyMs
                            + motion::FingerTrack::kResampleMaxPredictionMs;
    if (m_motion != Motion::Tracking || coasted)
        startTracking();
    m_position = std::clamp(m_position + delta, 0.0, 1.0);
    m_fingers.add(timeMs, m_position);
    updateCoast();
    notifyChanged();
}

void OverviewNode::updateCoast()
{
    m_coast.reset();
    const std::optional<double> velocity = m_fingers.recentVelocity();
    if (!velocity || std::abs(*velocity) < kFlickVelocity)
        return;
    const double from = m_fingers.predictionEnd();
    const double position = std::clamp(m_fingers.position(from), 0.0, 1.0);
    m_coastStart = from + motion::FingerTrack::kResampleLatencyMs;
    m_coast = tweenTo(m_coastStart, position, *velocity > 0 ? 1 : 0, *velocity);
}

double OverviewNode::endTracking(double timeMs)
{
    if (m_motion != Motion::Tracking)
        return target();
    const double now = double(m_now());
    if (m_coast) {
        m_tween = *m_coast;
        m_motion = Motion::Tween;
        m_fingers.clear();
        m_coast.reset();
        notifyChanged();
        return m_tween.target();
    }
    double velocity = m_fingers.releaseVelocity(timeMs);
    const double current = progress(now);
    if ((current <= 0 && velocity < 0) || (current >= 1 && velocity > 0))
        velocity = 0;
    double target = current >= 0.5 ? 1 : 0;
    if (velocity >= kFlickVelocity)
        target = 1;
    else if (velocity <= -kFlickVelocity)
        target = 0;
    settle(now, current, target, velocity);
    return target;
}

bool OverviewNode::backdropCovers(const base::Rect &viewport) const
{
    const std::function<bool(const Node &)> covers = [&](const Node &node) {
        if (!node.isVisible())
            return false;
        if (node.content() == Content::Opaque && node.absoluteGeometry().contains(viewport))
            return true;
        for (const Node *child : node.children()) {
            if (covers(*child))
                return true;
        }
        return false;
    };
    return std::any_of(m_backdrop.begin(), m_backdrop.end(), [&](const Node *node) {
        return covers(*node);
    });
}

double OverviewNode::layoutProgress(double timeMs) const
{
    return m_layout ? m_layout->value(timeMs) : 1;
}

base::RectF OverviewNode::presentedRect(int index, double progress, double timeMs) const
{
    const Item &item = m_items[index];
    const base::RectF to = index == m_dragged
            ? m_dragRect
            : lerp(m_layoutFrom[index], item.to, layoutProgress(timeMs));
    if (item.windows.empty() || index == m_dragged)
        return to;
    return lerp(item.windows.front()->absoluteGeometry(), to, progress);
}

float OverviewNode::chromeOpacity(double timeMs) const
{
    if (m_motion != Motion::Still || m_position < 1 || m_shownAt < 0)
        return 0;
    const double fade = kChromeFadeMs * motion::durationScale();
    return float(std::clamp((timeMs - m_shownAt) / fade, 0.0, 1.0));
}

void OverviewNode::landed(double now) const
{
    m_motion = Motion::Still;
    m_position = m_tween.target();
    m_shownAt = m_position >= 1 ? now : -1;
    if (m_finished)
        m_finished(m_position);
}

void OverviewNode::render(render::Renderer &renderer) const
{
    if (!isActive() || !isVisible())
        return;
    const double now = frameNow(renderer, m_now);
    if (m_contentHidden) {
        if (!renderer.capturing)
            advance(now);
        return;
    }
    const base::Rect viewport = viewportOf(renderer, *this);
    const double progress = this->progress(now);

    const float dim = kDimOpacity * float(std::clamp(progress, 0.0, 1.0));
    const bool inPlace = !renderer.capturing && backdropCovers(viewport);
    if (!inPlace)
        renderer.fillRect(viewport, kBlack);
    const float opacity = renderer.opacityScale;
    const bool overwrite = renderer.overwriteOpaque;
    renderer.opacityScale = opacity * (1 - dim);
    renderer.overwriteOpaque = inPlace;
    for (const Node *node : m_backdrop) {
        if (inPlace)
            node->Node::render(renderer);
        else
            node->render(renderer);
    }
    renderer.overwriteOpaque = overwrite;
    const float fade = 1 - float(std::clamp(progress, 0.0, 1.0));
    if (fade > 0) {
        renderer.opacityScale = opacity * (1 - dim) * fade;
        for (const Node *node : m_fadingBackdrop)
            node->render(renderer);
    }
    renderer.opacityScale = opacity;

    if (m_deskTransition) {
        const auto drawSet = [&](const std::vector<Item> &items, double dx) {
            for (const Item &item : items) {
                if (item.windows.empty())
                    continue;
                base::RectF rect = transitionRect(item, progress).translated(base::PointF(dx, 0));
                if (progress > 0)
                    rect = snapped(rect, renderer.rasterScale());
                renderItem(renderer, item, rect, progress, now);
            }
        };
        drawSet(m_deskTransition->outgoing, -m_deskTransition->slide);
        drawSet(m_deskTransition->incoming, viewport.width() - m_deskTransition->slide);
    } else {
        const int raised = m_raised < int(m_items.size()) && m_raised != m_dragged ? m_raised : -1;
        for (int index = 0; index < int(m_items.size()); ++index) {
            if (index != m_dragged && index != raised)
                renderItem(renderer, index, progress, now);
        }
        if (raised >= 0)
            renderItem(renderer, raised, progress, now);

        renderChrome(renderer, viewport, now);
    }

    if (!renderer.capturing)
        advance(now);
}

void OverviewNode::advance(double now) const
{
    switch (m_motion) {
    case Motion::Still:
        break;
    case Motion::Tracking: {
        const bool coasting = m_coast && !m_coast->isFinished(now);
        if (coasting || m_fingers.isCatchingUp(now))
            notifyChanged();
        break;
    }
    case Motion::Tween:
        if (m_tween.isFinished(now))
            landed(now);
        notifyChanged();
        break;
    }
    if (m_layout && !m_layout->isFinished(now))
        notifyChanged();
    if (const float chrome = chromeOpacity(now); chrome > 0 && chrome < 1)
        notifyChanged();
}

base::RectF OverviewNode::transitionRect(const Item &item, double progress) const
{
    if (item.windows.empty())
        return item.to;
    return lerp(item.windows.front()->absoluteGeometry(), item.to, progress);
}

void OverviewNode::renderItem(render::Renderer &renderer, int index, double progress,
                              double now) const
{
    const Item &item = m_items[index];
    if (item.windows.empty())
        return;
    base::RectF rect = presentedRect(index, progress, now);
    if (progress > 0)
        rect = snapped(rect, renderer.rasterScale());
    renderItem(renderer, item, rect, progress, now);
}

void OverviewNode::renderItem(render::Renderer &renderer, const Item &item, const base::RectF &rect,
                              double progress, double now) const
{
    if (item.windows.empty())
        return;
    const base::Rect reach = viewportOf(renderer, *this)
                                .adjusted(-kShadowMargin, -kShadowMargin, kShadowMargin,
                                          kShadowMargin);
    if (!rect.intersects(reach))
        return;
    const double uniform = std::clamp(progress, 0.0, 1.0);
    const bool moving = !isSettled() || (m_layout && !m_layout->isFinished(now));
    const base::RectF from = item.windows.front()->absoluteGeometry();
    for (const WindowAnimation *window : item.windows) {
        const base::RectF bounds = mapped(window->absoluteGeometry(), from, rect);
        const double scale = window->absoluteGeometry().isEmpty()
                ? 1
                : bounds.width() / window->absoluteGeometry().width();
        const WindowAnimation::Presentation presentation {bounds, 1, uniform,
                                                          m_frame.radius * scale};
        const render::RoundedShape body = window->presentedBody(presentation);
        if (m_frame.shadow)
            m_frame.shadow(renderer, *window, body, uniform, 1, moving);
        window->renderPresented(renderer, presentation);
        if (m_frame.outline && uniform > 0)
            m_frame.outline(renderer, body, float(uniform));
    }
}

void OverviewNode::setContentHidden(bool hidden)
{
    if (m_contentHidden == hidden)
        return;
    m_contentHidden = hidden;
    notifyChanged();
}

void OverviewNode::setRaised(int index)
{
    if (m_raised == index)
        return;
    m_raised = index;
    notifyChanged();
}

void OverviewNode::renderDragged(render::Renderer &renderer) const
{
    if (!isActive() || !isVisible() || m_dragged < 0 || m_dragged >= int(m_items.size()))
        return;
    const double now = frameNow(renderer, m_now);
    renderItem(renderer, m_dragged, progress(now), now);
}

render::RoundedShape OverviewNode::restingBody(int index, const base::RectF &rect) const
{
    const Item &item = m_items[index];
    if (item.windows.empty())
        return render::RoundedShape {rect, m_frame.radius};
    const WindowAnimation *window = item.windows.front();
    const double scale = window->absoluteGeometry().isEmpty()
            ? 1
            : rect.width() / window->absoluteGeometry().width();
    return window->presentedBody({rect, 1, 1, m_frame.radius * scale});
}

void OverviewNode::renderChrome(render::Renderer &renderer, const base::Rect &viewport,
                                double now) const
{
    const float opacity = chromeOpacity(now);
    if (opacity <= 0 || m_dragged >= 0)
        return;
    const double scale = renderer.rasterScale();
    const auto rectOf = [&](int index) {
        return snapped(presentedRect(index, 1, now), scale);
    };
    const auto ring = [&](int index, const render::Color &color) {
        render::RoundedShape shape = restingBody(index, rectOf(index));
        shape.bounds = shape.bounds.adjusted(-kRingOffset, -kRingOffset, kRingOffset, kRingOffset);
        shape.radius += kRingOffset;
        renderer.drawRoundedOutline(shape, faded(color, opacity), kRingWidth * scale);
    };
    const int count = int(m_items.size());
    const int hovered = m_chrome.hovered < count ? m_chrome.hovered : -1;
    const int selected = m_chrome.selected < count ? m_chrome.selected : -1;
    if (selected >= 0 && selected != hovered)
        ring(selected, kSelectionColor);
    if (hovered >= 0)
        ring(hovered, kRingColor);

    const int titled = hovered >= 0 ? hovered : selected;
    if (titled >= 0 && viewport.intersects(rectOf(titled).toEnclosingRect())) {
        const base::RectF rect = rectOf(titled);
        const int maxWidth = std::min(kTitleMaxWidth,
                                      int(rect.width() - 4 * kTitlePaddingX));
        base::SizeF size;
        render::Texture *label = maxWidth > 0
                ? m_chromeCache.label(renderer, m_textPainter, m_items[titled].title,
                                      kTitlePixelSize, kTitleColor, maxWidth, &size)
                : nullptr;
        if (label) {
            base::RectF plate(0, 0, size.width() + 2 * kTitlePaddingX,
                         size.height() + 2 * kTitlePaddingY);
            plate.moveCenter(rect.center());
            plate = snapped(plate, scale);
            const render::RoundedShape shape {plate, kTitleRadius};
            render::GlassParams blur;
            blur.opacity = opacity;
            renderer.pushRoundedClip(shape);
            renderer.drawBackgroundBlur(plate.toEnclosingRect(), base::roundToInt(shape.radius),
                                        plate.toEnclosingRect(), blur);
            renderer.fillRectF(plate, faded(kTitlePlateColor, opacity));
            renderer.popRoundedClip();
            base::RectF text(base::PointF(), size);
            text.moveCenter(plate.center());
            renderer.drawTextureF(label, snapped(text, scale), opacity);
        }
    }
}

void OverviewNode::releaseRenderResources()
{
    m_chromeCache.clear();
    Node::releaseRenderResources();
}

OverviewDeskBarNode::OverviewDeskBarNode(const OverviewNode *overview)
    : Node("overview-desk-bar")
    , m_overview(overview)
{
}

OverviewDeskBarNode::Placement OverviewDeskBarNode::Placement::appearing(double now)
{
    const double delayScale = motion::durationScale();
    Placement placement;
    placement.scale = motion::Tween(now + kAddScaleDelayMs * delayScale, kAddInitialScale, 1,
                                    kAddScaleDurationMs);
    placement.fade = motion::Tween(now + kAddFadeDelayMs * delayScale, 0, 1, kAddFadeDurationMs,
                                   0, kLinear);
    return placement;
}

base::RectF OverviewDeskBarNode::Placement::rect(const base::RectF &to, double now) const
{
    return shift ? lerp(from, to, shift->value(now)) : to;
}

bool OverviewDeskBarNode::Placement::isMoving(double now) const
{
    return (shift && !shift->isFinished(now)) || (scale && !scale->isFinished(now))
            || (fade && !fade->isFinished(now));
}

void OverviewDeskBarNode::Placement::moveTo(const base::RectF &oldTo, const base::RectF &to, double now)
{
    if (oldTo == to)
        return;
    from = rect(oldTo, now);
    shift = motion::Tween(now, 0, 1, kShiftDurationMs);
}

void OverviewDeskBarNode::setBars(std::vector<Bar> bars)
{
    // Called on every hover update; with many desks the diff below
    // (and its preview-key formatting) per mouse event saturates the
    // main loop and input lags behind the hand. Identical bars are
    // the overwhelmingly common case here.
    if (sameBars(m_bars, bars))
        return;
    const double now = m_overview->clockTime();
    std::vector<BarMotion> motions(bars.size());
    for (size_t index = 0; index < bars.size(); ++index) {
        const Bar &bar = bars[index];
        const auto old = std::find_if(m_bars.begin(), m_bars.end(), [&](const Bar &other) {
            return other.output == bar.output;
        });
        if (old == m_bars.end())
            continue;
        BarMotion &was = m_motions[size_t(old - m_bars.begin())];
        BarMotion &motion = motions[index];
        const auto leave = [&](const Placement &placement, const base::RectF &rect) {
            Leaving leaving;
            leaving.bar.output = old->output;
            leaving.bar.bounds = old->bounds;
            leaving.rect = placement.rect(rect, now);
            leaving.scale = placement.scaleAt(now);
            leaving.fade = motion::Tween(now, placement.opacity(now), 0, kRemoveFadeDurationMs);
            return leaving;
        };

        std::unordered_map<uintptr_t, const Desk *> oldById;
        for (const Desk &desk : old->desks)
            oldById.emplace(desk.id, &desk);
        std::unordered_map<uintptr_t, const Desk *> newById;
        for (const Desk &desk : bar.desks)
            newById.emplace(desk.id, &desk);
        for (const Desk &desk : bar.desks) {
            const auto before = oldById.find(desk.id);
            Placement &placement = motion.desks[desk.id];
            if (before == oldById.end()) {
                placement = Placement::appearing(now);
                continue;
            }
            placement = std::move(was.desks[desk.id]);
            if (desk.dragged)
                placement = {};
            else
                placement.moveTo(before->second->bounds, desk.bounds, now);
        }
        for (const Desk &desk : old->desks) {
            if (newById.count(desk.id))
                continue;
            Leaving leaving = leave(was.desks[desk.id], desk.bounds);
            leaving.desk = desk;
            const auto preview = m_previews.find(previewKey(*old, desk.id));
            if (preview != m_previews.end()) {
                leaving.preview = std::move(preview->second.texture);
                m_previews.erase(preview);
            }
            m_leaving.push_back(std::move(leaving));
        }

        if (bar.newDesk.isEmpty()) {
            if (!old->newDesk.isEmpty())
                m_leaving.push_back(leave(was.newDesk, old->newDesk));
        } else if (old->newDesk.isEmpty()) {
            motion.newDesk = Placement::appearing(now);
        } else {
            motion.newDesk = std::move(was.newDesk);
            motion.newDesk.moveTo(old->newDesk, bar.newDesk, now);
        }
    }
    std::erase_if(m_leaving, [&](const Leaving &leaving) {
        return std::none_of(bars.begin(), bars.end(), [&](const Bar &bar) {
            return bar.output == leaving.bar.output;
        });
    });
    if (!bars.empty()) {
        std::set<std::pair<std::string, uintptr_t>> wanted;
        for (const Bar &bar : bars)
            for (const Desk &desk : bar.desks)
                wanted.insert(previewKey(bar, desk.id));
        std::erase_if(m_previews,
                      [&](const auto &entry) { return !wanted.contains(entry.first); });
    }
    m_bars = std::move(bars);
    m_motions = std::move(motions);
    notifyChanged();
}

void OverviewDeskBarNode::setContent(std::vector<const Node *> backdrop,
                                     std::vector<DeskContent> desks)
{
    m_backdrop = std::move(backdrop);
    m_desks = std::move(desks);
    invalidatePreviews();
}

void OverviewDeskBarNode::invalidatePreviews()
{
    for (auto &[key, preview] : m_previews)
        preview.stale = true;
    notifyChanged();
}

base::RectF OverviewDeskBarNode::closeButtonRect(const base::RectF &preview)
{
    return base::RectF(preview.left() - kCloseOverhangX, preview.top() - kCloseOverhangY,
                       kCloseButtonSize, kCloseButtonSize);
}

double OverviewDeskBarNode::slideOffset(const Bar &bar, double progress)
{
    return -(1 - std::clamp(progress, 0.0, 1.0)) * (bar.bounds.bottom() - bar.output.top());
}

void OverviewDeskBarNode::updatePreview(render::Renderer &renderer, const Bar &bar, int desk,
                                        double now) const
{
    if (renderer.capturing)
        return;
    const base::RectF bounds = bar.desks[desk].bounds;
    Preview &preview = m_previews[previewKey(bar, bar.desks[desk].id)];
    const bool live = bar.desks[desk].active && now - preview.drawnAt >= kPreviewRefreshMs;
    const bool sameSize = std::abs(preview.bounds.width() - bounds.width()) < 1e-6
            && std::abs(preview.bounds.height() - bounds.height()) < 1e-6;
    if (preview.texture && !preview.stale && !live && sameSize
        && preview.scale == renderer.rasterScale())
        return;
    if (m_previewsLeft <= 0) {
        notifyChanged();
        return;
    }
    --m_previewsLeft;
    const base::RectF output(bar.output);
    const base::Rect target = bounds.toEnclosingRect();
    const bool drawn = renderer.renderToTexture(preview.texture, target, [&] {
        renderer.fillRect(target, kBlack);
        const bool blurSuppressed = renderer.suppressBackgroundBlur;
        renderer.suppressBackgroundBlur = true;
        const auto place = [&](const Node *node) {
            const auto *window = dynamic_cast<const WindowAnimation *>(node);
            const base::RectF geometry = node->absoluteGeometry();
            if (window && geometry.intersects(output))
                window->renderPresented(renderer, {mapped(geometry, output, bounds)});
            else if (const auto *wallpaper = dynamic_cast<const WallpaperNode *>(node);
                     wallpaper && geometry.intersects(output))
                wallpaper->renderMapped(renderer, mapped(geometry, output, bounds));
        };
        for (const Node *node : m_backdrop)
            place(node);
        const auto content = std::find_if(m_desks.begin(), m_desks.end(),
                                          [&](const DeskContent &content) {
                                              return content.id == bar.desks[desk].id;
                                          });
        if (content != m_desks.end()) {
            for (const WindowAnimation *window : content->windows)
                place(window);
        }
        renderer.suppressBackgroundBlur = blurSuppressed;
    });
    if (!drawn)
        preview.texture.reset();
    else
        preview.texture->label = "overview preview";
    preview.bounds = bounds;
    preview.scale = renderer.rasterScale();
    preview.drawnAt = now;
    preview.stale = false;
}

void OverviewDeskBarNode::renderDesk(render::Renderer &renderer, const Desk &desk,
                                     const base::RectF &rect, double scale,
                                     render::Texture *preview, float opacity) const
{
    if (opacity <= 0)
        return;
    const double density = renderer.rasterScale();
    const base::RectF body = snapped(scaledFromTop(rect, scale), density);
    const double radius = kPreviewRadius * scale;
    renderer.pushRoundedClip(render::RoundedShape {body, radius});
    if (preview)
        renderer.drawTextureF(preview, body, opacity);
    else
        renderer.fillRectF(body, faded(kBlack, opacity));
    if (desk.pressed)
        renderer.fillRectF(body, faded(kPressedDimColor, opacity));
    renderer.popRoundedClip();
    const render::Color outline = desk.active ? kRingColor
            : desk.highlighted              ? kSelectionColor
                                            : kPreviewOutlineColor;
    const double width = desk.active || desk.highlighted ? kRingWidth : 1;
    const double gap = desk.active || desk.highlighted ? kRingOffset : 0;
    renderer.drawRoundedOutline(
            render::RoundedShape {body.adjusted(-gap, -gap, gap, gap), radius + gap},
            faded(outline, opacity), width * density);

    base::SizeF size;
    if (render::Texture *texture =
                m_chromeCache.label(renderer, m_textPainter, desk.name, kLabelPixelSize, kWhite,
                                    int(rect.width()), &size)) {
        base::RectF label(base::PointF(), size);
        label.moveCenter(base::PointF(rect.center().x(),
                                 rect.bottom() + kLabelGap + kLabelPixelSize * 0.75));
        renderer.drawTextureF(texture, snapped(label, density), opacity);
    }
    if (desk.closeShown) {
        const base::RectF button = snapped(closeButtonRect(body), density);
        const bool dark = ui::Theme::current().darkMode;
        const render::GlassParams glass = popupGlass(dark);
        render::GlassParams lens = popupGlass(dark);
        lens.blurSigma = float(toolkit::kCloseButtonBlurSigma);
        renderer.drawBackgroundBlurItems(
                button.toEnclosingRect(),
                {{button, button.height() / 2, opacity, true, {}, lens}},
                viewportOf(renderer, *this), glass);
        const auto state = desk.closePressed ? OverviewChromeCache::ButtonState::Pressed
                : desk.closeHovered        ? OverviewChromeCache::ButtonState::Hovered
                                           : OverviewChromeCache::ButtonState::Rest;
        int padding = 0;
        if (render::Texture *texture = m_chromeCache.closeButton(
                    renderer, base::roundToInt(button.width() * density), state, &padding)) {
            const double reach = padding / density;
            renderer.drawTextureF(texture, button.adjusted(-reach, -reach, reach, reach), opacity);
        }
    }
}

void OverviewDeskBarNode::renderNewDesk(render::Renderer &renderer, const base::RectF &rect,
                                        bool highlighted, float opacity) const
{
    if (opacity <= 0)
        return;
    const double density = renderer.rasterScale();
    render::GlassParams blur;
    blur.opacity = opacity;
    renderer.pushRoundedClip({rect, kPreviewRadius});
    renderer.drawBackgroundBlur(rect.toEnclosingRect(), base::roundToInt(kPreviewRadius), rect.toEnclosingRect(),
                                blur);
    renderer.popRoundedClip();
    fillRounded(renderer, rect, kPreviewRadius,
                faded(highlighted ? kButtonHighlightColor : kButtonColor, opacity));
    base::RectF plus(0, 0, kPlusSize, kPlusSize);
    plus.moveCenter(rect.center());
    if (render::Texture *glyph = m_chromeCache.glyph(renderer, OverviewChromeCache::Glyph::Plus,
                                                     plus.size(), kWhite))
        renderer.drawTextureF(glyph, snapped(plus, density), opacity);
}

void OverviewDeskBarNode::renderBar(render::Renderer &renderer, const Bar &bar,
                                    const BarMotion *motion, double progress, double now) const
{
    const double density = renderer.rasterScale();
    const double offset = snap(slideOffset(bar, progress), density);
    const float opacity = float(std::clamp(progress, 0.0, 1.0));
    const base::Rect viewport = viewportOf(renderer, *this);
    bool moving = false;

    for (const Leaving &leaving : m_leaving) {
        if (leaving.bar.output != bar.output)
            continue;
        moving = true;
        const base::RectF rect = snapped(leaving.rect.translated(0, offset), density);
        if (!rect.intersects(viewport))
            continue;
        const float fade = opacity * float(leaving.fade.value(now));
        if (leaving.desk)
            renderDesk(renderer, *leaving.desk, rect, leaving.scale, leaving.preview.get(), fade);
        else
            renderNewDesk(renderer, snapped(scaledFromTop(rect, leaving.scale), density), false,
                          fade);
    }

    const auto place = [&](const Placement *placement, const base::RectF &rest) {
        const base::RectF at = rest.translated(0, offset);
        if (!placement)
            return snapped(at, density);
        moving = moving || placement->isMoving(now);
        return snappedFrom(placement->rect(rest, now).translated(0, offset), at, density);
    };

    std::vector<int> order;
    for (int index = 0; index < int(bar.desks.size()); ++index) {
        if (!bar.desks[index].dragged)
            order.push_back(index);
    }
    for (int index = 0; index < int(bar.desks.size()); ++index) {
        if (bar.desks[index].dragged)
            order.push_back(index);
    }
    for (int index : order) {
        const Desk &desk = bar.desks[index];
        const Placement *placement = nullptr;
        if (motion) {
            const auto it = motion->desks.find(desk.id);
            if (it != motion->desks.end())
                placement = &it->second;
        }
        const base::RectF rect = place(placement, desk.bounds);
        // Offscreen thumbnails (a long strip scrolled past) neither
        // capture previews nor paint: with a hundred desks that is
        // most of the bar's work, every frame.
        if (!rect.intersects(viewport))
            continue;
        updatePreview(renderer, bar, index, now);
        const auto preview = m_previews.find(previewKey(bar, desk.id));
        renderDesk(renderer, desk, rect, placement ? placement->scaleAt(now) : 1,
                   preview != m_previews.end() ? preview->second.texture.get() : nullptr,
                   opacity * (placement ? placement->opacity(now) : 1));
    }

    if (!bar.newDesk.isEmpty()) {
        const Placement *placement = motion ? &motion->newDesk : nullptr;
        const base::RectF rect = place(placement, bar.newDesk);
        if (rect.intersects(viewport)) {
            const double scale = placement ? placement->scaleAt(now) : 1;
            renderNewDesk(renderer, snapped(scaledFromTop(rect, scale), density),
                          bar.newDeskHighlighted,
                          opacity * (placement ? placement->opacity(now) : 1));
        }
    }
    if (moving)
        notifyChanged();
}

void OverviewDeskBarNode::render(render::Renderer &renderer) const
{
    if (!m_overview->isActive() || !isVisible())
        return;
    const double now = renderer.frameTime >= 0 ? renderer.frameTime : m_overview->clockTime();
    const base::Rect viewport = viewportOf(renderer, *this);
    const double progress = m_overview->progress(now);
    m_previewsLeft = kPreviewsPerFrame;
    std::erase_if(m_leaving, [now](const Leaving &leaving) {
        return leaving.fade.isFinished(now);
    });
    for (size_t index = 0; index < m_bars.size(); ++index) {
        const Bar &bar = m_bars[index];
        if (bar.output.intersects(viewport))
            renderBar(renderer, bar, index < m_motions.size() ? &m_motions[index] : nullptr,
                      progress, now);
    }
    m_overview->renderDragged(renderer);
}

void OverviewDeskBarNode::releaseRenderResources()
{
    m_previews.clear();
    for (Leaving &leaving : m_leaving)
        leaving.preview.reset();
    m_chromeCache.clear();
    Node::releaseRenderResources();
}

} // namespace cutefish::scene
