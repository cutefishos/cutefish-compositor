// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/level_slider.h"

#include <algorithm>
#include <cmath>

#include "render/damage.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/tiles.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"

namespace cutefish::shell {

static constexpr std::chrono::milliseconds kSettle {300};

double snapToDevice(double value, double scale)
{
    return std::round(value * scale) / scale;
}

double alignedLabelTop(const ui::Label *label, double textBaseline, double scale)
{
    return snapToDevice(textBaseline - label->baselineOffset(), scale);
}

double alignedLabelHeight(const ui::Label *label, double textBaseline, double scale)
{
    return label->sizeHint().height + alignedLabelTop(label, textBaseline, scale);
}

static double windowScale(const ui::View *view)
{
    const ui::Window *window = view->window();
    return window && window->scale() > 0 ? window->scale() : 1;
}

// Wheel notches in 120ths, positive away from the user; a touchpad's pixels
// count twelve times as much.
static double angleNotches(const ui::ScrollEvent &event)
{
    const double y = event.value120Y != 0 ? -event.value120Y : -event.deltaY * 12;
    const double x = event.value120X != 0 ? -event.value120X : -event.deltaX * 12;
    return (y != 0 ? y : -x) / 120;
}

LevelSlider::LevelSlider()
    : m_lift(this, [this](double) {
        requestPaint();
        knobGlassChanged();
    })
{
    m_settle.setSingleShot(true);
    m_settle.setInterval(kSettle);
    m_settle.onTimeout = [this] {
        m_settling = false;
        if (!m_pressed)
            setVisualValue(m_value);
    };
}

KnobGlassHost *LevelSlider::knobGlassHost() const
{
    for (const ui::View *view = parent(); view; view = view->parent()) {
        if (auto *host = dynamic_cast<KnobGlassHost *>(const_cast<ui::View *>(view)))
            return host;
    }
    return nullptr;
}

void LevelSlider::knobGlassChanged() const
{
    if (KnobGlassHost *host = knobGlassHost())
        host->knobGlassChanged();
}

std::vector<render::BackdropItem> LevelSlider::knobGlass(const ui::View *root)
{
    std::vector<render::BackdropItem> items;
    const auto visit = [&](const auto &self, const ui::View *view) -> void {
        if (const auto *slider = dynamic_cast<const LevelSlider *>(view)) {
            if (const std::optional<render::BackdropItem> knob = slider->knobGlass())
                items.push_back(*knob);
        }
        for (const auto &child : view->children())
            self(self, child.get());
    };
    if (root)
        visit(visit, root);
    return items;
}

void LevelSlider::cancelPresses(ui::View *root)
{
    if (!root)
        return;
    if (auto *slider = dynamic_cast<LevelSlider *>(root))
        slider->cancelPress(false);
    for (const auto &child : root->children())
        cancelPresses(child.get());
}

render::GlassParams LevelSlider::knobGlassParams()
{
    return shellGlass(GlassRole::Knob, {kKnobWidth * kLiftedScale, kKnobHeight * kLiftedScale});
}

ui::RectF LevelSlider::knobRect(double lift) const
{
    const double scale = windowScale(this);
    const double width = geometry().width;
    const double filled = std::clamp(snapToDevice(width * position(), scale), 0.0, width);
    const double grow = 1 + (kLiftedScale - 1) * lift;
    const double knobWidth = kKnobWidth * grow;
    const double knobHeight = kKnobHeight * grow;
    // Centred on the fill's end, kept on the line; lifted, it may overhang
    // the ends.
    const double restX = std::clamp(filled - kKnobWidth / 2, 0.0, std::max(0.0, width - kKnobWidth));
    const double centre = restX + kKnobWidth / 2;
    return {centre - knobWidth / 2, (geometry().height - knobHeight) / 2, knobWidth, knobHeight};
}

std::optional<render::BackdropItem> LevelSlider::knobGlass() const
{
    const double lift = m_lift.value();
    if (lift <= 0 || m_knobOpacity <= 0 || !window())
        return std::nullopt;
    for (const ui::View *view = this; view; view = view->parent()) {
        if (!view->isVisible())
            return std::nullopt;
    }
    const ui::RectF knob = knobRect(lift);
    const ui::PointF origin = mapToWindow({knob.x, knob.y});
    render::BackdropItem item;
    item.rect = base::RectF(origin.x, origin.y, knob.width, knob.height);
    item.radius = knob.height / 2;
    item.circular = true;
    item.opacity = float(lift * m_knobOpacity);
    item.glass = knobGlassParams();
    return item;
}

void LevelSlider::setRange(double from, double to, double stepSize)
{
    m_from = from;
    m_to = to;
    m_stepSize = stepSize;
    requestPaint();
}

void LevelSlider::setValue(double value)
{
    m_value = value;
    if (!m_pressed && !m_settling)
        setVisualValue(value);
}

double LevelSlider::position() const
{
    return m_to > m_from ? std::clamp((m_visualValue - m_from) / (m_to - m_from), 0.0, 1.0) : 0;
}

void LevelSlider::setKnobOpacity(double opacity)
{
    opacity = std::clamp(opacity, 0.0, 1.0);
    if (opacity == m_knobOpacity)
        return;
    m_knobOpacity = opacity;
    requestPaint();
}

void LevelSlider::setVisualValue(double value)
{
    m_visualValue = value;
    requestPaint();
    if (m_lift.value() > 0)
        knobGlassChanged();
}

void LevelSlider::setFromFraction(double fraction)
{
    fraction = std::clamp(fraction, 0.0, 1.0);
    double value = m_from + fraction * (m_to - m_from);
    if (m_stepSize > 0)
        value = m_from + std::round((value - m_from) / m_stepSize) * m_stepSize;
    value = std::clamp(value, std::min(m_from, m_to), std::max(m_from, m_to));
    if (value == m_visualValue)
        return;
    m_settling = true;
    setVisualValue(value);
    m_settle.start();
    if (onMoved)
        onMoved(value);
}

void LevelSlider::wheel(const ui::ScrollEvent &event)
{
    if (m_to == m_from)
        return;
    const double step = m_stepSize > 0 ? m_stepSize : (m_to - m_from) / 20;
    setFromFraction(position() + angleNotches(event) * step * 5 / (m_to - m_from));
}

void LevelSlider::dragTo(double x)
{
    if (geometry().width > 0)
        setFromFraction(x / geometry().width);
}

void LevelSlider::paint(ui::Painter &painter)
{
    const double scale = painter.scale();
    const double width = geometry().width;
    const double y = snapToDevice((geometry().height - kLineThickness) / 2, scale);
    const ui::RectF line {0, y, width, kLineThickness};
    const double radius = kLineThickness / 2;
    painter.fillRoundedRect(line, radius, panel::moduleFillColor(this));
    const double filled = std::clamp(snapToDevice(width * position(), scale), 0.0, width);
    const double lift = m_lift.value();
    // Held, the fill deepens a little.
    const ui::Color fill = panel::levelFillColor(this);
    const double deepen = 1 - 0.12 * lift;
    const ui::Color held {uint8_t(std::lround(fill.r * deepen)), uint8_t(std::lround(fill.g * deepen)),
                          uint8_t(std::lround(fill.b * deepen)), fill.a};
    if (filled > 0)
        painter.fillRoundedRect({0, y, std::max(filled, kLineThickness), kLineThickness}, radius, held);
    if (m_knobOpacity <= 0)
        return;
    // Held, it fades into the lens the compositor draws over it (knobGlass()).
    const double alpha = m_knobOpacity * (1 - lift);
    if (alpha <= 0)
        return;
    ui::RectF knob = knobRect(lift);
    knob = {snapToDevice(knob.x, scale), snapToDevice(knob.y, scale), knob.width, knob.height};
    const double knobRadius = knob.height / 2;
    painter.fillRoundedRect({knob.x - 0.5, knob.y, knob.width + 1, knob.height + 1}, knobRadius + 0.5,
                            ui::Color {0, 0, 0, uint8_t(std::lround(40 * alpha))});
    painter.fillRoundedRect(knob, knobRadius, ui::Color::rgb(0xEDEDF0).withAlpha(alpha));
}

void LevelSlider::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left)
        return;
    m_pressed = true;
    // Only where something draws the lens it lifts into.
    if (knobGlassHost())
        m_lift.setShown(true);
    if (onPressedChanged)
        onPressedChanged();
    dragTo(event.position.x);
}

