// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_INPUT_GESTURE_FILTER_H_
#define CUTEFISH_INPUT_GESTURE_FILTER_H_

#include <cstdint>
#include <map>

#include "input/pointer_gesture_delegate.h"

namespace cutefish::input {

// A gesture claimed at its begin is the compositor's to the end: no client sees any of it.
class GestureFilter
{
public:
    virtual ~GestureFilter() = default;

    virtual bool claimGesture(Timestamp timestamp, GestureType type, uint32_t fingers) = 0;
    virtual void onGestureUpdate(Timestamp timestamp, const GestureUpdate &update) = 0;
    virtual void onGestureEnd(Timestamp timestamp, bool cancelled) = 0;
};

// Unlike a touchpad swipe, this can only be recognized after clients have
// seen the initial contacts. Claim once, at a frame boundary.
class TouchscreenGestureFilter
{
public:
    using Contacts = std::map<int32_t, base::PointF>;
    enum class Decision { Observe, Pass, Claim };

    virtual ~TouchscreenGestureFilter() = default;
    virtual bool observeContact(Timestamp time, int32_t id, const Contacts &contacts,
                                const void *device) = 0;
    virtual Decision update(Timestamp time, const Contacts &contacts) = 0;
    virtual void finish(Timestamp time, bool cancelled) = 0;
};

} // namespace cutefish::input

#endif // CUTEFISH_INPUT_GESTURE_FILTER_H_
