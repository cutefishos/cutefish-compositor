// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_render_target.h"

#include <cstring>
#include <gbm.h>
#include <gtest/gtest.h>
#include <vector>

namespace cutefish::render {
class EglRenderTargetTestAccess {
public:
    static void expireDiscardedLock(EglRenderTarget &target)
    {
        ASSERT_TRUE(target.m_discardedLockDeadline.has_value());
        target.m_discardedLockDeadline = std::chrono::steady_clock::time_point {};
    }
};
} // namespace cutefish::render

namespace {

using namespace cutefish;

struct NativeWindow {
    int posts = 0, plainAttempts = 0, damageAttempts = 0, locks = 0;
    int declarations = 0;
    bool failPost = false, failLock = false, free = true;
    // Stable and distinct opaque handles. No driver dereferences these.
    char surfaceStorage {}, buffers[3] {};
    std::vector<gbm_bo *> released;
    gbm_surface *surface() { return reinterpret_cast<gbm_surface *>(&surfaceStorage); }
    gbm_bo *front() { return reinterpret_cast<gbm_bo *>(&buffers[posts % 3]); }
    EGLBoolean post()
    {
        if (failPost)
            return EGL_FALSE;
        ++posts;
        return EGL_TRUE;
    }
} native;

EGLBoolean EGLAPIENTRY declareDamage(EGLDisplay, EGLSurface, EGLint *, EGLint)
{
    ++native.declarations;
    return EGL_TRUE;
}

EGLBoolean EGLAPIENTRY postDamage(EGLDisplay, EGLSurface, const EGLint *, EGLint)
{
    ++native.damageAttempts;
    return native.post();
}

const base::Size size {64, 64};
const base::Rect full {size}, small {1, 1, 2, 2};
const render::OutputRenderContext context {"output", full, size};

class DiscardedEglFrame : public testing::Test {
    void SetUp() override { native = {}; }
};

TEST_F(DiscardedEglFrame, CancelReturnsOnlyItsOwnBoAndInvalidatesAge)
{
    render::EglRenderTarget target(EGL_NO_DISPLAY, EGL_NO_SURFACE, native.surface(), size);
    render::EglSwapState state;
    ASSERT_TRUE(target.beginFrame());
    target.cancelFrame(); // No declaration: no EGL post or GBM acquisition.
    EXPECT_EQ(native.posts, 0);
    EXPECT_EQ(native.locks, 0);
    ASSERT_TRUE(target.beginFrame());
    EXPECT_EQ(target.prepareDamage(small, {}, context), full);
    ASSERT_TRUE(target.swap(state));
    auto *oldScanout = gbm_surface_lock_front_buffer(native.surface()); // As the DRM caller does.
    ASSERT_TRUE(oldScanout);

    ASSERT_TRUE(target.beginFrame());
    EXPECT_EQ(target.prepareDamage(small, {}, context), small);
    target.cancelFrame();
    ASSERT_EQ(native.posts, 2);
    ASSERT_EQ(native.locks, 2);
    ASSERT_EQ(native.released.size(), 1u);
    EXPECT_EQ(native.released.front(), native.front());
    EXPECT_NE(native.released.front(), oldScanout);

    target.cancelFrame(); // No second post or lock.
    ASSERT_TRUE(target.beginFrame());
    EXPECT_EQ(native.posts, 2);
    EXPECT_EQ(native.locks, 2);
    EXPECT_EQ(target.prepareDamage(small, {}, context), full);
    ASSERT_TRUE(target.swap(state));
    auto *nextScanout = gbm_surface_lock_front_buffer(native.surface());
    ASSERT_TRUE(nextScanout);
    gbm_surface_release_buffer(native.surface(), oldScanout);
    gbm_surface_release_buffer(native.surface(), nextScanout);
    EXPECT_EQ(native.posts, native.locks);
}

TEST_F(DiscardedEglFrame, FailedPostRetriesDeclarationButFailedLockNeverReposts)
{
    render::EglRenderTarget target(EGL_NO_DISPLAY, EGL_NO_SURFACE, native.surface(), size);
    render::EglSwapState state;
    ASSERT_TRUE(target.beginFrame());
    target.prepareDamage(small, {}, context);
    ASSERT_EQ(native.declarations, 1);
    native.failPost = true;
    EXPECT_FALSE(target.swap(state)); // Damage post and plain fallback both fail.
    EXPECT_EQ(native.damageAttempts, 1);
    EXPECT_EQ(native.plainAttempts, 1);
    EXPECT_FALSE(target.beginFrame()); // Still frozen, no post, no acquisition.
    EXPECT_EQ(native.plainAttempts, 2);
    EXPECT_EQ(native.locks, 0);

    native.failPost = false;
    native.failLock = true;
    native.free = false;
    EXPECT_FALSE(target.beginFrame()); // Successful abandoned post; no BO returned.
    target.cancelFrame();
    EXPECT_FALSE(target.beginFrame());
    EXPECT_EQ(native.posts, 1);
    EXPECT_EQ(native.locks, 1);
    EXPECT_TRUE(native.released.empty());

    // Even at the deadline, an actually free buffer wins over escalation.
    render::EglRenderTargetTestAccess::expireDiscardedLock(target);
    native.free = true;
    native.failLock = false;
    ASSERT_TRUE(target.beginFrame());
    EXPECT_EQ(target.prepareDamage(small, {}, context), full);
    ASSERT_TRUE(target.swap(state));
    auto *next = gbm_surface_lock_front_buffer(native.surface());
    ASSERT_TRUE(next);
    gbm_surface_release_buffer(native.surface(), next);
    EXPECT_EQ(native.posts, 2);
    EXPECT_EQ(native.locks, 2);
    EXPECT_EQ(native.released.size(), 1u);
}

TEST_F(DiscardedEglFrame, ExhaustedDiscardedPostBecomesPermanentlyUnusable)
{
    render::EglRenderTarget target(EGL_NO_DISPLAY, EGL_NO_SURFACE, native.surface(), size);
    ASSERT_TRUE(target.beginFrame());
    target.prepareDamage(small, {}, context);
    native.free = false;
    // No discarded-lock failure yet: a normal full pool is not classified
    // as a poisoned allocation by this path.
    EXPECT_FALSE(target.requiresRecreation());
    native.failLock = true;
    target.cancelFrame();
    ASSERT_EQ(native.posts, 1);
    ASSERT_EQ(native.locks, 1);
    for (int i = 0; i < 20; ++i)
        EXPECT_FALSE(target.beginFrame());
    EXPECT_FALSE(target.requiresRecreation());
    render::EglRenderTargetTestAccess::expireDiscardedLock(target);
    EXPECT_FALSE(target.beginFrame());
    EXPECT_TRUE(target.requiresRecreation());
    native.free = true;
    native.failLock = false;
    target.invalidate();
    target.cancelFrame();
    EXPECT_FALSE(target.beginFrame());
    EXPECT_TRUE(target.requiresRecreation());
    EXPECT_EQ(native.posts, 1);
    EXPECT_EQ(native.locks, 1);
    EXPECT_TRUE(native.released.empty());
}

TEST_F(DiscardedEglFrame, PbufferCancelDoesNotTouchGbm)
{
    render::EglRenderTarget target(EGL_NO_DISPLAY, EGL_NO_SURFACE, nullptr, size);
    ASSERT_TRUE(target.beginFrame());
    target.prepareDamage(small, {}, context);
    target.cancelFrame();
    ASSERT_TRUE(target.beginFrame());
    EXPECT_EQ(native.posts, 1);
    EXPECT_EQ(native.locks, 0);
    EXPECT_TRUE(native.released.empty());
}

} // namespace

