// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_render_target.h"

#include <string>


#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include "core/logging.h"
#include "render/egl_context.h"
#include "base/region.h"

namespace cutefish::render {

EglRenderTarget::EglRenderTarget(EGLDisplay display, EGLSurface surface, gbm_surface *gbmSurface,
                                 const base::Size &size)
    : m_display(display)
    , m_surface(surface)
    , m_gbmSurface(gbmSurface)
    , m_size(size)
{
    const char *list = eglQueryString(display, EGL_EXTENSIONS);
    const std::string_view names = list ? list : "";
    const bool partialUpdate = hasExtension(names, "EGL_KHR_partial_update");
    m_bufferAge = partialUpdate || hasExtension(names, "EGL_EXT_buffer_age");
    if (partialUpdate)
        m_setDamageRegion = reinterpret_cast<PFNEGLSETDAMAGEREGIONKHRPROC>(
                eglGetProcAddress("eglSetDamageRegionKHR"));
    const char *swapName = hasExtension(names, "EGL_KHR_swap_buffers_with_damage")
            ? "eglSwapBuffersWithDamageKHR"
            : hasExtension(names, "EGL_EXT_swap_buffers_with_damage")
            ? "eglSwapBuffersWithDamageEXT"
            : nullptr;
    if (swapName)
        m_swapBuffersWithDamage =
                reinterpret_cast<PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC>(eglGetProcAddress(swapName));
}

EglRenderTarget::~EglRenderTarget()
{
    if (m_surface != EGL_NO_SURFACE)
        eglDestroySurface(m_display, m_surface);
}

std::unique_ptr<EglRenderTarget> EglRenderTarget::createPbuffer(EGLDisplay display,
                                                                EGLConfig config, const base::Size &size)
{
    const EGLint attributes[] = {EGL_WIDTH, size.width(), EGL_HEIGHT, size.height(), EGL_NONE};
    const EGLSurface surface = eglCreatePbufferSurface(display, config, attributes);
    if (surface == EGL_NO_SURFACE)
        return nullptr;
    return std::make_unique<EglRenderTarget>(display, surface, nullptr, size);
}

std::unique_ptr<EglRenderTarget> EglRenderTarget::create(EGLDisplay display, EGLConfig config,
                                                         gbm_surface *surface, const base::Size &size)
{
    auto createPlatformWindowSurface = reinterpret_cast<PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC>(
            eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT"));

    EGLSurface eglSurface = EGL_NO_SURFACE;
    if (createPlatformWindowSurface) {
        eglSurface = createPlatformWindowSurface(display, config, surface, nullptr);
    } else {
        eglSurface = eglCreateWindowSurface(
                display, config, reinterpret_cast<EGLNativeWindowType>(surface), nullptr);
    }

    if (eglSurface == EGL_NO_SURFACE) {
        CF_CRITICAL(cfRender) << "Failed to create an EGL window surface";
        return nullptr;
    }

    auto target = std::make_unique<EglRenderTarget>(display, eglSurface, surface, size);

    return target;
}

base::Rect EglRenderTarget::prepareDamage(const base::Region &damage, const std::vector<base::Rect> &samples,
                                     const OutputRenderContext &context)
{
    m_damagePrepared = true;
    const base::Rect full(base::Point(), size());
    const auto &old = m_damageContext;
    if (old.logicalViewport != context.logicalViewport || old.scale != context.scale
        || old.transform != context.transform
        || old.nativeContentRect != context.nativeContentRect) {
        m_damageValid = false;
        m_damageHistory.reset();
    }
    m_damageContext = context;
    EGLint age = 0;
    if (m_bufferAge && !eglQuerySurface(m_display, eglSurface(), EGL_BUFFER_AGE_EXT, &age))
        age = 0;
    m_frameDamage = physicalDamage(damage, context, size());
    if (!m_damageValid) {
        age = 0;
        m_frameDamage = full;
    }
    // Repairing an old buffer must not turn unchanged content into future damage.
    const base::Rect repaired = m_damageHistory.repair(m_frameDamage, age, full);
    base::Rect repaint = coverSamples(repaired, samples, context, size());
    // The swap damage is everything this buffer shows that the screen does
    // not: this frame's damage united with the frames its buffer age skips,
    // as the extension describes it. A buffer whose age is unknown may hold
    // anything, so only a full swap presents it.
    const base::Region swap = m_damageHistory.repairRegion(m_frameDamage, age, full);
    m_swapDamage.clear();
    if (age > 0 && swap.rectCount() > 0 && swap.rectCount() <= 16) {
        m_swapDamage.reserve(swap.rectCount() * 4);
        for (const base::Rect &rect : swap) {
            m_swapDamage.push_back(rect.x());
            m_swapDamage.push_back(full.height() - rect.y() - rect.height());
            m_swapDamage.push_back(rect.width());
            m_swapDamage.push_back(rect.height());
        }
    } else if (age > 0 && swap.rectCount() > 16) {
        // A more fragmented damage than a driver wants to walk collapses into
        // its bounding rectangle, which still covers it all.
        const base::Rect bounds = swap.boundingRect();
        m_swapDamage = {bounds.x(), full.height() - bounds.y() - bounds.height(),
                        bounds.width(), bounds.height()};
    }
    if (m_setDamageRegion) {
        EGLint rect[] = {repaint.x(), full.height() - repaint.y() - repaint.height(),
                         repaint.width(), repaint.height()};
        if (!m_setDamageRegion(m_display, eglSurface(), rect, 1)) {
            repaint = full;
            m_frameDamage = full;
            m_swapDamage = {0, 0, full.width(), full.height()};
        }
    }
    const double ratio = full.isEmpty()
            ? 0
            : double(repaint.width()) * repaint.height() / (double(full.width()) * full.height());
    CF_DEBUG(cfRender) << "repaint" << context.outputId << (repaint == full ? "full" : "partial")
                      << "damage-ratio" << ratio << "buffer-age" << age;
    return repaint;
}

bool EglRenderTarget::swap(EglSwapState &state)
{
    glFlush();
    bool ok = false;
    if (m_damagePrepared && m_swapBuffersWithDamage && state.damageEnabled()
        && !m_swapDamage.empty()) {
        ok = m_swapBuffersWithDamage(m_display, eglSurface(), m_swapDamage.data(),
                                     int(m_swapDamage.size()) / 4);
        if (!ok) {
            state.damageFailed();
            ok = eglSwapBuffers(m_display, eglSurface());
        }
    } else {
        ok = eglSwapBuffers(m_display, eglSurface());
    }
    if (ok) {
        m_damageHistory.presented(m_damagePrepared ? m_frameDamage : base::Rect(base::Point(), size()));
        m_damageValid = true;
    } else {
        m_damageHistory.reset();
        m_damageValid = false;
    }
    if (!ok)
        CF_WARNING(cfRender) << "eglSwapBuffers failed";
    return ok;
}

void EglRenderTarget::invalidate()
{
    m_damageHistory.reset();
    m_damageValid = false;
}
} // namespace cutefish::render
