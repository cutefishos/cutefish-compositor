// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/window_controls_strip.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "ui/painter.h"
#include "ui/path.h"
#include "ui/window.h"

namespace cutefish::shell {

namespace {

// The title bar's coloured controls: a 14 px dot in a 22 px slot, the slots 1
// px apart.
constexpr double kButton = 22;
constexpr double kDot = 14;
constexpr double kGap = 1;
constexpr double kLeft = 7;
constexpr double kShadow = 6;

// Close, minimize, and leave fullscreen: cyan, not the zoom's green.
// Close and minimize are the title bar's own colours.
const ui::Color kColors[3] = {{0xEE, 0x5A, 0x6A, 255}, {0xF4, 0xB6, 0x3F, 255}, {0x38, 0xE2, 0xE2, 255}};

} // namespace

WindowControlsStrip::WindowControlsStrip()
{
    setName("window-controls");
    updateWidth();
}

void WindowControlsStrip::updateWidth()
{
    // The row gives it nothing; the bar places it over its own left edge.
    ui::LayoutHints hints;
    hints.preferredWidth = 0;
    hints.fillHeight = true;
    setLayoutHints(hints);
    setVisible(m_available);
    if (parent())
        parent()->requestLayout();
    requestPaint();
}

double WindowControlsStrip::overlayWidth() const
{
    if (!m_available)
        return 0;
    return std::max(kHot, shift());
}

void WindowControlsStrip::setAvailable(bool available)
{
    if (available == m_available)
        return;
    m_available = available;
    if (!available) {
        m_open = m_to = m_from = 0;
        m_hovering = false;
        m_hover = m_pressed = -1;
        if (m_slide)
            m_slide->stop();
        setHint(false);
    }
    updateWidth();
}

void WindowControlsStrip::setBarFill(const ui::Color &fill)
{
    // The drawer is the bar a fifth darker, whatever the theme.
    m_fill = {uint8_t(fill.r * 0.8), uint8_t(fill.g * 0.8), uint8_t(fill.b * 0.8), 255};
    requestPaint();
}

void WindowControlsStrip::setHint(bool hint)
{
    if (hint == m_hint)
        return;
    m_hint = hint;
    slideHint(hint ? 1 : 0);
    if (hint && window()) {
        if (!m_chevrons) {
            m_chevrons = std::make_unique<ui::Animation>(window());
            m_chevrons->setDuration(std::chrono::milliseconds(1000));
            m_chevrons->setEasing(ui::Animation::Easing::Linear);
            m_chevrons->setLoops(ui::Animation::Infinite);
            m_chevrons->onUpdate = [this](double value) {
                m_phase = value;
                requestPaint();
            };
        }
        m_chevrons->start();
    }
    // The chevrons are stopped once the hint has slid away, in slideHint().
    updateWidth();
}

// The hint comes in from the left edge and goes back to it, as the drawer
// does.
void WindowControlsStrip::slideHint(double target)
{
    if (!window()) {
        m_hintAmount = target;
        return;
    }
    if (!m_hintSlide) {
        m_hintSlide = std::make_unique<ui::Animation>(window());
        m_hintSlide->setDuration(std::chrono::milliseconds(220));
        m_hintSlide->setEasing(ui::Animation::Easing::OutCubic);
        m_hintSlide->onUpdate = [this](double value) {
            m_hintAmount = m_hintFrom + (m_hintTo - m_hintFrom) * value;
            if (m_hintAmount <= 0 && m_chevrons)
                m_chevrons->stop();
            updateWidth();
        };
    }
    m_hintFrom = m_hintAmount;
    m_hintTo = target;
    m_hintSlide->stop();
    m_hintSlide->start();
}

void WindowControlsStrip::slideTo(double target)
{
    if (!window() || target == m_to)
        return;
    if (!m_slide) {
        m_slide = std::make_unique<ui::Animation>(window());
        m_slide->setDuration(std::chrono::milliseconds(200));
        m_slide->setEasing(ui::Animation::Easing::OutCubic);
        m_slide->onUpdate = [this](double value) {
            m_open = m_from + (m_to - m_from) * value;
            updateWidth();
        };
    }
    m_from = m_open;
    m_to = target;
    m_slide->stop();
    m_slide->start();
}

ui::RectF WindowControlsStrip::buttonRect(int index) const
{
    const double y = (geometry().height - kButton) / 2;
    return {kLeft + index * (kButton + kGap), y, kButton, kButton};
}

int WindowControlsStrip::buttonAt(const ui::PointF &position) const
{
    for (int i = 0; i < 3; ++i) {
        ui::RectF rect = buttonRect(i);
        rect = {rect.x - kGap / 2, 0, rect.width + kGap, geometry().height};
        if (position.x >= rect.x && position.x < rect.x + rect.width && position.y >= rect.y
            && position.y < rect.y + rect.height)
            return i;
    }
    return -1;
}

void WindowControlsStrip::pointerEnter()
{
    if (!m_available)
        return;
    m_hovering = true;
    if (m_hint)
        setHint(false);
    if (m_to < 1 && onOpened)
        onOpened();
    slideTo(1);
}

void WindowControlsStrip::pointerLeave()
{
    m_hovering = false;
    m_hover = m_pressed = -1;
    slideTo(0);
    requestPaint();
}

void WindowControlsStrip::pointerMove(const ui::PointerEvent &event)
{
    const int hover = m_open > 0.5 ? buttonAt(event.position) : -1;
    if (hover != m_hover) {
        m_hover = hover;
        requestPaint();
    }
}

void WindowControlsStrip::pointerPress(const ui::PointerEvent &event)
{
    m_pressed = m_open > 0.5 ? buttonAt(event.position) : -1;
}

void WindowControlsStrip::pointerRelease(const ui::PointerEvent &event)
{
    const int pressed = std::exchange(m_pressed, -1);
    if (pressed < 0 || pressed != buttonAt(event.position) || !onActivated)
        return;
    // The drawer goes back under the bar as the action is taken.
    m_hover = -1;
    slideTo(0);
    onActivated(static_cast<Button>(pressed));
}

void WindowControlsStrip::paint(ui::Painter &painter)
{
    const double width = geometry().width;
    const double height = geometry().height;
    if (m_open > 0.001) {
        const double drawer = std::min(width, m_open * kDrawer);
        painter.fillRect({0, 0, drawer, height}, m_fill);
        // The bar casts a light shadow onto the drawer it slid off.
        for (int i = 0; i < int(kShadow); ++i) {
            const double fade = 1.0 - double(i) / kShadow;
            painter.fillRect({drawer - 1 - i, 0, 1, height},
                             ui::Color{0, 0, 0, uint8_t(std::lround(46 * fade * fade))});
        }
        const double shown = std::clamp((m_open - 0.35) / 0.65, 0.0, 1.0);
        if (shown <= 0)
            return;
        for (int i = 0; i < 3; ++i) {
            const ui::RectF rect = buttonRect(i);
            ui::Color color = kColors[i];
            if (i == m_pressed && i == m_hover)
                color = {uint8_t(color.r * 0.8), uint8_t(color.g * 0.8), uint8_t(color.b * 0.8), 255};
            color.a = uint8_t(std::lround(255 * shown));
            // The dot with the title bar's hairline rim inside it.
            const ui::Rect plate = painter.snappedRect({rect.x + (rect.width - kDot) / 2,
                                                        rect.y + (rect.height - kDot) / 2, kDot, kDot});
            painter.fillDeviceRoundedRect(plate, plate.width / 2.0, color);
            painter.strokeDeviceRoundedRect(plate, plate.width / 2.0,
                                            ui::Color{0, 0, 0, uint8_t(std::lround(31 * shown))},
                                            0.5 * painter.scale());
            if (i != m_hover || shown < 1)
                continue;
            // The glyph shows on the hovered button, dark on its colour.
            const ui::Color ink{0, 0, 0, 170};
            const double cx = rect.x + rect.width / 2;
            const double cy = rect.y + rect.height / 2;
            ui::Path glyph;
            if (i == 0) {
                glyph.moveTo({cx - 2.6, cy - 2.6});
                glyph.lineTo({cx + 2.6, cy + 2.6});
                glyph.moveTo({cx + 2.6, cy - 2.6});
                glyph.lineTo({cx - 2.6, cy + 2.6});
            } else if (i == 1) {
                glyph.moveTo({cx - 3, cy});
                glyph.lineTo({cx + 3, cy});
            } else {
                // Two corners folding in: leave fullscreen.
                glyph.moveTo({cx - 3, cy - 0.5});
                glyph.lineTo({cx - 0.5, cy - 0.5});
                glyph.lineTo({cx - 0.5, cy - 3});
                glyph.moveTo({cx + 3, cy + 0.5});
                glyph.lineTo({cx + 0.5, cy + 0.5});
                glyph.lineTo({cx + 0.5, cy + 3});
            }
            painter.strokePath(glyph, ink, 1.4);
        }
        return;
    }
    if (m_hintAmount <= 0.001)
        return;
    // Four white chevrons run to the left, each fading in and out; the hint
    // itself slides in from the edge and out to it.
    const double slide = 0;
    for (int i = 0; i < 4; ++i) {
        const double t = std::fmod(m_phase + i * 0.25, 1.0);
        const double x = slide + kHint - 8 - t * (kHint - 16);
        const double alpha = std::sin(t * 3.14159265) * m_hintAmount;
        ui::Path chevron;
        chevron.moveTo({x + 3, height / 2 - 5});
        chevron.lineTo({x, height / 2});
        chevron.lineTo({x + 3, height / 2 + 5});
        painter.strokePath(chevron, ui::Color{255, 255, 255, uint8_t(std::lround(255 * alpha))}, 2);
    }
}

} // namespace cutefish::shell
