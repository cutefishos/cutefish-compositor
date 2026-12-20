// SPDX-License-Identifier: BSD-3-Clause

#include "toolkit/on_screen_keyboard.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <linux/input-event-codes.h>

#include "core/main_loop.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace cutefish::toolkit {
namespace {

using namespace std::chrono_literals;
constexpr int kPointer = -1;

// Key positions, independent of the language, variant and Shift level.
struct Slot {
    uint32_t code;
    double width = 1;
};

using Rows = std::vector<std::vector<Slot>>;
const Rows letters {
    {{KEY_1}, {KEY_2}, {KEY_3}, {KEY_4}, {KEY_5}, {KEY_6}, {KEY_7}, {KEY_8}, {KEY_9},
     {KEY_0}, {KEY_MINUS}, {KEY_EQUAL}, {KEY_BACKSPACE, 1.5}},
    {{KEY_Q}, {KEY_W}, {KEY_E}, {KEY_R}, {KEY_T}, {KEY_Y}, {KEY_U}, {KEY_I}, {KEY_O},
     {KEY_P}, {KEY_LEFTBRACE}, {KEY_RIGHTBRACE}, {KEY_BACKSLASH}},
    {{KEY_GRAVE}, {KEY_A}, {KEY_S}, {KEY_D}, {KEY_F}, {KEY_G}, {KEY_H}, {KEY_J}, {KEY_K},
     {KEY_L}, {KEY_SEMICOLON}, {KEY_APOSTROPHE}, {KEY_ENTER, 1.8}},
    {{KEY_LEFTSHIFT, 1.7}, {KEY_Z}, {KEY_X}, {KEY_C}, {KEY_V}, {KEY_B}, {KEY_N}, {KEY_M},
     {KEY_COMMA}, {KEY_DOT}, {KEY_SLASH}, {KEY_RIGHTSHIFT, 1.7}},
    {{KEY_ESC, 1.2}, {KEY_TAB, 1.2}, {KEY_LANGUAGE, 1.4}, {KEY_SPACE, 6}, {KEY_LEFT, 1.2},
     {KEY_RIGHT, 1.2}, {KEY_CLOSE, 1.4}},
};

const Rows numbers {
    {{KEY_1}, {KEY_2}, {KEY_3}, {KEY_BACKSPACE}},
    {{KEY_4}, {KEY_5}, {KEY_6}, {KEY_MINUS}},
    {{KEY_7}, {KEY_8}, {KEY_9}, {KEY_COMMA}},
    {{KEY_LANGUAGE}, {KEY_0}, {KEY_DOT}, {KEY_ENTER}},
    {{KEY_LEFT}, {KEY_RIGHT}, {KEY_CLOSE, 2}},
};

bool isShift(uint32_t code)
{
    return code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT;
}

std::string layoutLabel(std::string name)
{
    if (name.empty())
        return "US";
    name = name.substr(0, name.find('-'));
    for (char &c : name) {
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
    }
    return name;
}

ui::KeyEvent keyEvent(uint32_t code, uint32_t sym)
{
    ui::KeyEvent event;
    event.key = sym;
    event.keycode = code;
    const auto cp = xkb_keysym_to_utf32(sym);
    char utf8[8] {};
    if (cp >= 0x20 && cp != 0x7f && xkb_keysym_to_utf8(sym, utf8, sizeof(utf8)) > 0)
        event.text = utf8;
    return event;
}

} // namespace

OnScreenKeyboard::OnScreenKeyboard()
    : m_repeat(core::mainLoop())
{
    setName("on-screen-keyboard");
    m_repeat.setSingleShot(true);
    m_repeat.onTimeout = [this] {
        if (!m_press || !isVisible() || !isEnabled())
            return;
        m_press->consumed = true;
        const auto event = m_keys[m_press->index].event;
        m_repeat.start(70ms);
        send(event);
    };
}

int OnScreenKeyboard::preferredHeight(int width, int height)
{
    const int limit = std::clamp(width / 2, 220, 400);
    return std::clamp(int(std::round(height * 0.4)), 0, limit);
}

void OnScreenKeyboard::configure(const std::string &layout, const std::string &alternate, bool numeric)
{
    cancel();
    setShift(false);
    m_caps = false;
    m_lastShift = {};
    m_numeric = numeric;
    if (m_layout.layoutName() != layout && !m_layout.updateKeyboardLayout(layout))
        m_layout.updateKeyboardLayout({});
    m_otherLayout = alternate.empty() ? "us" : alternate;
    updateKeys();
}

void OnScreenKeyboard::updateKeys()
{
    requestLayout();
    requestPaint();
}

void OnScreenKeyboard::setShift(bool shifted)
{
    if (m_shift == shifted)
        return;
    m_shift = shifted;
    m_layout.updateKey(KEY_LEFTSHIFT, shifted);
    updateKeys();
}

