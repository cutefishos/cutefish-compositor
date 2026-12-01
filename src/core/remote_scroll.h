// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <array>
#include <cstdint>

namespace cutefish::core {
// wl_pointer source/step events may arrive before or after axis, but describe
// the same frame. Deliver each frame once, preferring exact wheel units.
class RemoteScrollFrame {
public:
    struct Scroll { double x, y; bool discrete, stop; };
    void axis(uint32_t axis, double value) { if (axis < 2) m_values[axis] += value; }
    void steps(uint32_t axis, int32_t steps) {
        if (axis < 2) { m_steps[axis] += steps; m_hasSteps[axis] = true; }
    }
    void value120(uint32_t axis, int32_t value) {
        if (axis < 2) { m_value120[axis] += value; m_hasValue120[axis] = true; }
    }
    void source(bool wheel) { m_wheel = wheel; }
    void stop() { m_stop = true; }
    Scroll take() {
        const bool wheel = m_wheel || m_hasSteps[0] || m_hasSteps[1]
                || m_hasValue120[0] || m_hasValue120[1];
        const auto value = [&](int axis) {
            if (wheel && m_hasValue120[axis]) return double(m_value120[axis]) / 120.0 * 10.0;
            if (wheel && m_hasSteps[axis]) return double(m_steps[axis]) * 10.0;
            return m_values[axis];
        };
        const Scroll result {value(1), value(0), wheel, m_stop};
        *this = RemoteScrollFrame();
        return result;
    }
private:
    std::array<double, 2> m_values {};
    std::array<int32_t, 2> m_steps {}, m_value120 {};
    std::array<bool, 2> m_hasSteps {}, m_hasValue120 {};
    bool m_wheel = true, m_stop = false;
};
}
