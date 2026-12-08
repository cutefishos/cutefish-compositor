// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_SHELL_GLASS_PRESENCE_H_
#define CUTEFISH_SHELL_GLASS_PRESENCE_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

#include "render/glass.h"

namespace cutefish::ui {
class Animation;
class Window;
}

namespace cutefish::shell {

// Glass coming and going, from none (0) to whole (1), driven by a critically
// damped spring: the blur snaps in or out, and the rest follows the spring,
// the fill first to go and the lip last, narrowing to a line.
struct GlassPresence {
    // The piece is this much larger at none, settling as it comes.
    static constexpr double kSwell = 0.0095;
    static constexpr std::chrono::milliseconds kOpen {420};
    static constexpr std::chrono::milliseconds kClose {290};
    // The springs' angular frequencies, per second; closing is a little stiffer.
    static constexpr double kOpenStiffness = 26.5;
    static constexpr double kCloseStiffness = 30;

    // How far a critically damped spring has gone, 0 to 1, `seconds` in.
    static double spring(double seconds, double stiffness);

    double value = 1;
    bool opening = true;

    // The frost behind the pieces, with their blur.
    double frost() const;
    // The lip: its width, and its bend, which weakens more slowly.
    double lens() const;
    // The fill: tint and saturation.
    double tint() const;
    double blur() const;
    // The edge lines.
    double rim() const;
    // The whole piece, for the very end of going.
    double glassOpacity() const;
    double contentOpacity() const;
    // From 1 + `swell` at none to 1, evenly; a negative swell comes in smaller.
    double scale(double swell = kSwell) const;
};

// `item` in `material` at `presence`; its blur is the surface's (presentSurface()).
render::BackdropItem presentItem(render::BackdropItem item, render::GlassParams material,
                                 const GlassPresence &presence);
// The surface's glass at `presence`: its blur, and its frost when it has one.
render::GlassParams presentSurface(render::GlassParams surface, const GlassPresence &presence);

// Drives a GlassPresence on a window's frames, as the Control Center and the
// keys' panel come and go. It never owns the window.
class GlassPresenceAnimator
{
public:
    explicit GlassPresenceAnimator(std::function<void(const GlassPresence &)> apply);
    ~GlassPresenceAnimator();

    GlassPresenceAnimator(const GlassPresenceAnimator &) = delete;
    GlassPresenceAnimator &operator=(const GlassPresenceAnimator &) = delete;

    // In from wherever it is.
    void show(ui::Window *window);
    // Out from wherever it is; `gone` is then called from the main loop.
    void hide(ui::Window *window, std::function<void()> gone);
    // At none and still, ready to come.
    void reset();

    const GlassPresence &state() const { return m_state; }
    bool isHiding() const { return m_hiding; }

private:
    void set(double value, bool opening);

    std::function<void(const GlassPresence &)> m_apply;
    std::unique_ptr<ui::Animation> m_animation;
    GlassPresence m_state {0, true};
    bool m_showing = false;
    bool m_hiding = false;
    // Bumped by each show, hide and reset, so a stale `gone` does nothing.
    uint64_t m_generation = 0;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_GLASS_PRESENCE_H_
