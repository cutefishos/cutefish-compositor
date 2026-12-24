// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/cross_gpu_blitter.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>

#include "backend/drm/drm_framebuffer.h"
#include "base/file.h"
#include "core/logging.h"

namespace cutefish::backend {

namespace {

constexpr EGLTimeKHR kFenceWaitTimeoutNs = 1'000'000'000ULL;

struct SavedEglContext {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface draw = EGL_NO_SURFACE;
    EGLSurface read = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;

    SavedEglContext()
        : display(eglGetCurrentDisplay())
        , draw(eglGetCurrentSurface(EGL_DRAW))
        , read(eglGetCurrentSurface(EGL_READ))
        , context(eglGetCurrentContext())
    {
    }

    ~SavedEglContext()
    {
        if (display != EGL_NO_DISPLAY)
            eglMakeCurrent(display, draw, read, context);
    }
};

GLuint compileShader(GLenum type, const char *source)
{
    const GLuint shader = glCreateShader(type);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        CF_WARNING(cfDrm) << "CrossGpuBlitter shader compile failed:" << log;
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

constexpr const char *kVertexShader =
        "attribute vec2 aPos;\n"
        "varying vec2 vTexCoord;\n"
        "void main() {\n"
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "    vTexCoord = vec2(aPos.x * 0.5 + 0.5, 0.5 - aPos.y * 0.5);\n"
        "}\n";

constexpr const char *kFragmentShader =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float;\n"
        "varying vec2 vTexCoord;\n"
        "uniform samplerExternalOES uTexture;\n"
        "void main() {\n"
        "    gl_FragColor = texture2D(uTexture, vTexCoord);\n"
        "}\n";

bool hasExt(const char *list, const char *name)
{
    return list && std::strstr(list, name) != nullptr;
}

} // namespace

struct CrossGpuBlitter::Impl {
    struct Target {
        EGLDisplay display = EGL_NO_DISPLAY;
        gbm_surface *surface = nullptr;
        EGLSurface eglSurface = EGL_NO_SURFACE;
        base::Size size;
        std::vector<uint64_t> modifiers;

        ~Target()
        {
            if (display != EGL_NO_DISPLAY && eglSurface != EGL_NO_SURFACE)
                eglDestroySurface(display, eglSurface);
            if (surface)
                gbm_surface_destroy(surface);
        }
    };

    struct CachedSource {
        const void *surfaceKey = nullptr;
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        GLuint texture = 0;
    };

    uint32_t format = DRM_FORMAT_XRGB8888;
    gbm_device *gbm = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    std::shared_ptr<Target> target;
    std::map<gbm_bo *, CachedSource> sources;
    EGLSyncKHR lastBlitSync = EGL_NO_SYNC_KHR;
    GLuint program = 0;
    bool hasNativeFence = false;
    bool hasWaitSync = false;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLWAITSYNCKHRPROC waitSync = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC clientWaitSync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupNativeFenceFd = nullptr;

    void drainLastBlit()
    {
        if (lastBlitSync == EGL_NO_SYNC_KHR)
            return;
        if (clientWaitSync)
            clientWaitSync(display, lastBlitSync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                           kFenceWaitTimeoutNs);
        if (destroySync)
            destroySync(display, lastBlitSync);
        lastBlitSync = EGL_NO_SYNC_KHR;
    }

    void releaseSource(CachedSource &entry)
    {
        if (entry.texture)
            glDeleteTextures(1, &entry.texture);
        if (entry.image != EGL_NO_IMAGE_KHR && destroyImage)
            destroyImage(display, entry.image);
        entry.texture = 0;
        entry.image = EGL_NO_IMAGE_KHR;
    }

    void clearSources(const void *onlySurface = nullptr)
    {
        if (sources.empty())
            return;
        drainLastBlit();
        for (auto it = sources.begin(); it != sources.end();) {
            if (!onlySurface || it->second.surfaceKey == onlySurface) {
                releaseSource(it->second);
                it = sources.erase(it);
            } else {
                ++it;
            }
        }
    }

