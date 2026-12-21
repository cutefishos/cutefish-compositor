// SPDX-License-Identifier: BSD-3-Clause

#include "shell/keyboard_panel.h"

#include <chrono>
#include <memory>
#include <utility>

#include "base/settings.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "core/preferences.h"
#include "input/seat.h"
#include "input/seat_observer.h"
#include "input/session_gate.h"
#include "shell/menubar/menu_bar_window.h"
#include "shell/shell_window.h"
#include "text-input-unstable-v3-server-protocol.h"
#include "toolkit/on_screen_keyboard.h"
#include "wayland/protocols/input_method.h"
#include "wayland/protocols/text_input.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

namespace cutefish::shell {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

class KeyboardPanel final : public Component, public input::SeatObserver
{
public:
    KeyboardPanel(Shell *shell, MenuBarWindow *bar, wayland::InputMethodManager *inputMethod,
                  bool alwaysAvailable, std::string alternate)
        : m_shell(shell)
        , m_bar(bar)
        , m_inputMethod(inputMethod)
        , m_seat(shell->seat())
        , m_alwaysAvailable(alwaysAvailable)
        , m_alternate(std::move(alternate))
        , m_panel(shell, wm::WindowRole::Osd)
    {
        m_panel.setFocusPolicy(wm::FocusPolicy::NoFocus);
        m_panel.setProtectedFromControl(true);
        m_bar->onToggleKeyboard = [this] {
            if (m_panel.isShown())
                hide();
            else
                show(/*manual=*/true);
        };
        m_settle.setSingleShot(true);
        m_settle.onTimeout = [this] { update(); };
        m_textChanged = m_inputMethod->relay()->textInputChanged.connect([this] {
            if ((m_panel.isShown() || m_tapped) && !m_settle.isActive())
                m_settle.start(50ms);
        });
        m_outputsChanged = m_shell->outputsChanged.connect([this] {
            if (m_panel.isShown()) {
                m_keys->cancel();
                m_settle.start(50ms);
            }
        });
        m_seat->addObserver(this);
        onCapabilitiesChanged();
    }

    ~KeyboardPanel() override
    {
        m_bar->onToggleKeyboard = {};
        m_seat->removeObserver(this);
        hide();
    }

private:
    void onCapabilitiesChanged() override
    {
        const bool available = m_alwaysAvailable || m_seat->hasTouch();
        m_bar->setKeyboardAvailable(available);
        if (!available)
            hide();
    }

    void onKeyboardLayoutUpdated() override
    {
        if (m_panel.isShown())
            configure();
    }

    void onSurfaceFocused(compositor::Surface *gained, compositor::Surface *) override
    {
        // A release or repeat never follows focus to a different client.
        if (m_keys)
            m_keys->cancel();
        if (m_tapped && *m_tapped != gained)
            m_tapped.reset();
        if (m_panel.isShown() || m_tapped)
            m_settle.start(0ms);
    }

    void onTouchTap(compositor::Surface *surface) override
    {
        if (!m_seat->hasTouch() || surface == m_panel.surface() || surface == m_bar->window()->surface())
            return;
        // The text-input enable can arrive before the lift or in a later
        // client commit. Match it to this particular surface in either order.
        m_tapped = surface->lifetimeToken();
        m_deadline = Clock::now() + 800ms;
        m_settle.start(50ms);
    }

    bool allowed() const
    {
        const auto *gate = m_seat->sessionGate();
        return !m_seat->wasShutdown() && (!gate || !gate->restrictsInput())
                && m_seat->focusedSurface() && m_seat->focusedSurface() != m_panel.surface()
                && !m_inputMethod->grabsKeyboard();
    }

    bool numeric() const
    {
        const auto *field = m_inputMethod->relay()->active();
        if (!field || !field->state().content)
            return false;
        switch (field->state().content->second) {
        case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_DIGITS:
        case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER:
        case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PHONE:
        case ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN:
            return true;
        default:
            return false;
        }
    }

    void configure()
    {
        m_numeric = numeric();
        m_textInput = m_inputMethod->hasFocusedTextInput();
        const auto &layout = m_seat->xkbTracker()->layoutName();
        // Clients without text-input can only type the seat's own keymap.
        const auto alternate = layout.empty() || layout == "us" ? m_alternate : "us";
        m_keys->configure(layout, m_textInput ? alternate : layout, m_numeric);
    }

