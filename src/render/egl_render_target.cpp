// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_render_target.h"

#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gbm.h>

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

bool EglRenderTarget::abandonDeclaredUpdate()
{
    if (!m_damageDeclared)
        return true;
    // This posts only an EGL back buffer; DRM never receives it, and its
    // previous locked front buffer stays owned by the native frame.
    // A partial declaration cannot be reset or widened before such a post.
    glFlush();
    if (!eglSwapBuffers(m_display, eglSurface()))
        return false;
    m_damageDeclared = false;
    if (m_gbmSurface) {
        // Every successful post on a GBM window needs one front-buffer lock,
        // even when this image won't be submitted to KMS. Only release the BO
        // returned by this lock; the previous scanout owner's lease is separate.
        if (auto *discarded = gbm_surface_lock_front_buffer(m_gbmSurface)) {
            gbm_surface_release_buffer(m_gbmSurface, discarded);
        } else {
            // The post already happened. Never repost it, lock it twice or
            // release a guessed BO. Resume with a full repaint on a free buffer.
            // Give normal BO retirement a grace period matching the DRM
            // flip watchdog. Count elapsed time, not calls from nested draws.
            m_discardedLockDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            CF_WARNING(cfRender) << "Failed to lock discarded GBM front buffer";
            return false;
        }
    }
    return true;
}

bool EglRenderTarget::checkDiscardedPool()
{
    if (m_requiresRecreation)
        return false;
    if (m_discardedLockDeadline) {
        if (!gbm_surface_has_free_buffers(m_gbmSurface)) {
            // A few ordinary image retries allow earlier native BO leases
            // to retire. Only an explicit failed lock of a discarded post
            // enters this path; normal buffer pressure is not corruption.
            if (std::chrono::steady_clock::now() >= *m_discardedLockDeadline) {
                m_requiresRecreation = true;
                CF_WARNING(cfRender) << "Discarded GBM post exhausted the native buffer pool";
            }
            return false;
        }
        m_discardedLockDeadline.reset();
    }
    return true;
}

bool EglRenderTarget::beginFrame()
{
    if (!checkDiscardedPool())
        return false;
    if (m_damageDeclared) {
        invalidate();
        if (!abandonDeclaredUpdate())
            return false; // Never draw outside an unresolved declaration.
    }
    m_damagePrepared = false;
    return true;
}

void EglRenderTarget::cancelFrame()
{
    invalidate();
    m_damagePrepared = false;
    abandonDeclaredUpdate(); // Failed posts are retried at beginFrame().
}

base::Rect EglRenderTarget::prepareDamage(const base::Region &damage, const std::vector<base::Rect> &samples,
                                         const OutputRenderContext &context)
{
    return prepareDamageRegion(damage, samples, context, true).boundingRect();
}

base::Region EglRenderTarget::prepareDamageRegion(const base::Region &damage,
                                                 const std::vector<base::Rect> &samples,
                                                 const OutputRenderContext &context,
                                                 bool singleScissor)
{
    m_damagePrepared = true;
    const base::Rect full(base::Point(), size());
    const auto &old = m_damageContext;
    if (old.outputId != context.outputId || old.nativeTargetSize != context.nativeTargetSize
        || old.logicalViewport != context.logicalViewport || old.scale != context.scale
        || old.transform != context.transform
        || old.nativeContentRect != context.nativeContentRect) {
        m_damageValid = false;
        m_damageHistory.reset();
    }
    m_damageContext = context;
    EGLint age = 0;
    if (m_bufferAge && !eglQuerySurface(m_display, eglSurface(), EGL_BUFFER_AGE_EXT, &age))
        age = 0;
    if (!m_damageValid)
        age = 0;
    auto plan = outputDamagePlan(m_damageHistory, damage, samples, context, size(), age,
                                 m_damageValid, singleScissor);
    m_frameDamage = std::move(plan.damage);
    auto repaint = std::move(plan.repaint);
    if (m_setDamageRegion) {
        auto rects = eglDamageRects(repaint, full.height());
        if (!m_setDamageRegion(m_display, eglSurface(), rects.data(), EGLint(rects.size() / 4))) {
            // No declaration was accepted. Draw and report the entire image.
            repaint = full;
            m_frameDamage = full;
        } else {
            m_damageDeclared = true;
        }
    }
    const double ratio = full.isEmpty()
            ? 0
            : double(damagePixels(repaint)) / (double(full.width()) * full.height());
    CF_DEBUG(cfRender) << "repaint" << context.outputId << (repaint == base::Region(full) ? "full" : "partial")
                      << "damage-ratio" << ratio << "buffer-age" << age;
    return repaint;
}

bool EglRenderTarget::swap(EglSwapState &state)
{
    glFlush();
    bool ok = false;
    if (m_damagePrepared && m_swapBuffersWithDamage && state.damageEnabled()) {
        auto rects = eglDamageRects(m_frameDamage, size().height());
        ok = m_swapBuffersWithDamage(m_display, eglSurface(), rects.data(), EGLint(rects.size() / 4));
        if (!ok) {
            state.damageFailed();
            ok = eglSwapBuffers(m_display, eglSurface());
        }
    } else {
        ok = eglSwapBuffers(m_display, eglSurface());
    }
    if (ok) {
        m_damageDeclared = false;
        m_damageHistory.presented(m_damagePrepared ? m_frameDamage : base::Region(base::Rect(base::Point(), size())));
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
