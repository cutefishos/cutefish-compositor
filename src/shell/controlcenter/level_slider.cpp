// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/level_slider.h"

#include <algorithm>
#include <cmath>

#include "render/damage.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/tiles.h"
#include "shell/osd/level_track.h"
#include "shell/shell_style.h"
#include "ui/animation.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"

namespace cutefish::shell {

static constexpr std::chrono::milliseconds kSettle {300};
static constexpr std::chrono::milliseconds kLift {150};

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
{
    setTouchBehavior(ui::TouchBehavior::Drag);
    m_track = addChild<LevelTrack>();
    m_track->setSunken(true);
    m_track->onPositionDrawn = [this] { notifyGlassHost(); };
    m_settle.setSingleShot(true);
    m_settle.setInterval(kSettle);
    m_settle.onTimeout = [this] {
        m_settling = false;
        m_gliding = false;
        if (!m_pressed)
            setVisualValue(m_value);
    };
}

LevelSlider::~LevelSlider() = default;

SliderGlassHost *LevelSlider::sliderGlassHost() const
{
    for (ui::View *view = parent(); view; view = view->parent()) {
        if (auto *host = dynamic_cast<SliderGlassHost *>(view))
            return host;
    }
    return nullptr;
}

void LevelSlider::notifyGlassHost() const
{
    if (SliderGlassHost *host = sliderGlassHost())
        host->sliderGlassChanged();
}

void LevelSlider::setLifted(bool lifted, bool animated)
{
    const double target = lifted ? 1 : 0;
    if (target == m_liftTarget && animated)
        return;
    m_liftTarget = target;
    if (m_liftAnimation)
        m_liftAnimation->stop();
    if (!animated || !window()) {
        setLift(target);
        return;
    }
    if (!m_liftAnimation) {
        m_liftAnimation = std::make_unique<ui::Animation>(window());
        m_liftAnimation->setDuration(kLift);
        m_liftAnimation->setEasing(ui::Animation::Easing::OutQuad);
        m_liftAnimation->onUpdate = [this](double t) { setLift(m_liftFrom + (m_liftTarget - m_liftFrom) * t); };
    }
    m_liftFrom = m_lift;
    m_liftAnimation->start();
}

// The knob fades into the lens its host draws over it.
void LevelSlider::setLift(double lift)
{
    if (lift == m_lift)
        return;
    m_lift = lift;
    updateKnob();
    notifyGlassHost();
}

void LevelSlider::setKnobOpacity(double opacity)
{
    opacity = std::clamp(opacity, 0.0, 1.0);
    if (opacity == m_knobOpacity)
        return;
    m_knobOpacity = opacity;
    updateKnob();
    notifyGlassHost();
}

void LevelSlider::updateKnob()
{
    m_track->setKnobOpacity(m_knobOpacity * (1 - m_lift));
    m_track->setHeld(m_lift);
}

void LevelSlider::setLine(bool line)
{
    m_track->setLine(line);
    requestLayout();
    notifyGlassHost();
}

bool LevelSlider::isLine() const
{
    return m_track->isLine();
}

double LevelSlider::fillEnd(double position) const
{
    return m_track->geometry().x + m_track->fillEnd(position);
}

void LevelSlider::setPressed(bool pressed)
{
    if (pressed == m_pressed)
        return;
    m_pressed = pressed;
    if (onPressedChanged)
        onPressedChanged();
}

// A clear lens: neither blur nor tint, whatever the glass around it, and it
// captures only as far as it bends.
render::GlassParams LevelSlider::knobGlassParams(double side)
{
    return panel::sliderLensGlass(side);
}

std::optional<render::BackdropItem> LevelSlider::knobGlass() const
{
    if (m_lift <= 0 || !window())
        return std::nullopt;
    for (const ui::View *view = this; view; view = view->parent()) {
        if (!view->isVisible())
            return std::nullopt;
    }
    // It grows about its centre, and may overhang the track's ends.
    const ui::RectF knob = m_track->knobRect();
    const double lifted = isLine() ? kLineLiftedScale : kLiftedScale;
    const double grow = 1 + (lifted - 1) * m_lift;
    const double width = knob.width * grow;
    const double height = knob.height * grow;
    const ui::PointF origin = m_track->mapToWindow(
            {knob.x + (knob.width - width) / 2, knob.y + (knob.height - height) / 2});
    render::BackdropItem item;
    item.rect = base::RectF(origin.x, origin.y, width, height);
    item.radius = height / 2;
    item.circular = true;
    item.opacity = float(m_lift * (isLine() ? m_knobOpacity : 1));
    item.glass = knobGlassParams(knob.height * lifted);
    return item;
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

std::vector<render::BackdropItem> LevelSlider::glassItems() const
{
    std::vector<render::BackdropItem> items;
    if (!window())
        return items;
    for (const ui::View *view = this; view; view = view->parent()) {
        if (!view->isVisible())
            return items;
    }
    const auto windowRect = [this](const ui::RectF &rect) {
        const ui::PointF start = m_track->mapToWindow({rect.x, rect.y});
        const ui::PointF end = m_track->mapToWindow({rect.x + rect.width, rect.y + rect.height});
        return base::RectF(start.x, start.y, end.x - start.x, end.y - start.y);
    };
    const ui::RectF track = m_track->trackRect();
    if (track.width > 0 && track.height > 0) {
        render::BackdropItem item;
        item.rect = windowRect(track);
        item.radius = item.rect.height() / 2;
        item.circular = true;
        item.glass = panel::sliderTrackGlass(isLine(), track.height);
        items.push_back(item);
    }
    if (m_lift < 1 && m_knobOpacity > 0) {
        const ui::RectF knob = m_track->knobRect();
        const float opacity = float(m_knobOpacity * (1 - m_lift));
        if (opacity > 0.001f && knob.width > 0 && knob.height > 0) {
            render::BackdropItem item;
            item.rect = windowRect(knob);
            item.radius = std::min(item.rect.width(), item.rect.height()) / 2;
            item.circular = true;
            item.opacity = opacity;
            item.glass = panel::sliderKnobGlass(isLine(), std::min(knob.width, knob.height));
            items.push_back(item);
        }
    }
    if (m_lift > 0) {
        if (const std::optional<render::BackdropItem> lens = knobGlass())
            items.push_back(*lens);
    }
    return items;
}

std::vector<render::BackdropItem> LevelSlider::glass(const ui::View *root)
{
    std::vector<render::BackdropItem> items;
    const auto visit = [&](const auto &self, const ui::View *view) -> void {
        if (const auto *slider = dynamic_cast<const LevelSlider *>(view)) {
            for (const render::BackdropItem &item : slider->glassItems())
                items.push_back(item);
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
        slider->cancelPress();
    for (const auto &child : root->children())
        cancelPresses(child.get());
}

void LevelSlider::cancelPress()
{
    setLifted(false, false);
    if (!m_pressed)
        return;
    setPressed(false);
    if (!m_settling)
        setVisualValue(m_value);
}

void LevelSlider::setRange(double from, double to, double stepSize)
{
    m_from = from;
    m_to = to;
    m_stepSize = stepSize;
    m_track->setPosition(position());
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

void LevelSlider::setIcon(std::string file)
{
    m_track->setIcon(std::move(file));
    notifyGlassHost();
}

const std::string &LevelSlider::icon() const
{
    return m_track->icon();
}

void LevelSlider::setVisualValue(double value)
{
    m_visualValue = value;
    m_track->setAnimated((m_gliding || m_glides) && !m_pressed);
    m_track->setPosition(position());
    // The resting knob and any lifted lens ride on the drawn position.
    notifyGlassHost();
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
    if (m_to == m_from || !isEnabled())
        return;
    const double step = m_stepSize > 0 ? m_stepSize : (m_to - m_from) / 20;
    m_gliding = true;
    setFromFraction(position() + angleNotches(event) * step * 5 / (m_to - m_from));
}

void LevelSlider::dragTo(double x)
{
    // A line's fill ends under the pointer; a capsule's knob is centred
    // under it.
    if (isLine()) {
        if (geometry().width > 0)
            setFromFraction(x / geometry().width);
        return;
    }
    const ui::RectF rail = m_track->trackRect();
    const double knob = m_track->knobWidth();
    const double travel = rail.width - knob;
    if (travel > 0)
        setFromFraction((x - rail.x - knob / 2) / travel);
}

void LevelSlider::layout()
{
    m_track->setDark(panel::keptDark(this) ? std::optional<bool>(true) : std::nullopt);
    m_track->setLineFill(panel::moduleOnColor(this));
    m_track->setLineColors(
            {panel::moduleTrackColor(this), panel::moduleKnobColor(this), panel::moduleKnobShadowColor(this)});
    m_track->setGeometry(localRect());
    notifyGlassHost();
}

void LevelSlider::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !isEnabled())
        return;
    setPressed(true);
    // Only where the look asks for it and something draws the lens.
    if (shellStyle().controlCenter.knob == KnobStyle::Lens && sliderGlassHost())
        setLifted(true);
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
    setPressed(false);
    setLifted(false);
    if (!m_settling)
        setVisualValue(m_value);
}

bool LevelSlider::scroll(const ui::ScrollEvent &event)
{
    wheel(event);
    return true;
}

TileSlider::TileSlider(std::string title)
{
    m_title = addChild<ui::Label>(std::move(title));
    m_title->setElide(ui::Label::Elide::Right);
    m_chevron = addChild<DetailChevron>();
    m_chevron->setVisible(false);
    m_slider = addChild<LevelSlider>();
    m_small = addChild<SvgIcon>();
    m_large = addChild<SvgIcon>();
    m_small->setVisible(false);
    m_large->setVisible(false);
}

TileSlider::~TileSlider() = default;

void TileSlider::setModule(bool module)
{
    if (module == m_module)
        return;
    m_module = module;
    m_title->setWeight(module ? panel::kModuleTitleWeight : 400);
    m_slider->setLine(module);
    m_small->setVisible(module);
    m_large->setVisible(module);
    m_chevron->setSize(module ? DetailChevron::kModuleSize : DetailChevron::kSize);
    setTracksHover(module || m_hasDetail);
    if (module) {
        m_knob = std::make_unique<HoverFade>(this, [this](double value) { m_slider->setKnobOpacity(value); });
        m_slider->setKnobOpacity(0);
        m_slider->onPressedChanged = [this] { updateKnob(); };
    } else {
        m_knob.reset();
        m_slider->setKnobOpacity(1);
        m_slider->onPressedChanged = nullptr;
    }
    requestLayout();
}

void TileSlider::setIcons(std::string small, std::string large)
{
    m_small->setFile(std::move(small));
    m_large->setFile(std::move(large));
}

void TileSlider::updateKnob()
{
    if (m_knob)
        m_knob->setShown(isHovered() || m_slider->isPressed());
}

void TileSlider::setTitle(std::string title)
{
    m_title->setText(std::move(title));
    requestLayout();
}

void TileSlider::setHasDetail(bool detail)
{
    if (detail == m_hasDetail)
        return;
    m_hasDetail = detail;
    setTracksHover(detail || m_module);
    m_chevron->setVisible(detail);
    requestLayout();
}

double TileSlider::titledHeight(const ui::Label *title, double scale)
{
    const double padding = ui::Theme::current().largeSpacing;
    const double spacing = ui::Theme::current().smallSpacing;
    return padding + alignedLabelHeight(title, title->capHeight(), scale) + spacing + LevelSlider::kHeight + padding;
}

double TileSlider::heightForWidth(double) const
{
    if (m_module)
        return kModuleHeight;
    return titledHeight(m_title, windowScale(this));
}

void TileSlider::layoutTitled(ui::Label *title, LevelSlider *slider, double width, double scale, double trailing)
{
    const double padding = ui::Theme::current().largeSpacing;
    const double spacing = ui::Theme::current().smallSpacing;
    const double inner = width - 2 * padding;
    const double labelTop = alignedLabelTop(title, title->capHeight(), scale);
    const double labelHeight = title->sizeHint().height;
    title->setGeometry({padding + 3, padding + labelTop, std::max(0.0, inner - 3 - trailing), labelHeight});
    slider->setGeometry({padding, padding + labelTop + labelHeight + spacing, inner, LevelSlider::kHeight});
}

ui::SizeF TileSlider::sizeHint() const
{
    return {0, heightForWidth(0)};
}

void TileSlider::layoutModule(double width, double scale, double titleEnd, ui::Label *title, SvgIcon *small,
                              SvgIcon *large, LevelSlider *slider)
{
    const double spacing = ui::Theme::current().smallSpacing;
    const double titleTop = kModulePadding - 2 + alignedLabelTop(title, title->capHeight(), scale);
    title->setGeometry({kModulePadding, titleTop, std::max(0.0, width - kModulePadding - titleEnd),
                        title->sizeHint().height});
    const double rowCentre = snapToDevice(kLineCentre, scale);
    const double right = width - kModuleTrailing;
    small->setGeometry({kModulePadding, rowCentre - kSmallIcon / 2, kSmallIcon, kSmallIcon});
    large->setGeometry({right - kLargeIcon, rowCentre - kLargeIcon / 2, kLargeIcon, kLargeIcon});
    const double left = kModulePadding + kSmallIcon + spacing * 1.5;
    const double end = right - kLargeIcon - spacing * 1.5;
    slider->setGeometry({left, rowCentre - LevelSlider::kHeight / 2, std::max(0.0, end - left), LevelSlider::kHeight});
}

void TileSlider::layoutAsModule()
{
    const double scale = windowScale(this);
    const double width = geometry().width;
    const ui::Color ink = panel::moduleTextColor(this);
    m_title->setColor(ink);
    m_small->setTint(ink);
    m_large->setTint(ink);
    const double chevron = DetailChevron::kModuleSize;
    layoutModule(width, scale, kModulePadding + chevron, m_title, m_small, m_large, m_slider);
    // Across from the title's capitals.
    const double capCentre = m_title->geometry().y + m_title->baselineOffset() - m_title->capHeight() / 2;
    m_chevron->setColor(panel::moduleChevronColor(this));
    m_chevron->setGeometry({width - kModuleTrailing - chevron, snapToDevice(capCentre - chevron / 2, scale), chevron,
                            chevron});
}

void TileSlider::layout()
{
    if (m_module) {
        layoutAsModule();
        return;
    }
    const double padding = ui::Theme::current().largeSpacing;
    const double scale = windowScale(this);
    const double width = geometry().width - 2 * padding;
    const double labelTop = alignedLabelTop(m_title, m_title->capHeight(), scale);
    double trailing = 0;
    if (m_hasDetail) {
        const double size = DetailChevron::kSize;
        const double capCenter = padding + labelTop + m_title->baselineOffset() - m_title->capHeight() / 2;
        m_chevron->setColor(panel::secondaryTextColor(this));
        m_chevron->setGeometry({padding + width - size, snapToDevice(capCenter - size / 2, scale), size, size});
        trailing = size + ui::Theme::current().smallSpacing;
    }
    m_title->setColor(panel::ink(this));
    layoutTitled(m_title, m_slider, geometry().width, scale, trailing);
}

void TileSlider::paint(ui::Painter &painter)
{
    panel::paintTile(painter, localRect(), this);
}

void TileSlider::hoverChanged()
{
    updateKnob();
    m_chevron->setShown(m_hasDetail && isHovered());
}

void TileSlider::pointerPress(const ui::PointerEvent &event)
{
    m_detailPressed = event.button == ui::MouseButton::Left && m_hasDetail;
}

void TileSlider::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_detailPressed)
        return;
    m_detailPressed = false;
    const ui::RectF rect = localRect();
    if (event.position.x >= 0 && event.position.x < rect.width && event.position.y >= 0
        && event.position.y < rect.height && !m_slider->geometry().contains(event.position) && onDetail)
        onDetail();
}

bool TileSlider::scroll(const ui::ScrollEvent &event)
{
    m_slider->wheel(event);
    return true;
}

} // namespace cutefish::shell