    void update()
    {
        if (m_tapped && Clock::now() > m_deadline)
            m_tapped.reset();
        const bool tapped = m_tapped && *m_tapped && *m_tapped == m_seat->focusedSurface();
        if (!allowed()) {
            hide();
            return;
        }
        const bool editing = m_inputMethod->hasFocusedTextInput();
        if (m_panel.isShown()) {
            if (!m_target || *m_target != m_seat->focusedSurface() || (!m_manual && !editing)) {
                if (tapped && editing)
                    show(false);
                else
                    hide();
                return;
            }
            if (editing != m_textInput || numeric() != m_numeric)
                configure();
            position();
        } else if (tapped && editing) {
            show(false);
        }
    }

    void show(bool manual)
    {
        if (!allowed())
            return;
        if (!m_keys) {
            auto keyboard = std::make_unique<toolkit::OnScreenKeyboard>();
            m_keys = keyboard.get();
            m_keys->onDismiss = [this] { hide(); };
            m_keys->onKey = [this](const ui::KeyEvent &key) { deliver(key); };
            m_panel.setContentView(std::move(keyboard));
        }
        m_manual = manual;
        m_tapped.reset();
        m_target = m_seat->focusedSurface()->lifetimeToken();
        configure();
        position();
    }

    void releaseWindow()
    {
        if (const auto id = std::exchange(m_window, 0)) {
            if (auto *window = m_shell->windowManager()->windowById(id))
                window->state()->setOnScreenKeyboard(std::nullopt);
        }
    }

    void hide()
    {
        m_settle.stop();
        m_tapped.reset();
        m_target.reset();
        if (m_keys)
            m_keys->cancel();
        m_panel.hide();
        releaseWindow();
    }

    void position()
    {
        auto *manager = m_shell->windowManager();
        auto *window = manager->windowForSurface(m_seat->focusedSurface());
        const auto bounds = window ? manager->outputBoundsFor(window) : manager->outputForNewWindow();
        const auto *output = m_shell->outputAt(wm::centerPixel(bounds));
        if (!output) {
            hide();
            return;
        }
        const auto &area = output->bounds;
        const int height = toolkit::OnScreenKeyboard::preferredHeight(area.width(), area.height());
        m_panel.setOutput(output->name);
        m_panel.setGeometry({area.x(), area.bottom() - height, area.width(), height});
        if (!m_panel.isShown())
            m_panel.show();
        if (m_window && (!window || window->id() != m_window))
            releaseWindow();
        if (window && !window->isShellWindow() && !window->isPopup() && !window->isDragged()
            && !window->transientParent() && window->state()) {
            m_window = window->id();
            window->state()->setOnScreenKeyboard(m_panel.geometry());
        }
    }

    void deliver(const ui::KeyEvent &key)
    {
        if (!m_panel.isShown() || !allowed() || !m_target || *m_target != m_seat->focusedSurface())
            return;
        if (m_textInput && !m_inputMethod->hasFocusedTextInput())
            return;
        if (!key.text.empty() && m_inputMethod->commitText(key.text))
            return;

        // Editing keys and clients without a text-input context use the
        // current keymap. Never release a modifier held on real hardware.
        if (!m_seat->pressedKeys().empty())
            return;
        if (auto stroke = m_seat->clientXkbTracker()->keyStroke(key.key)) {
            auto codes = std::move(stroke->modifiers);
            codes.push_back(stroke->key);
            m_seat->tapKeys(Clock::now(), codes);
        }
    }

    Shell *m_shell;
    MenuBarWindow *m_bar;
    wayland::InputMethodManager *m_inputMethod;
    input::Seat *m_seat;
    const bool m_alwaysAvailable;
    const std::string m_alternate;
    ShellWindow m_panel;
    toolkit::OnScreenKeyboard *m_keys = nullptr;
    base::Timer m_settle {core::mainLoop()};
    base::Subscription m_textChanged;
    base::Subscription m_outputsChanged;
    std::shared_ptr<compositor::Surface *> m_tapped;
    std::shared_ptr<compositor::Surface *> m_target;
    Clock::time_point m_deadline {};
    uint64_t m_window = 0;
    bool m_manual = false;
    bool m_numeric = false;
    bool m_textInput = false;
};

} // namespace

void installKeyboardPanel(Shell *shell, MenuBarWindow *bar, wayland::InputMethodManager *inputMethod)
{
    const base::Settings settings(preferencesFile("compositor"));
    if (!inputMethod || !settings.boolValue("Touchscreen/onScreenKeyboard", true))
        return;
    shell->addComponent(std::make_unique<KeyboardPanel>(shell, bar, inputMethod,
            settings.contains("Touchscreen/onScreenKeyboard"),
            settings.stringValue("Touchscreen/alternateLayout")));
}

} // namespace cutefish::shell