void OnScreenKeyboard::layout()
{
    const ui::RectF area = localRect();
    const auto &rows = m_numeric ? numbers : letters;
    const double width = std::min(area.width, m_numeric ? 540.0 : 1600.0);
    const double padding = std::clamp(width * 0.009, 3.0, 12.0);
    const double height = std::max(0.0, area.height - 2 * padding) / rows.size();
    const auto &theme = ui::Theme::current();
    const auto label = [this] {
        auto *view = addChild<ui::Label>();
        view->setTextAlignment(ui::Label::TextAlignment::Center);
        view->setVerticallyCentered(true);
        view->setElide(ui::Label::Elide::None);
        return view;
    };
    size_t i = 0;
    for (size_t row = 0; row < rows.size(); ++row) {
        double units = 0;
        for (const Slot &slot : rows[row])
            units += slot.width;
        double x = (area.width - width) / 2 + padding;
        for (const Slot &slot : rows[row]) {
            if (i == m_keys.size())
                m_keys.push_back({slot.code, label(), label(), {}, {}, {}});
            Key &key = m_keys[i++];
            key.code = slot.code;
            const double w = std::max(0.0, width - 2 * padding) * slot.width / units;
            key.bounds = {x, padding + row * height, w, height};
            x += w;
            uint32_t sym = m_layout.keysym(slot.code);
            if (m_numeric) {
                if (slot.code >= KEY_1 && slot.code <= KEY_9)
                    sym = XKB_KEY_1 + slot.code - KEY_1;
                else if (slot.code == KEY_0 || slot.code == KEY_DOT || slot.code == KEY_COMMA
                         || slot.code == KEY_MINUS)
                    sym = slot.code == KEY_0 ? XKB_KEY_0 : slot.code == KEY_DOT ? XKB_KEY_period
                            : slot.code == KEY_COMMA ? XKB_KEY_comma : XKB_KEY_minus;
            }
            key.event = keyEvent(slot.code, sym);
            key.alternate = {};
            std::string text = key.event.text;
            switch (slot.code) {
            case KEY_BACKSPACE: text = "⌫"; break;
            case KEY_ENTER: text = "↵"; break;
            case KEY_LEFTSHIFT:
            case KEY_RIGHTSHIFT: text = m_caps ? "⇪" : "⇧"; break;
            case KEY_LANGUAGE:
                text = m_numeric ? "ABC" : hasAlternateLayout() ? layoutLabel(m_otherLayout) : "123";
                break;
            case KEY_SPACE: text = layoutLabel(m_layout.layoutName()); break;
            case KEY_TAB: text = "⇥"; break;
            case KEY_ESC: text = "Esc"; break;
            case KEY_LEFT: text = "←"; break;
            case KEY_RIGHT: text = "→"; break;
            case KEY_CLOSE: text = "⌄"; break;
            default:
                // Dead keys have no standalone UTF-8 representation.
                if (text.empty())
                    text = "·";
                if (!m_numeric && !m_shift && xkb_keysym_to_upper(sym) == sym) {
                    m_layout.updateKey(KEY_LEFTSHIFT, true);
                    key.alternate = keyEvent(slot.code, m_layout.keysym(slot.code));
                    m_layout.updateKey(KEY_LEFTSHIFT, false);
                }
            }
            const bool small = slot.code == KEY_SPACE || slot.code == KEY_LANGUAGE || slot.code == KEY_ESC;
            const bool accent = slot.code == KEY_ENTER || (isShift(slot.code) && m_shift);
            key.label->setName("key-" + std::to_string(slot.code));
            key.label->setText(text);
            key.label->setFontSize(std::clamp(std::min(height * 0.43, w * 0.49), 12.0, 26.0)
                                   * (small ? 0.65 : 1));
            key.label->setWeight(small ? 500 : 400);
            key.label->setColor(accent ? theme.highlightedText : theme.text);
            key.label->setGeometry(key.bounds);
            key.label->setVisible(true);
            const bool hint = height > 40 && w > 46 && !key.alternate.text.empty()
                    && key.alternate.text != text;
            key.hint->setVisible(hint);
            if (hint) {
                key.hint->setText(key.alternate.text);
                key.hint->setFontSize(12);
                key.hint->setColor(theme.text.withAlpha(0.55));
                key.hint->setGeometry({key.bounds.right() - 26, key.bounds.y + 5, 20, 17});
            }
        }
    }
    for (; i < m_keys.size(); ++i) {
        m_keys[i].label->setVisible(false);
        m_keys[i].hint->setVisible(false);
        m_keys[i].bounds = {};
    }
}

