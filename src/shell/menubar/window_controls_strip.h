// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <functional>
#include <algorithm>
#include <memory>

#include "ui/animation.h"
#include "ui/geometry.h"
#include "ui/view.h"

namespace cutefish::shell {

// The three buttons of a fullscreen window, kept behind the menu bar's left
// edge. A transparent sensor lies over the bar's left corner and takes no room
// from it; with the pointer in it the whole bar slides to the right, unshrunk,
// and shows a drawer, a fifth darker than the bar, with close, minimize and
// leave fullscreen (cyan), laid out as the title bar's controls are. It is
// sensor-free while no fullscreen window is on the bar's output.
class WindowControlsStrip final : public ui::View
{
public:
    enum class Button { Close, Minimize, ExitFullscreen };

    static constexpr double kHot = 6;
    // The title bar's own controls: 22 px, 6 apart, 7 from the edge.
    static constexpr double kDrawer = 82;
    static constexpr double kHint = 46;

    WindowControlsStrip();

    // A fullscreen window is on the bar's output.
    void setAvailable(bool available);
    // The bar's solid fill: the drawer is darker than it, in either theme.
    void setBarFill(const ui::Color &fill);
    // Four chevrons that fade and run to the left, for the first time.
    void setHint(bool hint);
    bool isOpen() const { return m_open > 0.5; }
    // How far the bar's contents are pushed to the right.
    // While the hint shows, it pushes them aside for its arrows; the arrows fade
    // as the pointer enters them and the room goes back.
    double shift() const { return std::max(m_open * kDrawer, m_hintAmount * kHint); }
    // The strip's width over the bar: the sensor, the hint or the drawer.
    double overlayWidth() const;

    std::function<void(Button)> onActivated;
    std::function<void()> onOpened;

    bool acceptsPointer() const override { return m_available; }
    ui::CursorShape cursorShape() const override { return ui::CursorShape::Pointer; }

protected:
    void pointerEnter() override;
    void pointerLeave() override;
    void pointerMove(const ui::PointerEvent &event) override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    void paint(ui::Painter &painter) override;

private:
    int buttonAt(const ui::PointF &position) const;
    ui::RectF buttonRect(int index) const;
    void slideTo(double target);
    void slideHint(double target);
    void updateWidth();

    bool m_available = false;
    bool m_hint = false;
    bool m_hovering = false;
    double m_open = 0;
    double m_from = 0;
    double m_to = 0;
    double m_phase = 0;
    double m_hintAmount = 0;
    double m_hintFrom = 0;
    double m_hintTo = 0;
    int m_hover = -1;
    int m_pressed = -1;
    ui::Color m_fill{0x20, 0x20, 0x20, 255};
    std::unique_ptr<ui::Animation> m_slide;
    std::unique_ptr<ui::Animation> m_chevrons;
    std::unique_ptr<ui::Animation> m_hintSlide;
};

} // namespace cutefish::shell