    ~Impl()
    {
        if (display != EGL_NO_DISPLAY) {
            SavedEglContext saved;
            if (context != EGL_NO_CONTEXT
                && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
                clearSources();
                if (program)
                    glDeleteProgram(program);
            } else if (lastBlitSync != EGL_NO_SYNC_KHR && destroySync) {
                destroySync(display, lastBlitSync);
                lastBlitSync = EGL_NO_SYNC_KHR;
            }
            target.reset();
            if (context != EGL_NO_CONTEXT)
                eglDestroyContext(display, context);
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglTerminate(display);
        }
        target.reset();
        if (gbm)
            gbm_device_destroy(gbm);
    }
};

std::unique_ptr<CrossGpuBlitter> CrossGpuBlitter::create(int drmFd, uint32_t format)
{
    if (drmFd < 0)
        return nullptr;

    SavedEglContext saved;
    auto impl = std::make_unique<Impl>();
    impl->format = format;
    impl->gbm = gbm_create_device(drmFd);
    if (!impl->gbm) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: gbm_create_device failed";
        return nullptr;
    }

    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (getPlatformDisplay)
        impl->display = getPlatformDisplay(EGL_PLATFORM_GBM_KHR, impl->gbm, nullptr);
    if (impl->display == EGL_NO_DISPLAY)
        impl->display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(impl->gbm));
    if (impl->display == EGL_NO_DISPLAY) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: failed to get EGLDisplay";
        return nullptr;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(impl->display, &major, &minor)) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglInitialize failed";
        return nullptr;
    }
    const char *extensions = eglQueryString(impl->display, EGL_EXTENSIONS);
    if (!hasExt(extensions, "EGL_EXT_image_dma_buf_import")) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: EGL_EXT_image_dma_buf_import unavailable";
        return nullptr;
    }

    impl->createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
    impl->destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
    impl->imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!impl->createImage || !impl->destroyImage || !impl->imageTargetTexture) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: missing EGLImage entry points";
        return nullptr;
    }

    impl->createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
            eglGetProcAddress("eglCreateSyncKHR"));
    impl->destroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
            eglGetProcAddress("eglDestroySyncKHR"));
    impl->waitSync = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(
            eglGetProcAddress("eglWaitSyncKHR"));
    impl->clientWaitSync = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(
            eglGetProcAddress("eglClientWaitSyncKHR"));
    impl->dupNativeFenceFd = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    impl->hasNativeFence = hasExt(extensions, "EGL_ANDROID_native_fence_sync")
            && impl->createSync && impl->destroySync && impl->dupNativeFenceFd;
    impl->hasWaitSync = hasExt(extensions, "EGL_KHR_wait_sync") && impl->waitSync;

    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint configAttrs[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_NONE,
    };
    EGLConfig configs[64];
    EGLint count = 0;
    if (!eglChooseConfig(impl->display, configAttrs, configs, 64, &count) || count <= 0) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglChooseConfig failed";
        return nullptr;
    }
    impl->config = configs[0];
    for (EGLint i = 0; i < count; ++i) {
        EGLint visual = 0;
        if (eglGetConfigAttrib(impl->display, configs[i], EGL_NATIVE_VISUAL_ID, &visual)
            && uint32_t(visual) == format) {
            impl->config = configs[i];
            break;
        }
    }

    const EGLint contextAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    impl->context = eglCreateContext(impl->display, impl->config, EGL_NO_CONTEXT, contextAttrs);
    if (impl->context == EGL_NO_CONTEXT) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglCreateContext failed";
        return nullptr;
    }
    if (!eglMakeCurrent(impl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, impl->context)) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglMakeCurrent failed";
        return nullptr;
    }

    const GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    const GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return nullptr;
    }
    impl->program = glCreateProgram();
    glAttachShader(impl->program, vs);
    glAttachShader(impl->program, fs);
    glBindAttribLocation(impl->program, 0, "aPos");
    glLinkProgram(impl->program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(impl->program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(impl->program, sizeof(log), nullptr, log);
        CF_WARNING(cfDrm) << "CrossGpuBlitter program link failed:" << log;
        return nullptr;
    }
    glUseProgram(impl->program);
    glUniform1i(glGetUniformLocation(impl->program, "uTexture"), 0);

    CF_INFO(cfDrm) << "CrossGpuBlitter initialized on EGL vendor"
                   << eglQueryString(impl->display, EGL_VENDOR)
                   << "native-fence" << impl->hasNativeFence
                   << "wait-sync" << impl->hasWaitSync;
    return std::unique_ptr<CrossGpuBlitter>(new CrossGpuBlitter(std::move(impl)));
}

