// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/notification/notification_controls.h"

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "shell/notification/notification_motion.h"
#include "shell/shell_data.h"
#include "toolkit/close_button_style.h"
#include "ui/application.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/path.h"
#include "ui/theme.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

static double linear(double channel)
{
    const double c = channel / 255.0;
    return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

bool inkIsDark(ui::Color surface)
{
    const double luminance = 0.2126 * linear(surface.r) + 0.7152 * linear(surface.g) + 0.0722 * linear(surface.b);
    return 1.05 / (luminance + 0.05) >= 3;
}

ui::Color inkOn(ui::Color surface, double alpha)
{
    const ui::Color ink = inkIsDark(surface) ? ui::Color {255, 255, 255, 255} : ui::Color {0, 0, 0, 255};
    return ink.withAlpha(alpha);
}

ui::Color rgba(double red, double green, double blue, double alpha)
{
    const auto channel = [](double value) { return uint8_t(std::lround(std::clamp(value, 0.0, 1.0) * 255)); };
    return {channel(red), channel(green), channel(blue), channel(alpha)};
}

ui::Color pillFill(ui::Color surface, bool hovered, bool pressed)
{
    if (inkIsDark(surface))
        return inkOn(surface, pressed ? 0.3 : hovered ? 0.24 : 0.16);
    return inkOn(surface, pressed ? 0.16 : hovered ? 0.12 : 0.07);
}

render::GlassParams closeButtonGlass()
{
    render::GlassParams glass = ui::Theme::current().darkMode
            ? popupGlass(0.17, 0.17, 0.19, toolkit::kCloseButtonGlassAlpha)
            : popupGlass(1, 1, 1, toolkit::kCloseButtonGlassAlpha);
    glass.blurSigma = glassFixed(toolkit::kCloseButtonBlurSigma);
    return glass;
}

static constexpr double kFloatingShadowSigma = 8.0;
static constexpr double kFloatingShadowOffset = 3.0;
static constexpr double kPillShadowScale = 0.65;
static constexpr double kCloseShadowScale = 0.25;

void paintFloatingGlassChrome(ui::Painter &painter, const ui::RectF &rect, double radius,
                              ui::Corners corners, double shadowScale, double strength)
{
    if (rect.width <= 0 || rect.height <= 0)
        return;
    const bool dark = ui::Theme::current().darkMode;
    const double sigma = kFloatingShadowSigma * shadowScale;
    const double offset = kFloatingShadowOffset * shadowScale;
    painter.drawOuterShadow(rect, radius, corners, sigma,
                            rgba(0, 0, 0, (dark ? 0.18 : 0.14) * strength), {0, offset});
    painter.drawOuterShadow(rect, radius, corners, 1.5,
                            rgba(0, 0, 0, (dark ? 0.11 : 0.07) * strength), {0, 1.0});
}

ui::RectF floatingGlassVisualRect(const ui::RectF &rect, double shadowScale)
{
    const double sigma = kFloatingShadowSigma * shadowScale;
    const double offset = kFloatingShadowOffset * shadowScale;
    const double reach = ui::Painter::shadowReach(sigma);
    return rect.adjusted(-reach, std::min(0.0, offset - reach), reach, offset + reach);
}

static ui::Color glassInteractionTint(bool hovered, bool pressed)
{
    if (!hovered && !pressed)
        return {0, 0, 0, 0};
    const bool dark = ui::Theme::current().darkMode;
    if (dark)
        return rgba(1, 1, 1, pressed ? 0.15 : 0.08);
    return rgba(0, 0, 0, pressed ? 0.10 : 0.05);
}

static double smallFontSize()
{
    return ui::Theme::current().fontPointSize * 0.9 * 4 / 3;
}

static void paintCross(ui::Painter &painter, ui::PointF centre, double length, ui::Color color)
{
    const double half = length / 2;
    const double thickness = 0.5;
    for (const double sign : {1.0, -1.0}) {
        const ui::PointF along {half / std::sqrt(2.0), sign * half / std::sqrt(2.0)};
        const ui::PointF across {-sign * thickness / std::sqrt(2.0), thickness / std::sqrt(2.0)};
        ui::Path path;
        path.addPolygon({centre - along - across, centre + along - across, centre + along + across,
                         centre - along + across});
        painter.fillPath(path, color);
    }
}

ClearButton::ClearButton(ui::Window *window, Kind kind)
    : m_kind(kind)
    , m_confirm(kind == Kind::Clear)
    , m_progress(std::make_unique<Tween>(window, std::chrono::milliseconds(240), outCubic))
{
    setTracksHover(true);
    m_labelClip = addChild<ui::View>();
    m_labelClip->setClipsChildren(true);
    m_label = m_labelClip->addChild<ui::Label>(tr("Clear"));
    m_label->setWeight(500);
    m_label->setElide(ui::Label::Elide::None);
    m_label->setVisible(false);
    m_progress->onChanged = [this] {
        updateLabel();
        requestPaint();
        if (onWidthChanged)
            onWidthChanged();
    };
    m_languageChanged = ui::Application::instance()->languageChanged.connect([this] {
        m_label->setText(tr("Clear"));
        requestLayout();
        if (onWidthChanged)
            onWidthChanged();
    });
}

ClearButton::~ClearButton() = default;

void ClearButton::setFloatingGlass(bool floating)
{
    if (floating == m_floatingGlass)
        return;
    m_floatingGlass = floating;
    requestPaint();
}

ui::RectF ClearButton::visualRect() const
{
    if (m_kind == Kind::CardClose)
        return floatingGlassVisualRect(localRect(), kCloseShadowScale);
    return m_floatingGlass ? floatingGlassVisualRect(localRect(), kPillShadowScale) : localRect();
}

void ClearButton::hoverChanged()
{
    if (onHoverChanged)
        onHoverChanged();
}

void ClearButton::setConfirm(bool confirm)
{
    m_confirm = confirm;
    if (!confirm)
        setArmed(false);
}

double ClearButton::progress() const
{
    return m_progress->value();
}

void ClearButton::setArmed(bool armed)
{
    if (armed == m_armed)
        return;
    m_armed = armed;
    m_progress->setTarget(armed ? 1 : 0, true);
    if (onArmedChanged)
        onArmedChanged();
}

void ClearButton::disarmUnless(ui::PointF windowPoint)
{
    if (!m_armed)
        return;
    if (!isVisible() || !localRect().contains(mapFromWindow(windowPoint)))
        setArmed(false);
}

void ClearButton::reset()
{
    m_armed = false;
    m_hovered = false;
    m_pressed = false;
    m_progress->snap(0);
    updateLabel();
}

double ClearButton::buttonHeight() const
{
    return m_kind == Kind::Clear ? 28 : 22;
}

double ClearButton::currentWidth() const
{
    const double height = buttonHeight();
    m_label->setFontSize(smallFontSize());
    const double label = m_label->sizeHint().width;
    return height + (label + 20.0 - height) * progress();
}

void ClearButton::updateLabel()
{
    const double opacity = std::max(0.0, (progress() - 0.3) / 0.7);
    m_label->setOpacity(opacity);
    m_label->setVisible(opacity > 0);
}

void ClearButton::pointerEnter()
{
    m_hovered = true;
    if (m_kind == Kind::Clear)
        setArmed(true);
    requestPaint();
}

void ClearButton::pointerLeave()
{
    m_hovered = false;
    if (m_kind == Kind::Clear)
        setArmed(false);
    requestPaint();
}

void ClearButton::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left)
        return;
    m_pressed = true;
    requestPaint();
}

