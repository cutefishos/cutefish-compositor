// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "render/damage.h"
#include "render/renderer.h"
#include <chrono>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include "base/region.h"
struct gbm_surface;

namespace cutefish::render {

class EglSwapState
{
public:
    bool damageEnabled() const { return !m_damageFailed; }

    void damageFailed() { m_damageFailed = true; }

private:
    bool m_damageFailed = false;
};

// EGL uses bottom-left coordinates. Zero rectangles means full surface;
// a single explicit zero-area rectangle represents empty damage.
inline std::vector<EGLint> eglDamageRects(const base::Region &damage, int height)
{
    std::vector<EGLint> rects;
    rects.reserve(std::max<size_t>(damage.rectCount(), 1) * 4);
    for (const auto &rect : damage)
        rects.insert(rects.end(), {rect.x(), height - rect.bottom(), rect.width(), rect.height()});
    if (rects.empty())
        rects = {0, 0, 0, 0};
    return rects;
}

class EglRenderTarget : public RenderTarget
{
public:
    EglRenderTarget(EGLDisplay display, EGLSurface surface, gbm_surface *gbmSurface,
                    const base::Size &size);
    ~EglRenderTarget() override;

    base::Size size() const override { return m_size; }

    EGLSurface eglSurface() const { return m_surface; }

    static std::unique_ptr<EglRenderTarget> create(EGLDisplay display, EGLConfig config,
                                                   gbm_surface *surface, const base::Size &size);
    static std::unique_ptr<EglRenderTarget> createPbuffer(EGLDisplay display, EGLConfig config,
                                                          const base::Size &size);

    bool beginFrame();

    void cancelFrame();

    // A successful discarded post could not be locked and the native pool
    // has not recovered. This allocation must no longer produce images.
    // Its DRM owner decides how to retire it; invalidate() cannot fix it.
    bool requiresRecreation() const { return m_requiresRecreation; }
    // A known failed lock has not been reconciled by observing a free buffer.
    // If native retirement is already under way, do not rely on this pool
    // for the recovery modeset.
    bool awaitingDiscardedBuffer() const { return m_discardedLockDeadline.has_value(); }

    bool damagePrepared() const { return m_damagePrepared; }

    base::Rect prepareDamage(const base::Region &damage, const std::vector<base::Rect> &samples,
                        const OutputRenderContext &context);
    base::Region prepareDamageRegion(const base::Region &damage, const std::vector<base::Rect> &samples,
                                    const OutputRenderContext &context, bool singleScissor = false);
    bool swap(EglSwapState &state);
    void invalidate();

private:
    friend class EglRenderTargetTestAccess;
    friend class EglRenderer;
    bool checkDiscardedPool();
    // A successful KHR partial-update declaration is frozen until the next
    // successful EGL post. A canceled draw must not widen it in place.
    bool abandonDeclaredUpdate();
    base::Region m_frameDamage;
    bool m_damageDeclared = false;
    std::optional<std::chrono::steady_clock::time_point> m_discardedLockDeadline;
    bool m_requiresRecreation = false;
    bool m_damagePrepared = false;
    BufferDamageHistory m_damageHistory;
    OutputRenderContext m_damageContext;
    bool m_damageValid = false;
    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLSurface m_surface = EGL_NO_SURFACE;
    gbm_surface *m_gbmSurface = nullptr;
    base::Size m_size;
    // Resolved once: the extension string does not change for a display.
    bool m_bufferAge = false;
    PFNEGLSETDAMAGEREGIONKHRPROC m_setDamageRegion = nullptr;
    PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC m_swapBuffersWithDamage = nullptr;
};

} // namespace cutefish::render
