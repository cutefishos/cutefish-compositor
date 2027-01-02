// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/osd/level_track.h"

#include <algorithm>
#include <cmath>

#include "ui/frame_client.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"
#include "toolkit/compositor_colors.h"

namespace cutefish::shell {

namespace {

// A glide covers all but 1/e of what is left in this long.
constexpr double kGlideTimeConstantNs = 40e6;
// The first frame of a glide has none before it to measure from.
constexpr double kFirstStepNs = 1e9 / 60;
// Closer than this it is there: a tenth of a point on the widest track.
constexpr double kGlideEnd = 0.0004;

static ui::Color shaded(ui::Color color, double factor)
{
    const auto channel = [factor](uint8_t value) {
        return uint8_t(std::max(0L, std::min(255L, std::lround(value * factor))));
    };
    return {channel(color.r), channel(color.g), channel(color.b), color.a};
}

// A cylinder's light: bright along the top, settling through the middle,
// falling off towards the bottom edge.
static ui::LinearGradient cylinder(const ui::RectF &rect, ui::Color base)
{
    return {{rect.x, rect.y},
            {rect.x, rect.bottom()},
            {{0, shaded(base, 1.07)}, {0.48, base}, {1, shaded(base, 0.84)}}};
}

// The lit rim: a bright line inside the top edge, a soft shade inside the
// bottom one, the ring between the outline and its parallel inside.
static void paintRim(ui::Painter &painter, const ui::RectF &rect, double radius, double strength = 1)
{
    if (rect.width <= 0 || rect.height <= 0 || strength <= 0)
        return;
    const double inset = std::max(1.0, std::round(painter.scale())) / painter.scale();
    if (rect.width <= 2 * inset || rect.height <= 2 * inset)
        return;
    ui::Path outer;
    outer.addRoundedRect(rect, radius, radius);
    const ui::RectF inner = rect.adjusted(inset, inset, -inset, -inset);
    const double innerRadius = std::max(0.0, radius - inset);
    ui::Path core;
    core.addRoundedRect(inner, innerRadius, innerRadius);
    const ui::Color white = ui::Color::rgb(0xFFFFFF);
    const ui::Color black = ui::Color::rgb(0x000000);
    const ui::LinearGradient gradient {{rect.x, rect.y},
                                       {rect.x, rect.bottom()},
                                       {{0, white.withAlpha(0.55 * strength)},
                                        {0.35, white.withAlpha(0)},
                                        {0.72, white.withAlpha(0)},
                                        {1, black.withAlpha(0.14 * strength)}}};
    painter.fillPath(outer.subtracted(core), gradient);
}

// A soft gloss rolling off the top: white at the crown, gone by the middle.
static void paintGloss(ui::Painter &painter, const ui::RectF &rect, double radius, double strength = 1)
{
    if (rect.width <= 0 || rect.height <= 0 || strength <= 0)
        return;
    painter.save();
    painter.clipRoundedRect(rect, radius);
    const ui::RectF top {rect.x, rect.y, rect.width, rect.height * 0.62};
    const ui::Color white = ui::Color::rgb(0xFFFFFF);
    const ui::LinearGradient gradient {{top.x, top.y},
                                       {top.x, top.bottom()},
                                       {{0, white.withAlpha(0.38 * strength)}, {1, white.withAlpha(0)}}};
    painter.fillRoundedRect(top, std::max(0.0, radius * 0.7), gradient);
    painter.restore();
}

} // namespace

// Closes in on the target by a share of what is left on every frame, so a
// target moved every few frames, as by a held key, keeps it moving evenly.
class LevelTrack::Glide final : public ui::FrameClient
{
public:
    explicit Glide(LevelTrack *track)
        : ui::FrameClient(track->window())
        , m_track(track)
    {
    }

    void start()
    {
        if (isTicking())
            return;
        m_lastNs = 0;
        startTicking();
    }

