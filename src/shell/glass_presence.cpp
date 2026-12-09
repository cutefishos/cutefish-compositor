// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "shell/glass_presence.h"

#include <algorithm>
#include <cmath>

#include "base/event_loop.h"
#include "core/main_loop.h"
#include "scene/motion.h"
#include "ui/animation.h"

namespace cutefish::shell {

static double rampOf(double from, double to, double t)
{
    return std::clamp((t - from) / (to - from), 0.0, 1.0);
}

double GlassPresence::spring(double seconds, double stiffness)
{
    const double x = std::max(0.0, seconds) * stiffness;
    return 1 - (1 + x) * std::exp(-x);
}

double GlassPresence::frost() const
{
    return blur();
}

// At once: coming, the glass rises on blurred backdrop; going, it leaves over
// a sharp one, still bending.
double GlassPresence::blur() const
{
    return opening ? (value > 0 ? 1 : 0) : (value >= 1 ? 1 : 0);
}

// The lip's width and bend together, so going it narrows to a line at the
// same slope rather than flattening; evenly, so the line lingers.
double GlassPresence::lens() const
{
    return value;
}

double GlassPresence::tint() const
{
    return value * value;
}

// Going, it outlasts the fill a little, a faint hairline at the end.
double GlassPresence::rim() const
{
    return opening ? value * value : std::pow(value, 1.5);
}

// Whole while it is there; going, it drops only at the very end, which the
// narrowed lip has nearly reached anyway.
double GlassPresence::glassOpacity() const
{
    return opening ? (value > 0 ? 1 : 0) : rampOf(0, 0.04, value);
}

double GlassPresence::contentOpacity() const
{
    return value;
}

double GlassPresence::scale(double swell) const
{
    return 1 + swell * (1 - value);
}

render::BackdropItem presentItem(render::BackdropItem item, render::GlassParams material,
                                 const GlassPresence &presence)
{
    // The lip narrows faster than its bend weakens, so it thins like a drop of
    // water, steeper as it goes. Zero would fall back to the corner radius, so
    // it stops at a pixel.
    const float lens = float(presence.lens());
    const float bevel = material.bevel > 0 ? material.bevel : float(item.radius);
    material.bevel = std::max(1.0f, bevel * lens);
    material.depth *= lens;
    material.displacement *= std::sqrt(lens);
    const float tint = float(presence.tint());
    material.saturation = 1 + (material.saturation - 1) * tint;
    material.tintAlpha *= tint;
    material.rim *= float(presence.rim());
    item.opacity *= float(presence.glassOpacity());
    item.glass = material;
    return item;
}

render::GlassParams presentSurface(render::GlassParams surface, const GlassPresence &presence)
{
    surface.blurSigma *= float(presence.blur());
    if (surface.auraSpread > 0)
        surface.auraOpacity *= float(presence.frost());
    return surface;
}

GlassPresenceAnimator::GlassPresenceAnimator(std::function<void(const GlassPresence &)> apply)
    : m_apply(std::move(apply))
{
}

GlassPresenceAnimator::~GlassPresenceAnimator()
{
    *m_alive = false;
}

static std::chrono::milliseconds scaled(std::chrono::milliseconds duration, double share)
{
    return std::chrono::milliseconds(
            std::max<int64_t>(1, std::llround(double(duration.count()) * share * scene::motion::durationScale())));
}

void GlassPresenceAnimator::show(ui::Window *window)
{
    if (m_showing || (!m_hiding && m_state.value >= 1))
        return;
    const double from = m_state.value;
    ++m_generation;
    m_hiding = false;
    m_showing = true;
    set(from, true);
    m_animation = std::make_unique<ui::Animation>(window);
    m_animation->setDuration(scaled(GlassPresence::kOpen, 1));
    m_animation->setEasing(ui::Animation::Easing::Linear);
    // The spring runs on its own clock; the animation only paces the frames.
    m_animation->onUpdate = [this, from](double t) {
        const double seconds = t * std::chrono::duration<double>(GlassPresence::kOpen).count();
        const double s = t >= 1 ? 1 : GlassPresence::spring(seconds, GlassPresence::kOpenStiffness);
        set(from + (1 - from) * s, true);
    };
    m_animation->onFinished = [this] { m_showing = false; };
    m_animation->start();
}

void GlassPresenceAnimator::hide(ui::Window *window, std::function<void()> gone)
{
    if (m_hiding)
        return;
    m_showing = false;
    m_hiding = true;
    const uint64_t generation = ++m_generation;
    const double from = m_state.value;
    m_animation = std::make_unique<ui::Animation>(window);
    m_animation->setDuration(scaled(GlassPresence::kClose, 1));
    m_animation->setEasing(ui::Animation::Easing::Linear);
    m_animation->onUpdate = [this, from](double t) {
        const double seconds = t * std::chrono::duration<double>(GlassPresence::kClose).count();
        const double s = t >= 1 ? 1 : GlassPresence::spring(seconds, GlassPresence::kCloseStiffness);
        set(from * (1 - s), false);
    };
    // Not from inside the frame that finished it, which `gone` may destroy.
    m_animation->onFinished = [this, generation, gone = std::move(gone)] {
        core::mainLoop()->post([this, alive = std::weak_ptr<bool>(m_alive), generation, gone] {
            if (!alive.lock() || !m_hiding || generation != m_generation)
                return;
            m_hiding = false;
            m_state = {0, true};
            if (gone)
                gone();
        });
    };
    m_animation->start();
}

void GlassPresenceAnimator::reset()
{
    m_animation.reset();
    ++m_generation;
    m_showing = false;
    m_hiding = false;
    set(0, true);
}

void GlassPresenceAnimator::set(double value, bool opening)
{
    m_state = {std::clamp(value, 0.0, 1.0), opening};
    if (m_apply)
        m_apply(m_state);
}

} // namespace cutefish::shell
