// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "base/timer.h"
#include "input/xkb_tracker.h"
#include "ui/view.h"

namespace cutefish::ui {
class Label;
}

namespace cutefish::toolkit {

// One instance per input boundary. The view produces individual keys and
// never needs a reference to the text being edited.
class OnScreenKeyboard final : public ui::View
{
public:
    OnScreenKeyboard();
    static int preferredHeight(int width, int height);

    // Empty layout names mean the system default. The optional second
    // layout is local to this view and never changes the seat's keymap.
    void configure(const std::string &layout, const std::string &alternate, bool numeric);
    void cancel();
    void press(int32_t id, ui::PointF position);
    void move(int32_t id, ui::PointF position);
    void release(int32_t id);

    std::function<void(const ui::KeyEvent &)> onKey;
    std::function<void()> onDismiss;

    bool acceptsPointer() const override { return true; }

private:
    struct Key {
        uint32_t code;
        ui::Label *label;
        ui::Label *hint;
        ui::RectF bounds;
        ui::KeyEvent event;
        ui::KeyEvent alternate;
    };

    struct Press {
        int32_t id;
        size_t index;
        ui::PointF origin;
        bool consumed = false;
        bool alternate = false;
    };

    void layout() override;
    void paint(ui::Painter &painter) override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerMove(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    void updateKeys();
    bool hasAlternateLayout() const;
    void setShift(bool shifted);
    void send(const ui::KeyEvent &event);

    input::XkbTracker m_layout;
    std::string m_otherLayout;
    std::vector<Key> m_keys;
    std::optional<Press> m_press;
    bool m_numeric = false;
    bool m_shift = false;
    bool m_caps = false;
    std::chrono::steady_clock::time_point m_lastShift {};
    base::Timer m_repeat;
};

} // namespace cutefish::toolkit
