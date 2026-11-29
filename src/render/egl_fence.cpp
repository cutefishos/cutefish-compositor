// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_fence.h"

#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include "core/logging.h"

namespace cutefish::render {

namespace {

class ScopedEglSync
{
public:
    ScopedEglSync(EGLDisplay display, EGLSyncKHR sync, void *destroy)
        : m_display(display)
        , m_sync(sync)
        , m_destroy(reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(destroy))
    {
    }

    ~ScopedEglSync()
    {
        if (m_sync != EGL_NO_SYNC_KHR)
            m_destroy(m_display, m_sync);
    }

    ScopedEglSync(const ScopedEglSync &) = delete;
    ScopedEglSync &operator=(const ScopedEglSync &) = delete;

    EGLSyncKHR get() const { return m_sync; }

private:
    EGLDisplay m_display;
    EGLSyncKHR m_sync;
    PFNEGLDESTROYSYNCKHRPROC m_destroy;
};

} // namespace

EglFence::EglFence(EglContext &context)
    : m_context(context)
{
    // EglFence is constructed before the first surface is current, so the GLES
    // extension string is not available yet. A missing entry point is harmless.
    m_getGraphicsResetStatus = reinterpret_cast<void *>(eglGetProcAddress(
            "glGetGraphicsResetStatusEXT"));
    if (!m_context.supports("EGL_KHR_fence_sync")
        || !m_context.supports("EGL_ANDROID_native_fence_sync")) {
        CF_INFO(cfRender) << "EGL has no native fence sync; explicit sync falls back to CPU waits";
        return;
    }

    m_createSync = reinterpret_cast<void *>(eglGetProcAddress("eglCreateSyncKHR"));
    m_destroySync = reinterpret_cast<void *>(eglGetProcAddress("eglDestroySyncKHR"));
    m_dupNativeFence = reinterpret_cast<void *>(eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    // Without the server-side wait every acquire blocks on the CPU.
    m_waitSyncServer = reinterpret_cast<void *>(eglGetProcAddress("eglWaitSyncKHR"));
    if (!m_createSync || !m_destroySync || !m_dupNativeFence || !m_waitSyncServer) {
        m_createSync = m_destroySync = m_dupNativeFence = m_waitSyncServer = nullptr;
        CF_INFO(cfRender) << "EGL fence entry points are missing; explicit sync uses CPU waits";
    }
}

void EglFence::wait(const SyncFence &fence, bool inFrame, int timeoutMs)
{
    if (!fence.isValid())
        return;

    if (m_createSync && m_waitSyncServer && inFrame) {
        // eglCreateSyncKHR takes ownership of the fd on success, so it gets a
        // duplicate.
        SyncFence duplicate = fence.duplicate();
        if (duplicate.isValid()) {
            EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, duplicate.get(), EGL_NONE};
            auto createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(m_createSync);
            ScopedEglSync sync(
                    m_context.display(),
                    createSync(m_context.display(), EGL_SYNC_NATIVE_FENCE_ANDROID, attribs),
                    m_destroySync);
            if (sync.get() != EGL_NO_SYNC_KHR) {
                duplicate.release();
                auto waitSync = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(m_waitSyncServer);
                waitSync(m_context.display(), sync.get(), 0);
                return;
            }
        }
    }

    fence.wait(timeoutMs);
}

bool EglFence::contextLost() const
{
    if (!m_getGraphicsResetStatus || !m_context.supportsGl("GL_EXT_robustness"))
        return false;
    using GetGraphicsResetStatus = GLenum (*)();
    return reinterpret_cast<GetGraphicsResetStatus>(m_getGraphicsResetStatus)() != GL_NO_ERROR;
}

SyncFence EglFence::release(bool inFrame)
{
    if (!m_createSync || !m_dupNativeFence || !inFrame || m_nativeFenceBroken)
        return SyncFence();

    // Mesa can abort in dri_create_fence_fd after amdgpu has reported a lost
    // context. Do not enter the native-fence path once the GPU has reset.
    if (m_getGraphicsResetStatus && m_context.supportsGl("GL_EXT_robustness")) {
        using GetGraphicsResetStatus = GLenum (*)();
        const auto getGraphicsResetStatus = reinterpret_cast<GetGraphicsResetStatus>(
                m_getGraphicsResetStatus);
        if (getGraphicsResetStatus() != GL_NO_ERROR) {
            CF_WARNING(cfRender) << "GPU reset detected while exporting a release fence";
            m_nativeFenceBroken = true;
            return SyncFence();
        }
    }

    static const EGLint attribs[] = {EGL_NONE};
    auto createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(m_createSync);
    ScopedEglSync sync(m_context.display(),
                       createSync(m_context.display(), EGL_SYNC_NATIVE_FENCE_ANDROID, attribs),
                       m_destroySync);
    if (sync.get() == EGL_NO_SYNC_KHR) {
        m_nativeFenceBroken = true;
        CF_WARNING(cfRender) << "EGL native fence creation failed; disabling native fences";
        glFinish();
        return SyncFence();
    }

    // The fence fd only becomes available once the commands are in the driver.
    glFlush();
    auto dupFence = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(m_dupNativeFence);
    const int fd = dupFence(m_context.display(), sync.get());

    if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
        m_nativeFenceBroken = true;
        CF_WARNING(cfRender) << "EGL native fence export failed; disabling native fences";
        glFinish();
        return SyncFence();
    }
    return SyncFence(ScopedFd(fd));
}

} // namespace cutefish::render