void OnScreenKeyboard::paint(ui::Painter &painter)
{
    const auto &theme = ui::Theme::current();
    const bool dark = theme.darkMode;
    const auto background = ui::Color::rgb(dark ? 0x23252b : 0xd8dce4);
    const auto regular = ui::Color::rgb(dark ? 0x52555c : 0xffffff);
    const auto special = ui::Color::rgb(dark ? 0x393c44 : 0xb9c0cc);
    painter.fillRect(localRect(), background);
    painter.drawHorizontalLine(0, 0, geometry().width, theme.text.withAlpha(0.15));
    for (size_t i = 0; i < m_keys.size(); ++i) {
        const Key &key = m_keys[i];
        if (!key.label->isVisible())
            continue;
        const double gap = std::clamp(key.bounds.width / 22, 1.0, 4.5);
        auto box = key.bounds.adjusted(gap, gap, -gap, -gap - 1);
        const double radius = std::min(10.0, box.height / 5);
        auto fill = key.event.text.empty() ? special : regular;
        if (key.code == KEY_ENTER || (isShift(key.code) && m_shift))
            fill = theme.highlight;
        if (m_press && m_press->index == i) {
            fill = theme.highlight.withAlpha(0.65);
        } else {
            painter.fillRoundedRect(box.adjusted(0, 1.5, 0, 1.5), radius,
                                    ui::Color::fromArgb(0x38000000));
        }
        painter.fillRoundedRect(box, radius, fill);
    }
}

void OnScreenKeyboard::cancel()
{
    m_repeat.stop();
    if (m_press) {
        m_press.reset();
        requestPaint();
    }
}

void OnScreenKeyboard::press(int32_t id, ui::PointF position)
{
    // A second finger can land before the first lifts. Preserve typing order.
    if (m_press) {
        release(m_press->id);
        // The released key may have changed Shift or the language.
        if (auto *embedded = dynamic_cast<ui::EmbeddedWindow *>(window()))
            embedded->updateLayout();
    }
    if (!isVisible() || !isEnabled())
        return;
    for (size_t i = 0; i < m_keys.size(); ++i) {
        const auto &key = m_keys[i];
        if (!key.bounds.contains(position))
            continue;
        m_press = Press {id, i, position};
        if (key.code == KEY_BACKSPACE || key.code == KEY_LEFT || key.code == KEY_RIGHT)
            m_repeat.start(450ms);
        requestPaint();
        break;
    }
}

void OnScreenKeyboard::move(int32_t id, ui::PointF position)
{
    if (!m_press || m_press->id != id)
        return;
    const auto &key = m_keys[m_press->index];
    const double dx = position.x - m_press->origin.x;
    const double dy = position.y - m_press->origin.y;
    if (key.code == KEY_SPACE && std::abs(dx) >= 16) {
        m_press->consumed = true;
        m_press->origin.x = position.x;
        send(dx < 0 ? keyEvent(KEY_LEFT, XKB_KEY_Left) : keyEvent(KEY_RIGHT, XKB_KEY_Right));
    } else if (!key.alternate.text.empty() && std::abs(dx) < key.bounds.width / 2
               && dy > 18 && dy < key.bounds.height) {
        m_press->alternate = true;
    } else if (!key.bounds.adjusted(-8, -8, 8, 8).contains(position)) {
        cancel();
    } else {
        m_press->alternate = false;
    }
}

bool OnScreenKeyboard::hasAlternateLayout() const
{
    const auto &layout = m_layout.layoutName();
    return layout.empty() ? m_otherLayout != "us" : m_otherLayout != layout;
}

void OnScreenKeyboard::send(const ui::KeyEvent &event)
{
    if (onKey && isVisible() && isEnabled())
        onKey(event);
}

void OnScreenKeyboard::release(int32_t id)
{
    if (!m_press || m_press->id != id)
        return;
    const Press press = *m_press;
    cancel();
    if (press.consumed || !isEnabled() || !isVisible())
        return;
    const Key &key = m_keys[press.index];
    if (isShift(key.code)) {
        const auto now = std::chrono::steady_clock::now();
        m_caps = !m_caps && m_shift && now - m_lastShift < 400ms;
        m_lastShift = now;
        setShift(m_caps || !m_shift);
    } else if (key.code == KEY_CLOSE) {
        if (onDismiss)
            onDismiss();
    } else if (key.code == KEY_LANGUAGE) {
        setShift(false);
        m_caps = false;
        if (m_numeric) {
            m_numeric = false;
        } else if (!hasAlternateLayout()) {
            m_numeric = true;
        } else {
            const std::string previous = m_layout.layoutName();
            if (m_layout.updateKeyboardLayout(m_otherLayout))
                m_otherLayout = previous.empty() ? "us" : previous;
        }
        updateKeys();
    } else {
        const auto event = press.alternate ? key.alternate : key.event;
        if (!m_caps && !event.text.empty())
            setShift(false);
        send(event);
    }
}

void OnScreenKeyboard::pointerPress(const ui::PointerEvent &event)
{
    if (event.button == ui::MouseButton::Left)
        press(kPointer, event.position);
}

void OnScreenKeyboard::pointerMove(const ui::PointerEvent &event)
{
    move(kPointer, event.position);
}

void OnScreenKeyboard::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button == ui::MouseButton::Left)
        release(kPointer);
}

} // namespace cutefish::toolkit
