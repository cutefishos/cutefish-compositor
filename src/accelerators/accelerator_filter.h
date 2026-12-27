// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/wm/core/accelerator_filter.h and
//           chromium/src/ash/accelerators/pre_target_accelerator_handler.h
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#ifndef CUTEFISH_ACCELERATORS_ACCELERATOR_FILTER_H_
#define CUTEFISH_ACCELERATORS_ACCELERATOR_FILTER_H_

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "accelerators/accelerator.h"
#include "base/geometry.h"
#include "base/timer.h"
#include "input/event_sink.h"
#include "input/input_manager.h"
#include "input/types.h"

namespace cutefish::input {
class XkbTracker;
}

namespace cutefish::wm {
class WindowCycleController;
class WindowManager;
} // namespace cutefish::wm

namespace cutefish::accelerators {

class AcceleratorController;

// Every layout but the US ones pins punctuation shortcuts by position.
bool usesPositionalShortcuts(const input::XkbTracker &xkb);

class AcceleratorFilter : public input::EventSink, public input::PhysicalKeySink
{

public:
    // `next` receives whatever is not consumed here.
    AcceleratorFilter(AcceleratorController *controller, const input::XkbTracker *xkb,
                      wm::WindowManager *windowManager, wm::WindowCycleController *windowCycle,
                      input::EventSink *next);
    ~AcceleratorFilter() override;

    // Under the current xkb state, which the seat has already advanced for this key.
    Accelerator acceleratorForKey(uint32_t evdevCode, bool pressed) const;

    // Told of every key going down or up, whatever becomes of it.
    std::function<void(const Accelerator &)> onKeyPressed;
    std::function<void(const Accelerator &)> onKeyReleased;

    // libinput sends no repeats, so a held repeatable accelerator is performed
    // again at the keyboard's own rate, the way the seat repeats for clients.
    void setKeyRepeatSettings(const input::KeyRepeatSettings &settings);

    // `shortcut` names the chord that switches the keyboard layout, asked for
    // every time so that it follows the settings: "Super+Space", "Alt+Shift",
    // "Ctrl+Shift", or anything empty or unknown for none. `cycle` moves to
    // the next layout and says whether it did.
    void setLayoutSwitchCallbacks(std::function<std::string()> shortcut,
                                  std::function<bool()> cycle);

    bool onPointerMotion(input::Timestamp timestamp, const base::PointF &location) override;
    bool onPointerButton(input::Timestamp timestamp, const base::PointF &location,
                         uint32_t evdevButton, bool pressed) override;
    bool onPointerAxis(input::Timestamp timestamp, const base::PointF &location,
                       const base::PointF &offset, bool discrete) override;
    bool onPointerAxisStop(input::Timestamp timestamp, const base::PointF &location) override;
    bool onKey(input::Timestamp timestamp, uint32_t evdevCode, bool pressed) override;
    bool onSecureKey(input::Timestamp timestamp, uint32_t evdevCode, bool pressed) override;
    // Touch passes straight through.
    bool onTouchDown(input::Timestamp timestamp, int32_t id, const base::PointF &location) override;
    bool onTouchMotion(input::Timestamp timestamp, int32_t id, const base::PointF &location) override;
    bool onTouchUp(input::Timestamp timestamp, int32_t id) override;
    void onTouchCancel(input::Timestamp timestamp) override;

    // input::PhysicalKeySink: the key as the keyboard reports it, which the
    // Command convention's swap of Alt and Meta would otherwise hide.
    void onPhysicalKey(uint32_t physicalCode, bool pressed) override;

private:
    bool processAccelerator(const Accelerator &accelerator);
    bool shouldProcessAcceleratorNow(const Accelerator &accelerator) const;
    bool canConsumeSystemKeys() const;

    // Takes the key the input manager is about to hand over, switches the
    // layout when it completes the shortcut, and says whether the key is the
    // compositor's. `secure` is the lock screen's path, which has no inhibitor.
    bool switchLayoutForKey(bool secure);

    void startRepeat(const Accelerator &accelerator, uint32_t code);
    void stopRepeat();
    void onRepeat();

    AcceleratorController *m_controller = nullptr;
    const input::XkbTracker *m_xkb = nullptr;
    // What the accelerator that started the window cycle held besides Shift.
    uint32_t m_cycleModifiers = 0;
    wm::WindowManager *m_windowManager = nullptr;
    wm::WindowCycleController *m_windowCycle = nullptr;
    input::EventSink *m_next = nullptr;

    std::function<std::string()> m_layoutShortcut;
    std::function<bool()> m_layoutCycle;
    // The physical keys held, and the event the input manager is handing over.
    std::set<uint32_t> m_physicalKeys;
    std::optional<std::pair<uint32_t, bool>> m_physicalEvent;
    // A chord of modifiers alone arms when its last key goes down and fires on
    // the first of them to come up, unless another key came between.
    enum class LayoutChord { Idle, Armed, Spent };
    LayoutChord m_layoutChord = LayoutChord::Idle;
    std::set<uint32_t> m_layoutChordKeys;
    bool m_layoutChordFire = false;

    input::KeyRepeatSettings m_repeatSettings;
    base::Timer m_repeatTimer;
    Accelerator m_repeatAccelerator;
    uint32_t m_repeatCode = 0;
};

} // namespace cutefish::accelerators

#endif // CUTEFISH_ACCELERATORS_ACCELERATOR_FILTER_H_
