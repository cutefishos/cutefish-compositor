// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/wm/core/accelerator_filter.cc and
//           chromium/src/ash/accelerators/pre_target_accelerator_handler.cc
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#include "accelerators/accelerator_filter.h"

#include <optional>
#include <string>
#include <utility>

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

#include "accelerators/accelerator_controller.h"
#include "core/logging.h"
#include "input/seat.h"
#include "input/xkb_tracker.h"
#include "wm/activation.h"
#include "wm/window.h"
#include "wm/window_cycle_controller.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

namespace cutefish::accelerators {

namespace {

bool isSystemKey(xkb_keysym_t keysym)
{
    switch (keysym) {
    case XKB_KEY_XF86AudioPlay:
    case XKB_KEY_XF86AudioPause:
    case XKB_KEY_XF86AudioPrev:
    case XKB_KEY_XF86AudioNext:
    case XKB_KEY_XF86AudioStop:
    case XKB_KEY_XF86AudioMute:
    case XKB_KEY_XF86AudioLowerVolume:
    case XKB_KEY_XF86AudioRaiseVolume:
    case XKB_KEY_XF86AudioMicMute:
    case XKB_KEY_XF86MonBrightnessDown:
    case XKB_KEY_XF86MonBrightnessUp:
    case XKB_KEY_XF86KbdBrightnessDown:
    case XKB_KEY_XF86KbdBrightnessUp:
        return true;
    default:
        return false;
    }
}

enum LayoutModifier : uint32_t {
    LayoutSuper = 1u << 0,
    LayoutAlt = 1u << 1,
    LayoutShift = 1u << 2,
    LayoutControl = 1u << 3,
};

struct LayoutShortcut {
    uint32_t modifiers = 0;
    uint32_t key = 0;
};

std::optional<LayoutShortcut> parseLayoutShortcut(const std::string &name)
{
    if (name == "Super+Space")
        return LayoutShortcut{LayoutSuper, KEY_SPACE};
    if (name == "Alt+Shift")
        return LayoutShortcut{LayoutAlt | LayoutShift};
    if (name == "Ctrl+Shift")
        return LayoutShortcut{LayoutControl | LayoutShift};
    return std::nullopt;
}

// What the physical key is to a layout shortcut; nothing for any other key.
uint32_t layoutModifier(uint32_t physicalCode, const input::XkbTracker *xkb)
{
    switch (physicalCode) {
    case KEY_LEFTMETA:
    case KEY_RIGHTMETA:
        return LayoutSuper;
    case KEY_LEFTALT:
        return LayoutAlt;
    case KEY_RIGHTALT:
        // A layout that types with the right Alt makes it AltGr, not the Alt of a chord.
        return xkb && xkb->baseKeysym(KEY_RIGHTALT) == XKB_KEY_ISO_Level3_Shift ? 0 : LayoutAlt;
    case KEY_LEFTSHIFT:
    case KEY_RIGHTSHIFT:
        return LayoutShift;
    case KEY_LEFTCTRL:
    case KEY_RIGHTCTRL:
        return LayoutControl;
    default:
        return 0;
    }
}

// True when the held keys are exactly the shortcut's modifiers, one physical
// key each: two keys of a kind are another chord, however the mask reads.
bool heldModifiersMatch(const std::set<uint32_t> &keys, uint32_t modifiers,
                        const input::XkbTracker *xkb)
{
    uint32_t held = 0;
    for (const uint32_t code : keys) {
        const uint32_t modifier = layoutModifier(code, xkb);
        if (!modifier || (held & modifier))
            return false;
        held |= modifier;
    }
    return held == modifiers;
}

// The same for a chord with a key of its own.
bool heldChordMatches(const std::set<uint32_t> &keys, const LayoutShortcut &shortcut,
                      const input::XkbTracker *xkb)
{
    uint32_t held = 0;
    for (const uint32_t code : keys) {
        const uint32_t modifier = layoutModifier(code, xkb);
        if (!modifier) {
            if (code != shortcut.key)
                return false;
            continue;
        }
        if (held & modifier)
            return false;
        held |= modifier;
    }
    return held == shortcut.modifiers;
}

} // namespace

bool usesPositionalShortcuts(const input::XkbTracker &xkb)
{
    // No layout set means xkbcommon's default, which is us.
    const std::string &layout = xkb.layoutName();
    return !layout.empty() && layout.rfind("us", 0) != 0;
}

AcceleratorFilter::AcceleratorFilter(AcceleratorController *controller,
                                     const input::XkbTracker *xkb,
                                     wm::WindowManager *windowManager,
                                     wm::WindowCycleController *windowCycle,
                                     input::EventSink *next)
    : m_controller(controller)
    , m_xkb(xkb)
    , m_windowManager(windowManager)
    , m_windowCycle(windowCycle)
    , m_next(next)
{
    m_repeatTimer.setSingleShot(true);
    m_repeatTimer.onTimeout = [this] { onRepeat(); };
}

AcceleratorFilter::~AcceleratorFilter() = default;

Accelerator AcceleratorFilter::acceleratorForKey(uint32_t evdevCode, bool pressed) const
{
    uint32_t modifiers = NoModifier;
    if (m_xkb->modifierPressed(XKB_MOD_NAME_SHIFT))
        modifiers |= ShiftDown;
    if (m_xkb->modifierPressed(XKB_MOD_NAME_CTRL))
        modifiers |= ControlDown;
    if (m_xkb->modifierPressed(XKB_MOD_NAME_ALT))
        modifiers |= AltDown;
    if (m_xkb->modifierPressed(XKB_MOD_NAME_LOGO))
        modifiers |= MetaDown;
    if (m_xkb->modifierPressed("Mod5"))
        modifiers |= AltGrDown;
    return Accelerator(m_xkb->baseKeysym(evdevCode), evdevCode, modifiers,
                       pressed ? Accelerator::KeyState::Pressed
                               : Accelerator::KeyState::Released);
}

void AcceleratorFilter::setKeyRepeatSettings(const input::KeyRepeatSettings &settings)
{
    m_repeatSettings = settings;
    if (!settings.enabled)
        stopRepeat();
}

void AcceleratorFilter::setLayoutSwitchCallbacks(std::function<std::string()> shortcut,
                                                 std::function<bool()> cycle)
{
    m_layoutShortcut = std::move(shortcut);
    m_layoutCycle = std::move(cycle);
}

void AcceleratorFilter::onPhysicalKey(uint32_t physicalCode, bool pressed)
{
    m_physicalEvent = std::pair<uint32_t, bool>(physicalCode, pressed);
    m_layoutChordFire = false;

    if (!pressed) {
        m_physicalKeys.erase(physicalCode);
        if (m_layoutChord == LayoutChord::Armed) {
            // The first key of the chord to come up ends it, and fires it; any
            // other key coming up first means it was never just the chord.
            m_layoutChordFire = m_layoutChordKeys.contains(physicalCode);
            m_layoutChord = LayoutChord::Spent;
            m_layoutChordKeys.erase(physicalCode);
            if (m_layoutChordKeys.empty())
                m_layoutChord = LayoutChord::Idle;
        } else if (m_layoutChord == LayoutChord::Spent) {
            m_layoutChordKeys.erase(physicalCode);
            if (m_layoutChordKeys.empty())
                m_layoutChord = LayoutChord::Idle;
        }
        return;
    }

    // A key that is already down is a repeat, which neither arms nor cancels.
    if (!m_physicalKeys.insert(physicalCode).second)
        return;

    if (m_layoutChord != LayoutChord::Idle) {
        // A third key cancels the chord, and it does not arm again while the
        // keys that made it are still down.
        m_layoutChord = LayoutChord::Spent;
        return;
    }

    if (!m_layoutShortcut || !m_layoutCycle)
        return;
    const std::optional<LayoutShortcut> shortcut = parseLayoutShortcut(m_layoutShortcut());
    if (!shortcut || shortcut->key)
        return;
    if (!heldModifiersMatch(m_physicalKeys, shortcut->modifiers, m_xkb))
        return;
    m_layoutChord = LayoutChord::Armed;
    m_layoutChordKeys = m_physicalKeys;
}

bool AcceleratorFilter::switchLayoutForKey(bool secure)
{
    const std::optional<std::pair<uint32_t, bool>> event =
            std::exchange(m_physicalEvent, std::nullopt);
    const bool chordFire = std::exchange(m_layoutChordFire, false);
    if (!event || !m_layoutShortcut || !m_layoutCycle)
        return false;
    // A window that inhibits shortcuts keeps its keys; the lock screen has none.
    if (!secure) {
        input::Seat *seat = m_windowManager ? m_windowManager->seat() : nullptr;
        if (seat && seat->shortcutsInhibition()->isActive())
            return false;
    }
    const std::optional<LayoutShortcut> shortcut = parseLayoutShortcut(m_layoutShortcut());
    if (!shortcut)
        return false;

    // A chord of modifiers alone fires on the release that ends it, and leaves
    // every key to the client.
    if (!shortcut->key) {
        if (chordFire)
            m_layoutCycle();
        return false;
    }

    // A chord with a key fires on that key, which is then the compositor's.
    if (!event->second || event->first != shortcut->key)
        return false;
    if (!heldChordMatches(m_physicalKeys, *shortcut, m_xkb))
        return false;
    m_layoutCycle();
    return true;
}

void AcceleratorFilter::startRepeat(const Accelerator &accelerator, uint32_t code)
{
    if (!m_repeatSettings.enabled || !m_controller->isRepeatable(accelerator))
        return;
    m_repeatAccelerator = accelerator;
    m_repeatCode = code;
    m_repeatTimer.start(m_repeatSettings.delay);
}

void AcceleratorFilter::stopRepeat()
{
    m_repeatTimer.stop();
}

void AcceleratorFilter::onRepeat()
{
    m_repeatTimer.start(m_repeatSettings.interval);
    if (!processAccelerator(m_repeatAccelerator))
        stopRepeat();
}

bool AcceleratorFilter::onPointerMotion(input::Timestamp timestamp, const base::PointF &location)
{
    if (m_windowCycle)
        m_windowCycle->onPointerMotion(location);
    return m_next && m_next->onPointerMotion(timestamp, location);
}

bool AcceleratorFilter::onPointerButton(input::Timestamp timestamp, const base::PointF &location,
                                        uint32_t evdevButton, bool pressed)
{
    m_controller->launchpadStateMachine()->onPointerButton(pressed);
    if (pressed && m_windowCycle && m_windowCycle->onPointerButtonPressed(location))
        return true;
    return m_next && m_next->onPointerButton(timestamp, location, evdevButton, pressed);
}

bool AcceleratorFilter::onPointerAxis(input::Timestamp timestamp, const base::PointF &location,
                                      const base::PointF &offset, bool discrete)
{
    return m_next && m_next->onPointerAxis(timestamp, location, offset, discrete);
}

bool AcceleratorFilter::onPointerAxisStop(input::Timestamp timestamp, const base::PointF &location)
{
    return m_next && m_next->onPointerAxisStop(timestamp, location);
}

bool AcceleratorFilter::onTouchDown(input::Timestamp timestamp, int32_t id,
                                    const base::PointF &location)
{
    return m_next && m_next->onTouchDown(timestamp, id, location);
}

bool AcceleratorFilter::onTouchMotion(input::Timestamp timestamp, int32_t id,
                                      const base::PointF &location)
{
    return m_next && m_next->onTouchMotion(timestamp, id, location);
}

bool AcceleratorFilter::onTouchUp(input::Timestamp timestamp, int32_t id)
{
    return m_next && m_next->onTouchUp(timestamp, id);
}

void AcceleratorFilter::onTouchCancel(input::Timestamp timestamp)
{
    if (m_next)
        m_next->onTouchCancel(timestamp);
}

bool AcceleratorFilter::onKey(input::Timestamp timestamp, uint32_t evdevCode, bool pressed)
{
    const Accelerator accelerator = acceleratorForKey(evdevCode, pressed);

    // A key going down ends the repeat, as it does for the seat's.
    if (pressed || evdevCode == m_repeatCode)
        stopRepeat();

    // Recorded first, so the history sees the key whatever happens to it afterwards.
    m_controller->history()->storeCurrentAccelerator(accelerator);
    if (pressed && onKeyPressed)
        onKeyPressed(accelerator);
    else if (!pressed && onKeyReleased)
        onKeyReleased(accelerator);
    m_controller->launchpadStateMachine()->onKey(accelerator.keysym(), pressed);

    // The launchpad has seen the key, so Super+Space switches layouts without opening it.
    if (switchLayoutForKey(false))
        return true;

    // The way out of a window holding the pointer or the shortcuts; checked
    // before an inhibitor could hand the key to it.
    input::Seat *seat = m_windowManager ? m_windowManager->seat() : nullptr;
    if (pressed && accelerator.isMetaDown() && accelerator.keysym() == XKB_KEY_Escape && seat
        && seat->breakInputCapture()) {
        return true;
    }

    // Keep the original event for menus, history, text input and the secure
    // path. Only compositor action lookup uses the alternative shortcut key.
    const Accelerator shortcut = (accelerator.modifiers() & (MetaDown | ControlDown | AltDown))
            ? m_controller->resolveShortcut(accelerator, m_xkb) : accelerator;

    // The client saw the cycle's modifiers go down, so it gets their release as well.
    if (m_windowCycle && m_windowCycle->isCycling()
        && !m_controller->doesAcceleratorMatchAction(shortcut,
                                                     AcceleratorAction::CycleForwardMru)
        && !m_controller->doesAcceleratorMatchAction(shortcut,
                                                     AcceleratorAction::CycleBackwardMru)) {
        if (!pressed && m_cycleModifiers && !(accelerator.modifiers() & m_cycleModifiers))
            m_windowCycle->completeCycling();
        else if (m_windowCycle->onKey(shortcut.keysym(), pressed))
            return true;
    }

    if (processAccelerator(shortcut)) {
        if (m_windowCycle && m_windowCycle->isCycling())
            m_cycleModifiers = accelerator.modifiers() & ~ShiftDown;
        if (pressed)
            startRepeat(shortcut, evdevCode);
        return true;
    }
    return m_next && m_next->onKey(timestamp, evdevCode, pressed);
}

bool AcceleratorFilter::onSecureKey(input::Timestamp, uint32_t evdevCode, bool pressed)
{
    const Accelerator accelerator = acceleratorForKey(evdevCode, pressed);
    if (pressed || evdevCode == m_repeatCode)
        stopRepeat();
    // The lock screen gets the layout shortcut and the system keys, nothing else.
    if (switchLayoutForKey(true))
        return true;
    if (!isSystemKey(accelerator.keysym()))
        return false;
    m_controller->process(accelerator);
    if (pressed)
        startRepeat(accelerator, evdevCode);
    return true;
}

bool AcceleratorFilter::processAccelerator(const Accelerator &accelerator)
{
    // System keys are always consumed regardless of whether they trigger an
    // accelerator to prevent windows from seeing unexpected key up events.
    if (isSystemKey(accelerator.keysym()) && !canConsumeSystemKeys()) {
        m_controller->process(accelerator);
        return true;
    }
    if (!shouldProcessAcceleratorNow(accelerator))
        return false;
    return m_controller->process(accelerator);
}

bool AcceleratorFilter::canConsumeSystemKeys() const
{
    // The inhibitor is what lets the window have them.
    input::Seat *seat = m_windowManager ? m_windowManager->seat() : nullptr;
    return seat && seat->shortcutsInhibition()->isActive();
}

bool AcceleratorFilter::shouldProcessAcceleratorNow(const Accelerator &accelerator) const
{
    if (m_controller->isReserved(accelerator))
        return true;

    // A remote desktop or a virtual machine also needs Meta, so it gets every key but
    // the reserved ones and Meta+Escape.
    input::Seat *seat = m_windowManager ? m_windowManager->seat() : nullptr;
    if (seat && seat->shortcutsInhibition()->isActive())
        return false;

    // Meta+<key> is never the application's otherwise, fullscreen or not, and
    // neither are the preferred ones.
    if (accelerator.isMetaDown() || accelerator.keysym() == XKB_KEY_Super_L
        || accelerator.keysym() == XKB_KEY_Super_R || m_controller->isPreferred(accelerator)) {
        return true;
    }

    // Without a key-ack extension there is no pass after the window, so everything a
    // fullscreen window does not get is processed now.
    wm::Window *active = m_windowManager ? m_windowManager->activation()->activeWindow() : nullptr;
    const bool fullscreen = active && active->state()->isFullscreen();
    return !fullscreen;
}

} // namespace cutefish::accelerators