    void stop() { stopTicking(); }

protected:
    void tick(uint64_t frameTimeNs) override
    {
        const double elapsed = m_lastNs ? double(frameTimeNs - m_lastNs) : kFirstStepNs;
        m_lastNs = frameTimeNs;
        const double left = (m_track->m_target - m_track->m_drawn) * std::exp(-elapsed / kGlideTimeConstantNs);
        if (std::abs(left) < kGlideEnd) {
            m_track->m_drawn = m_track->m_target;
            stopTicking();
        } else {
            m_track->m_drawn = m_track->m_target - left;
        }
        m_track->requestPaint();
        if (m_track->onPositionDrawn)
            m_track->onPositionDrawn();
    }

private:
    LevelTrack *m_track;
    uint64_t m_lastNs = 0;
};

LevelTrack::LevelTrack() = default;

LevelTrack::~LevelTrack() = default;

void LevelTrack::setPosition(double position)
{
    position = std::clamp(position, 0.0, 1.0);
    if (position == m_target)
        return;
    m_target = position;
    if (!m_animated || !window()) {
        if (m_glide)
            m_glide->stop();
        m_drawn = position;
        requestPaint();
        if (onPositionDrawn)
            onPositionDrawn();
        return;
    }
    if (!m_glide)
        m_glide = std::make_unique<Glide>(this);
    m_glide->start();
}

void LevelTrack::setSunken(bool sunken)
{
    if (sunken == m_sunken)
        return;
    m_sunken = sunken;
    requestPaint();
}

void LevelTrack::setDark(std::optional<bool> dark)
{
    if (dark == m_dark)
        return;
    m_dark = dark;
    requestPaint();
}

void LevelTrack::setKnobOpacity(double opacity)
{
    opacity = std::clamp(opacity, 0.0, 1.0);
    if (opacity == m_knobOpacity)
        return;
    m_knobOpacity = opacity;
    requestPaint();
}

ui::RectF LevelTrack::knobRect() const
{
    const double height = geometry().height;
    if (m_line) {
        // Centred on the fill's end, kept on the line.
        const double x = std::clamp(fillEnd(m_drawn) - kLineKnobWidth / 2, 0.0,
                                    std::max(0.0, geometry().width - kLineKnobWidth));
        return {x, (height - kLineKnobHeight) / 2, kLineKnobWidth, kLineKnobHeight};
    }
    return {(geometry().width - height) * m_drawn, 0, height, height};
}

ui::RectF LevelTrack::trackRect() const
{
    if (!m_line)
        return localRect();
    return {0, (geometry().height - kLineThickness) / 2, geometry().width, kLineThickness};
}

void LevelTrack::setLine(bool line)
{
    if (line == m_line)
        return;
    m_line = line;
    requestPaint();
}

void LevelTrack::setLineFill(ui::Color fill)
{
    if (fill == m_lineFill)
        return;
    m_lineFill = fill;
    requestPaint();
}

void LevelTrack::setLineColors(const LineColors &colors)
{
    if (colors == m_lineColors)
        return;
    m_lineColors = colors;
    if (m_line)
        requestPaint();
}

void LevelTrack::setHeld(double held)
{
    held = std::clamp(held, 0.0, 1.0);
    if (held == m_held)
        return;
    m_held = held;
    if (m_line)
        requestPaint();
}

static double scaleOf(const ui::View *view)
{
    const ui::Window *window = view->window();
    return window && window->scale() > 0 ? window->scale() : 1;
}

double LevelTrack::fillEnd(double position) const
{
    const double width = geometry().width;
    if (!m_line)
        return geometry().height + (width - geometry().height) * position;
    const double scale = scaleOf(this);
    return std::clamp(std::round(width * position * scale) / scale, 0.0, width);
}

void LevelTrack::paintLine(ui::Painter &painter)
{
    const ui::ColorProvider &colors = m_dark ? ui::ColorProvider::forMode(*m_dark) : ui::ColorProvider::current();
    const double scale = painter.scale();
    const auto snapped = [scale](double value) { return std::round(value * scale) / scale; };
    const double width = geometry().width;
    const double y = snapped((geometry().height - kLineThickness) / 2);
    const double radius = kLineThickness / 2;
    const ui::RectF track {0, y, width, kLineThickness};
    painter.fillRoundedRect(
            track, radius,
            cylinder(track, m_lineColors.track.value_or(colors.get(toolkit::CompositorColor::LevelTrackSunkenBackground))));
    const ui::Color fill = m_lineFill.value_or(colors.get(toolkit::CompositorColor::LevelTrackFill));
    const double filled = fillEnd(m_drawn);
    const double deepen = 1 - 0.12 * m_held;
    const auto deepened = [deepen](uint8_t channel) { return uint8_t(std::lround(channel * deepen)); };
    if (filled > 0) {
        const ui::RectF fillRect {0, y, std::max(filled, kLineThickness), kLineThickness};
        painter.fillRoundedRect(fillRect, radius,
                                cylinder(fillRect, ui::Color {deepened(fill.r), deepened(fill.g), deepened(fill.b), fill.a}));
    }
    if (m_knobOpacity <= 0)
        return;
    ui::RectF knob = knobRect();
    knob = {snapped(knob.x), snapped(knob.y), knob.width, knob.height};
    const double knobRadius = knob.height / 2;
    const auto faded = [this](ui::Color color) { return color.withAlpha(color.a / 255.0 * m_knobOpacity); };
    painter.fillRoundedRect(
            {knob.x - 0.5, knob.y, knob.width + 1, knob.height + 1}, knobRadius + 0.5,
            faded(m_lineColors.knobShadow.value_or(colors.get(toolkit::CompositorColor::LevelTrackKnobShadow))));
    const ui::Color knobColor =
            faded(m_lineColors.knob.value_or(colors.get(toolkit::CompositorColor::LevelTrackKnob)));
    painter.fillRoundedRect(knob, knobRadius, cylinder(knob, knobColor));
    paintRim(painter, knob, knobRadius, 0.85 * m_knobOpacity);
    paintGloss(painter, knob, knobRadius, 0.8 * m_knobOpacity);
}

void LevelTrack::setIcon(std::string file)
{
    if (file == m_icon)
        return;
    m_icon = std::move(file);
    requestPaint();
}

void LevelTrack::paint(ui::Painter &painter)
{
    if (m_line) {
        paintLine(painter);
        return;
    }
    const bool dark = m_dark.value_or(ui::Theme::current().darkMode);
    const ui::ColorProvider &colors = m_dark ? ui::ColorProvider::forMode(*m_dark) : ui::ColorProvider::current();
    const ui::RectF rect = localRect();
    const double height = rect.height;
    const double travel = rect.width - height;
    const double radius = height / 2;
    // The edges are a point wide on whole device pixels.
    const double hairline = (m_sunken ? std::max(1.0, std::round(painter.scale())) : 1) / painter.scale();
    const int hairlinePx = std::max(1, int(std::round(hairline * painter.scale())));
    const ui::Color outline = colors.get(m_sunken ? toolkit::CompositorColor::LevelTrackSunkenOutline
                                                  : toolkit::CompositorColor::LevelTrackOutline);

    const ui::Color background = colors.get(m_sunken ? toolkit::CompositorColor::LevelTrackSunkenBackground
                                                     : toolkit::CompositorColor::LevelTrackBackground);
    painter.fillRoundedRect(rect, radius, cylinder(rect, background));
    painter.strokeRoundedRect(rect, radius, outline, hairlinePx);
    paintRim(painter, rect, radius, m_sunken ? 0.9 : 0.55);

    const ui::Color white = ui::Color::rgb(0xFFFFFF);
    const ui::Color fill = m_sunken ? white : colors.get(toolkit::CompositorColor::LevelTrackFill);
    const ui::RectF fillRect {0, 0, height + travel * m_drawn, height};
    painter.fillRoundedRect(fillRect, radius, cylinder(fillRect, fill));
    painter.strokeRoundedRect(fillRect, radius, outline, hairlinePx);
    paintGloss(painter, fillRect, radius, 0.45);

    if (m_knobOpacity > 0) {
        painter.save();
        if (m_knobOpacity < 1)
            painter.multiplyOpacity(m_knobOpacity);
        // The shadow's deviation is (3 dpr + 1) / 3.3333 device pixels.
        const ui::RectF knob {fillRect.width - height, 0, height, height};
        const double sigma = (3 * painter.scale() + 1) / 3.3333 / painter.scale();
        painter.drawShadow(knob, height / 2, sigma,
                           colors.get(m_sunken ? toolkit::CompositorColor::LevelTrackSunkenKnobShadow
                                               : toolkit::CompositorColor::LevelTrackKnobShadow),
                           m_sunken ? ui::PointF {0, 0} : ui::PointF {0, 1});
        const ui::Color knobColor = m_sunken ? white : colors.get(toolkit::CompositorColor::LevelTrackKnob);
        painter.fillRoundedRect(knob, radius, cylinder(knob, knobColor));
        painter.strokeRoundedRect(knob, radius,
                                  m_sunken ? colors.get(toolkit::CompositorColor::LevelTrackSunkenKnobOutline)
                                           : outline,
                                  hairlinePx);
        paintRim(painter, knob, radius, 0.95);
        paintGloss(painter, knob, radius, 0.65);
        painter.restore();
    }

    if (!m_icon.empty()) {
        painter.save();
        const bool tinted = dark && !m_sunken;
        painter.multiplyOpacity(tinted ? 0.85 : 0.7);
        const ui::RectF icon {(height - kIconSize) / 2, (height - kIconSize) / 2, kIconSize,
                              kIconSize};
        painter.drawSvg(m_icon, icon,
                        tinted ? std::optional<ui::Color>(ui::Color::rgb(0xFFFFFF)) : std::nullopt);
        painter.restore();
    }
}

} // namespace cutefish::shell
