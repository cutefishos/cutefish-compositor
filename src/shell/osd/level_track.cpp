// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/osd/level_track.h"

#include <algorithm>
#include <cmath>

#include "ui/animation.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"
#include "toolkit/compositor_colors.h"

namespace cutefish::shell {

LevelTrack::LevelTrack() = default;

LevelTrack::~LevelTrack() = default;

void LevelTrack::setPosition(double position)
{
    position = std::clamp(position, 0.0, 1.0);
    if (position == m_target)
        return;
    m_target = position;
    if (!m_animated || !window()) {
        if (m_animation)
            m_animation->stop();
        m_drawn = position;
        requestPaint();
        return;
    }
    if (!m_animation) {
        m_animation = std::make_unique<ui::Animation>(window());
        m_animation->setDuration(std::chrono::milliseconds(120));
        m_animation->setEasing(ui::Animation::Easing::OutCubic);
        m_animation->onUpdate = [this](double value) {
            m_drawn = m_from + (m_target - m_from) * value;
            requestPaint();
        };
    }
    // A retarget restarts from what is drawn.
    m_animation->stop();
    m_from = m_drawn;
    m_animation->start();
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
    painter.fillRoundedRect(
            {0, y, width, kLineThickness}, radius,
            m_lineColors.track.value_or(colors.get(toolkit::CompositorColor::LevelTrackSunkenBackground)));
    const ui::Color fill = m_lineFill.value_or(colors.get(toolkit::CompositorColor::LevelTrackFill));
    const double filled = fillEnd(m_drawn);
    const double deepen = 1 - 0.12 * m_held;
    const auto deepened = [deepen](uint8_t channel) { return uint8_t(std::lround(channel * deepen)); };
    if (filled > 0) {
        painter.fillRoundedRect({0, y, std::max(filled, kLineThickness), kLineThickness}, radius,
                                ui::Color {deepened(fill.r), deepened(fill.g), deepened(fill.b), fill.a});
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
    painter.fillRoundedRect(knob, knobRadius,
                            faded(m_lineColors.knob.value_or(colors.get(toolkit::CompositorColor::LevelTrackKnob))));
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
    // The sunken track's edges are a point wide on whole device pixels.
    const double hairline = (m_sunken ? std::max(1.0, std::round(painter.scale())) : 1) / painter.scale();
    const ui::Color outline = colors.get(m_sunken ? toolkit::CompositorColor::LevelTrackSunkenOutline
                                                  : toolkit::CompositorColor::LevelTrackOutline);
    const ui::RoundedShape pill {height / 2, 0, ui::Corners::Circular};

    painter.drawRoundedRect(rect, pill,
                            colors.get(m_sunken ? toolkit::CompositorColor::LevelTrackSunkenBackground
                                               : toolkit::CompositorColor::LevelTrackBackground),
                            hairline, outline);

    const ui::Color white = ui::Color::rgb(0xFFFFFF);
    const ui::Color fill = m_sunken ? white : colors.get(toolkit::CompositorColor::LevelTrackFill);
    const ui::RectF fillRect {0, 0, height + travel * m_drawn, height};
    painter.drawRoundedRect(fillRect, pill, fill, hairline, outline);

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
        painter.drawRoundedRect(knob, pill,
                                m_sunken ? white : colors.get(toolkit::CompositorColor::LevelTrackKnob), hairline,
                                m_sunken ? colors.get(toolkit::CompositorColor::LevelTrackSunkenKnobOutline)
                                         : outline);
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
