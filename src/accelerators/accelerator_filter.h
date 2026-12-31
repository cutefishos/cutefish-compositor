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

#include "accelerators/accelerator.h"
#include "base/geometry.h"
#include "base/timer.h"
#include "input/event_sink.h"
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

// What the key means in a shortcut held with the modifiers: its base keysym,
// or the one a US layout has there when the active layout types no Latin
// letters, so Meta+L stays Meta+L under Hebrew or Russian.
uint32_t shortcutKeysym(const input::XkbTracker &xkb, uint32_t evdevCode, uint32_t modifiers);

class AcceleratorFilter : public input::EventSink
{

public:
    // `next` receives whatever is not consumed here.
    AcceleratorFilter(AcceleratorController *controller, const input::XkbTracker *xkb,
                      wm::WindowManager *windowManager, wm::WindowCycleController *windowCycle,
                      input::EventSink *next);
    ~AcceleratorFilter() override;

    // Under the current xkb state, which the seat has already advanced for this key.
    Accelerator acceleratorForKey(uint32_t evdevCode, bool pressed) const;
    // The same key with the keysym the shortcuts are looked up by.
    Accelerator shortcutFor(const Accelerator &accelerator) const;

    // Told of every key going down or up, whatever becomes of it.
    std::function<void(const Accelerator &)> onKeyPressed;
    std::function<void(const Accelerator &)> onKeyReleased;

    // libinput sends no repeats, so a held repeatable accelerator is performed
    // again at the keyboard's own rate, the way the seat repeats for clients.
    void setKeyRepeatSettings(const input::KeyRepeatSettings &settings);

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

private:
    bool processAccelerator(const Accelerator &accelerator);
    bool shouldProcessAcceleratorNow(const Accelerator &accelerator) const;
    bool canConsumeSystemKeys() const;

    void startRepeat(const Accelerator &accelerator);
    void stopRepeat();
    void onRepeat();

    AcceleratorController *m_controller = nullptr;
    const input::XkbTracker *m_xkb = nullptr;
    // What the accelerator that started the window cycle held besides Shift.
    uint32_t m_cycleModifiers = 0;
    wm::WindowManager *m_windowManager = nullptr;
    wm::WindowCycleController *m_windowCycle = nullptr;
    input::EventSink *m_next = nullptr;

    input::KeyRepeatSettings m_repeatSettings;
    base::Timer m_repeatTimer;
    Accelerator m_repeatAccelerator;
};

} // namespace cutefish::accelerators

#endif // CUTEFISH_ACCELERATORS_ACCELERATOR_FILTER_H_