extern "C" {
const char *EGLAPIENTRY __wrap_eglQueryString(EGLDisplay, EGLint)
{
    return "EGL_KHR_partial_update EGL_KHR_swap_buffers_with_damage";
}

__eglMustCastToProperFunctionPointerType EGLAPIENTRY __wrap_eglGetProcAddress(const char *name)
{
    if (!std::strcmp(name, "eglSetDamageRegionKHR"))
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(declareDamage);
    if (!std::strcmp(name, "eglSwapBuffersWithDamageKHR"))
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(postDamage);
    return nullptr;
}

EGLBoolean EGLAPIENTRY __wrap_eglQuerySurface(EGLDisplay, EGLSurface, EGLint, EGLint *value)
{
    *value = 1;
    return EGL_TRUE;
}

EGLBoolean EGLAPIENTRY __wrap_eglSwapBuffers(EGLDisplay, EGLSurface)
{
    ++native.plainAttempts;
    return native.post();
}

void __wrap_glFlush() { }

gbm_bo *__wrap_gbm_surface_lock_front_buffer(gbm_surface *surface)
{
    EXPECT_EQ(surface, native.surface());
    ++native.locks;
    return native.failLock ? nullptr : native.front();
}

void __wrap_gbm_surface_release_buffer(gbm_surface *surface, gbm_bo *buffer)
{
    EXPECT_EQ(surface, native.surface());
    native.released.push_back(buffer);
}

int __wrap_gbm_surface_has_free_buffers(gbm_surface *surface)
{
    EXPECT_EQ(surface, native.surface());
    return native.free;
}
} // extern "C"