void LevelSlider::pointerMove(const ui::PointerEvent &event)
{
    if (m_pressed)
        dragTo(event.position.x);
}

void LevelSlider::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_pressed)
        return;
    m_pressed = false;
    m_lift.setShown(false);
    if (onPressedChanged)
        onPressedChanged();
    if (!m_settling)
        setVisualValue(m_value);
    requestPaint();
}

void LevelSlider::cancelPress(bool animated)
{
    if (animated)
        m_lift.setShown(false);
    else
        m_lift.jumpTo(false);
    if (!m_pressed)
        return;
    m_pressed = false;
    if (onPressedChanged)
        onPressedChanged();
    if (!m_settling)
        setVisualValue(m_value);
    requestPaint();
}

bool LevelSlider::scroll(const ui::ScrollEvent &event)
{
    wheel(event);
    return true;
}

TileSlider::TileSlider(std::string title)
    : m_knob(this, [this](double value) { m_slider->setKnobOpacity(value); })
{
    m_title = addChild<ui::Label>(std::move(title));
    m_title->setElide(ui::Label::Elide::Right);
    m_title->setWeight(panel::kModuleTitleWeight);
    m_small = addChild<SvgIcon>();
    m_large = addChild<SvgIcon>();
    m_slider = addChild<LevelSlider>();
    m_slider->onPressedChanged = [this] { updateKnob(); };
    m_chevron = addChild<DetailChevron>();
    setTracksHover(true);
}

