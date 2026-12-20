// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_WM_GESTURES_TOUCHSCREEN_GESTURE_HANDLER_H_
#define CUTEFISH_WM_GESTURES_TOUCHSCREEN_GESTURE_HANDLER_H_

#include "input/gesture_filter.h"

namespace cutefish::wm {

class WindowManager;
class WindowCycleController;

class TouchscreenGestureHandler : public input::TouchscreenGestureFilter
{
public:
    TouchscreenGestureHandler(WindowManager *manager, WindowCycleController *cycle);

    bool observeContact(input::Timestamp time, int32_t id, const Contacts &contacts,
                        const void *device) override;
    Decision update(input::Timestamp time, const Contacts &contacts) override;
    void finish(input::Timestamp time, bool cancelled) override;

private:
    enum class Action { None, Overview, Applications, Desks, Desktop };

    bool available() const;
    bool moved(const Contacts &contacts, double limit) const;
    void restoreFocus(uint64_t id);
    bool start(Action action, double distance);

    WindowManager *m_manager;
    WindowCycleController *m_cycle;
    Action m_action = Action::None;
    const void *m_device = nullptr;
    input::Timestamp m_firstDown;
    Contacts m_origin;
    base::Rect m_output;
    double m_span = 0;
    double m_progress = 0;
    bool m_reversing = false;
    uint64_t m_focus = 0;
    uint64_t m_beforeDesktop = 0;
};

} // namespace cutefish::wm

#endif // CUTEFISH_WM_GESTURES_TOUCHSCREEN_GESTURE_HANDLER_H_