void ClearButton::pointerRelease(const ui::PointerEvent &event)
{
    if (!m_pressed)
        return;
    m_pressed = false;
    requestPaint();
    if (!localRect().contains(event.position))
        return;
    if (m_confirm && !m_armed) {
        setArmed(true);
        return;
    }
    setArmed(false);
    if (onClicked)
        onClicked();
}

void ClearButton::enabledChanged()
{
    if (!isEnabled() && m_kind == Kind::Clear)
        setArmed(false);
}

void ClearButton::layout()
{
    m_labelClip->setGeometry(localRect());
    m_label->setFontSize(smallFontSize());
    const ui::SizeF size = m_label->sizeHint();
    const double margin = 10.0;
    m_label->setGeometry({geometry().width - margin - size.width, (geometry().height - size.height) / 2, size.width,
                          size.height});
}

void ClearButton::paint(ui::Painter &painter)
{
    const ui::Theme &theme = ui::Theme::current();
    const ui::RectF rect = localRect();
    const double radius = rect.height / 2;
    if (m_floatingGlass) {
        paintFloatingGlassChrome(painter, rect, radius, ui::Corners::Circular, kPillShadowScale);
        if (const ui::Color tint = glassInteractionTint(m_hovered, m_pressed); tint.a > 0)
            painter.fillRoundedRect(rect, radius, tint, ui::Corners::Circular);
    } else if (m_kind == Kind::Clear) {
        painter.drawSmoothRectangle(rect, radius, pillFill(theme.background, m_hovered, m_pressed));
    } else {
        const bool raised = m_pressed || m_hovered || progress() > 0;
        paintFloatingGlassChrome(painter, rect, radius, ui::Corners::Circular, kCloseShadowScale);
        const toolkit::CloseButtonColor fill = toolkit::closeButtonFill(theme.darkMode, m_pressed, raised);
        painter.fillRoundedRect(rect, radius, rgba(fill.red, fill.green, fill.blue, fill.alpha),
                                ui::Corners::Circular);
        const toolkit::CloseButtonColor border = toolkit::closeButtonBorder(theme.darkMode);
        const ui::Rect device = painter.deviceRect(rect);
        painter.strokeDeviceRoundedRect(device, device.height / 2.0,
                                        rgba(border.red, border.green, border.blue, border.alpha), 1.0);
    }

    const double glyphOpacity = 1 - std::min(1.0, progress() / 0.5);
    if (glyphOpacity <= 0)
        return;
    painter.save();
    painter.multiplyOpacity(glyphOpacity);
    const double side = rect.height;
    if (m_kind == Kind::Clear) {
        const double length = 7 * std::sqrt(2.0);
        const bool dark = theme.darkMode;
        const ui::Color ink = dark ? rgba(1, 1, 1, 0.86) : rgba(0, 0, 0, 0.68);
        paintCross(painter, {side / 2, side / 2}, length, ink);
    } else {
        painter.multiplyOpacity(0.72);
        paintCross(painter, {side / 2, side / 2}, 7 * std::sqrt(2.0), theme.text);
    }
    painter.restore();
}