void TileSlider::setTitle(std::string title)
{
    m_title->setText(std::move(title));
    requestLayout();
}

void TileSlider::setIcons(std::string small, std::string large)
{
    m_small->setFile(std::move(small));
    m_large->setFile(std::move(large));
}

void TileSlider::setHasDetail(bool detail)
{
    if (detail == m_hasDetail)
        return;
    m_hasDetail = detail;
    m_chevron->setShown(detail && isHovered());
    requestLayout();
}

double TileSlider::heightForWidth(double) const
{
    return kHeight;
}

ui::SizeF TileSlider::sizeHint() const
{
    return {0, kHeight};
}

void TileSlider::layoutModule(double width, double scale, double titleEnd, ui::Label *title, SvgIcon *small,
                              SvgIcon *large, LevelSlider *slider)
{
    const double spacing = ui::Theme::current().smallSpacing;
    const double titleTop = kPadding - 2 + alignedLabelTop(title, title->capHeight(), scale);
    title->setGeometry({kPadding, titleTop, std::max(0.0, width - kPadding - titleEnd), title->sizeHint().height});
    const double rowCentre = snapToDevice(kLineCentre, scale);
    const double right = width - kTrailingPadding;
    small->setGeometry({kPadding, rowCentre - kSmallIcon / 2, kSmallIcon, kSmallIcon});
    large->setGeometry({right - kLargeIcon, rowCentre - kLargeIcon / 2, kLargeIcon, kLargeIcon});
    const double left = kPadding + kSmallIcon + spacing * 1.5;
    const double end = right - kLargeIcon - spacing * 1.5;
    slider->setGeometry({left, rowCentre - LevelSlider::kHeight / 2, std::max(0.0, end - left), LevelSlider::kHeight});
}

void TileSlider::layout()
{
    const double scale = windowScale(this);
    const double width = geometry().width;
    const ui::Color ink = panel::moduleTextColor();
    m_title->setColor(ink);
    m_small->setTint(ink);
    m_large->setTint(ink);
    const double chevronSize = DetailChevron::kSize;
    layoutModule(width, scale, kPadding + chevronSize, m_title, m_small, m_large, m_slider);
    // Across from the title's capitals.
    const double capCentre = m_title->geometry().y + m_title->baselineOffset() - m_title->capHeight() / 2;
    m_chevron->setGeometry({width - kTrailingPadding - chevronSize, snapToDevice(capCentre - chevronSize / 2, scale),
                            chevronSize, chevronSize});
}

void TileSlider::updateKnob()
{
    m_knob.setShown(isHovered() || m_slider->isPressed());
}

void TileSlider::hoverChanged()
{
    updateKnob();
    m_chevron->setShown(isHovered() && m_hasDetail);
}

void TileSlider::pointerPress(const ui::PointerEvent &event)
{
    if (event.button == ui::MouseButton::Left)
        m_pressed = true;
}

void TileSlider::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_pressed)
        return;
    m_pressed = false;
    const ui::RectF rect = localRect();
    const bool inside = event.position.x >= 0 && event.position.y >= 0 && event.position.x < rect.width
            && event.position.y < rect.height;
    if (inside && m_hasDetail && onDetail)
        onDetail();
}

bool TileSlider::scroll(const ui::ScrollEvent &event)
{
    m_slider->wheel(event);
    return true;
}

} // namespace cutefish::shell
