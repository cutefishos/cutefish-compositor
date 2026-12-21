// Copyright 2017 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/seat_observer.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_INPUT_SEAT_OBSERVER_H_
#define CUTEFISH_INPUT_SEAT_OBSERVER_H_

namespace cutefish::compositor {
class Surface;
}

namespace cutefish::input {

class SeatObserver
{
public:
    virtual ~SeatObserver() = default;

    virtual void onSurfaceFocused(compositor::Surface* gainedFocus,
                                  compositor::Surface* lostFocus) = 0;

    // Independent of keyboard and selection focus.
    virtual void onCursorChanged() { }

    virtual void onCursorPositionChanged() { }

    // Called after the seat's xkb modifier state has been updated.
    virtual void onKeyboardModifierUpdated() {}

    // The modifier state was carried over into the new keymap.
    virtual void onKeyboardLayoutUpdated() {}

    virtual void onKeyRepeatSettingsChanged() {}

    virtual void onCapabilitiesChanged() {}

    // A single, stationary contact released on its original surface.
    virtual void onTouchTap(compositor::Surface *surface) {}
};

} // namespace cutefish::input

#endif // CUTEFISH_INPUT_SEAT_OBSERVER_H_