CrossGpuBlitter::CrossGpuBlitter(std::unique_ptr<Impl> impl)
    : m_impl(std::move(impl))
{
}

CrossGpuBlitter::~CrossGpuBlitter() = default;

void CrossGpuBlitter::retireSourceSurface(const void *srcSurfaceKey)
{
    if (!srcSurfaceKey || !m_impl || m_impl->sources.empty())
        return;
    SavedEglContext saved;
    if (eglMakeCurrent(m_impl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_impl->context))
        m_impl->clearSources(srcSurfaceKey);
}

bool CrossGpuBlitter::ensureSurface(const base::Size &size, const std::vector<uint64_t> &modifiers)
{
    if (m_impl->target && m_impl->target->size == size
        && m_impl->target->modifiers == modifiers) {
        return true;
    }

    auto next = std::make_shared<Impl::Target>();
    next->display = m_impl->display;

    // Prefer non-linear scanout modifiers (e.g. NVIDIA block-linear VRAM tiles).
    std::vector<uint64_t> tiled;
    for (uint64_t mod : modifiers) {
        if (mod != DRM_FORMAT_MOD_INVALID && mod != DRM_FORMAT_MOD_LINEAR)
            tiled.push_back(mod);
    }
    if (!tiled.empty()) {
        next->surface = gbm_surface_create_with_modifiers(
                m_impl->gbm, uint32_t(size.width()), uint32_t(size.height()),
                m_impl->format, tiled.data(), static_cast<unsigned int>(tiled.size()));
    }
    if (!next->surface) {
        next->surface = gbm_surface_create(
                m_impl->gbm, uint32_t(size.width()), uint32_t(size.height()),
                m_impl->format, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    }
    if (!next->surface) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: failed to create destination gbm_surface" << size;
        return false;
    }
    next->eglSurface = eglCreateWindowSurface(
            m_impl->display, m_impl->config,
            reinterpret_cast<EGLNativeWindowType>(next->surface), nullptr);
    if (next->eglSurface == EGL_NO_SURFACE) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglCreateWindowSurface failed";
        return false;
    }
    next->size = size;
    next->modifiers = modifiers;
    m_impl->target = std::move(next);
    return true;
}