PillButton::PillButton(std::string text)
{
    m_label = addChild<ui::Label>(std::move(text));
    m_label->setWeight(500);
    m_label->setElide(ui::Label::Elide::None);
}

void PillButton::setText(std::string text)
{
    m_label->setText(std::move(text));
    requestLayout();
}

void PillButton::setFloatingGlass(bool floating)
{
    if (floating == m_floatingGlass)
        return;
    m_floatingGlass = floating;
    requestPaint();
}

ui::RectF PillButton::visualRect() const
{
    return m_floatingGlass ? floatingGlassVisualRect(localRect(), kPillShadowScale) : localRect();
}

double PillButton::preferredWidth() const
{
    m_label->setFontSize(smallFontSize());
    return m_label->sizeHint().width + 22.0;
}

void PillButton::pointerEnter()
{
    m_hovered = true;
    requestPaint();
}

void PillButton::pointerLeave()
{
    m_hovered = false;
    requestPaint();
}

void PillButton::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left)
        return;
    m_pressed = true;
    requestPaint();
}

void PillButton::pointerRelease(const ui::PointerEvent &event)
{
    if (!m_pressed)
        return;
    m_pressed = false;
    requestPaint();
    if (localRect().contains(event.position) && onClicked)
        onClicked();
}

void PillButton::layout()
{
    m_label->setFontSize(smallFontSize());
    const ui::SizeF size = m_label->sizeHint();
    m_label->setGeometry({(geometry().width - size.width) / 2, (geometry().height - size.height) / 2, size.width,
                          size.height});
}

void PillButton::paint(ui::Painter &painter)
{
    const ui::RectF rect = localRect();
    const double radius = rect.height / 2;
    if (m_floatingGlass) {
        paintFloatingGlassChrome(painter, rect, radius, ui::Corners::Circular, kPillShadowScale);
        if (const ui::Color tint = glassInteractionTint(m_hovered, m_pressed); tint.a > 0)
            painter.fillRoundedRect(rect, radius, tint, ui::Corners::Circular);
        return;
    }
    painter.drawSmoothRectangle(rect, radius, pillFill(ui::Theme::current().background, m_hovered, m_pressed));
}

GlassPill::GlassPill(std::string text)
{
    m_label = addChild<ui::Label>(std::move(text));
    m_label->setWeight(600);
}

void GlassPill::setText(std::string text)
{
    m_label->setText(std::move(text));
    requestLayout();
}

double GlassPill::preferredWidth(double maxWidth) const
{
    m_label->setFontSize(smallFontSize());
    return std::min(maxWidth, m_label->sizeHint().width + 24.0);
}

ui::RectF GlassPill::visualRect() const
{
    return floatingGlassVisualRect(localRect(), kPillShadowScale);
}

void GlassPill::layout()
{
    m_label->setFontSize(smallFontSize());
    const ui::SizeF size = m_label->sizeHint();
    const double pad = 12.0;
    const double textWidth = std::max(0.0, geometry().width - pad * 2);
    m_label->setGeometry({pad, (geometry().height - size.height) / 2, textWidth, size.height});
}

void GlassPill::paint(ui::Painter &painter)
{
    const ui::RectF rect = localRect();
    paintFloatingGlassChrome(painter, rect, rect.height / 2, ui::Corners::Circular, kPillShadowScale);
}

} // namespace cutefish::shell