CrossGpuBlitter::Result CrossGpuBlitter::blit(DrmDeviceApi *device, const void *srcSurfaceKey,
                                              gbm_bo *srcBo, const base::Size &size,
                                              const std::vector<uint64_t> &modifiers,
                                              int inFenceFd, bool useOutFence)
{
    Result result;
    if (!device || !srcBo || size.isEmpty())
        return result;

    SavedEglContext saved;
    if (!ensureSurface(size, modifiers))
        return result;

    std::shared_ptr<Impl::Target> target = m_impl->target;
    if (!eglMakeCurrent(m_impl->display, target->eglSurface, target->eglSurface, m_impl->context))
        return result;
    // KMS atomic flips pace presentation; never block the compositor thread here.
    eglSwapInterval(m_impl->display, 0);

    // Explicitly wait on the primary GPU's write fence on the secondary GPU
    // so we never sample half-rendered or uninitialized tiles.
    if (inFenceFd >= 0 && m_impl->hasNativeFence && m_impl->hasWaitSync) {
        const int duped = dup(inFenceFd);
        if (duped >= 0) {
            const EGLint syncAttrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, duped, EGL_NONE};
            EGLSyncKHR inSync = m_impl->createSync(
                    m_impl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, syncAttrs);
            if (inSync != EGL_NO_SYNC_KHR) {
                m_impl->waitSync(m_impl->display, inSync, 0);
                m_impl->destroySync(m_impl->display, inSync);
            } else {
                close(duped);
            }
        }
    }

    // Reuse a dedicated (EGLImageKHR, GLuint texture) pair per source BO to
    // avoid descriptor races when previous blits are still in flight on NVIDIA.
    auto it = m_impl->sources.find(srcBo);
    if (it != m_impl->sources.end() && it->second.surfaceKey != srcSurfaceKey) {
        m_impl->drainLastBlit();
        m_impl->releaseSource(it->second);
        m_impl->sources.erase(it);
        it = m_impl->sources.end();
    }
    if (it == m_impl->sources.end()) {
        const int dmabufFd = gbm_bo_get_fd(srcBo);
        if (dmabufFd < 0)
            return result;
        const uint32_t srcFormat = gbm_bo_get_format(srcBo);
        const uint32_t stride = gbm_bo_get_stride(srcBo);
        const uint32_t offset = gbm_bo_get_offset(srcBo, 0);
        const uint64_t mod = gbm_bo_get_modifier(srcBo);

        EGLint attrs[20];
        int n = 0;
        attrs[n++] = EGL_WIDTH;
        attrs[n++] = size.width();
        attrs[n++] = EGL_HEIGHT;
        attrs[n++] = size.height();
        attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[n++] = EGLint(srcFormat);
        attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attrs[n++] = dmabufFd;
        attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attrs[n++] = EGLint(offset);
        attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attrs[n++] = EGLint(stride);
        if (mod != DRM_FORMAT_MOD_INVALID) {
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[n++] = EGLint(mod & 0xffffffffu);
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[n++] = EGLint(mod >> 32);
        }
        attrs[n++] = EGL_NONE;

        EGLImageKHR image = m_impl->createImage(
                m_impl->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        close(dmabufFd);
        if (image == EGL_NO_IMAGE_KHR)
            return result;

        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_impl->imageTargetTexture(GL_TEXTURE_EXTERNAL_OES, image);

        it = m_impl->sources.emplace(srcBo, Impl::CachedSource {srcSurfaceKey, image, tex}).first;
    }

    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(m_impl->program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, it->second.texture);

    static constexpr GLfloat kQuad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);

    // Export an explicit fence for KMS IN_FENCE_FD so scanout waits on the RTX
    // blit completion without stalling the CPU (or wait briefly on modesets).
    EGLSyncKHR outSync = EGL_NO_SYNC_KHR;
    if (m_impl->hasNativeFence) {
        outSync = m_impl->createSync(m_impl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        glFlush();
        if (outSync != EGL_NO_SYNC_KHR && useOutFence) {
            const int outFd = m_impl->dupNativeFenceFd(m_impl->display, outSync);
            if (outFd >= 0) {
                result.acquireFence =
                        std::make_shared<render::SyncFence>(ScopedFd(outFd));
            }
        }
    }

    const bool swapped = eglSwapBuffers(m_impl->display, target->eglSurface) == EGL_TRUE;
    if (!swapped) {
        if (outSync != EGL_NO_SYNC_KHR)
            m_impl->destroySync(m_impl->display, outSync);
        return result;
    }

    if (outSync != EGL_NO_SYNC_KHR) {
        if (!result.acquireFence && m_impl->clientWaitSync) {
            m_impl->clientWaitSync(m_impl->display, outSync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                                   kFenceWaitTimeoutNs);
            m_impl->destroySync(m_impl->display, outSync);
        } else {
            if (m_impl->lastBlitSync != EGL_NO_SYNC_KHR)
                m_impl->destroySync(m_impl->display, m_impl->lastBlitSync);
            m_impl->lastBlitSync = outSync;
        }
    } else {
        glFinish();
    }

    gbm_bo *dstBo = gbm_surface_lock_front_buffer(target->surface);
    if (!dstBo)
        return result;

    DrmFramebuffer *fb = DrmFramebuffer::forBuffer(device, dstBo);
    if (!fb) {
        gbm_surface_release_buffer(target->surface, dstBo);
        return result;
    }

    result.framebuffer = fb;
    result.release = [target, dstBo] {
        gbm_surface_release_buffer(target->surface, dstBo);
    };
    return result;
}

} // namespace cutefish::backend
