// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_renderer.h"
#include "render/gl_damage_clip.h"

#include <GLES3/gl3.h>
// Extension declarations require the core GL types first.
#include <GLES2/gl2ext.h>
#include <algorithm>
#include <cmath>
#include <drm_fourcc.h>
#include <gbm.h>
#include <sys/stat.h>
#include <xf86drm.h>

#include "core/logging.h"
#include "render_shaders.h"
#include <cassert>
#include "base/region.h"
#include "base/transform.h"

namespace cutefish::render {

EglRenderer::EglRenderer(std::shared_ptr<EglContext> context, gbm_device *device)
    : m_context(std::move(context))
    , m_fences(*m_context)
    , m_timer(*m_context)
    , m_importer(m_context, device)
    , m_upload(m_context)
    , m_pass(m_context)
    , m_device(device)
{
}

EglRenderer::~EglRenderer()
{
    if (!m_colorProgram && !m_textureProgram && !m_crossFadeProgram && !m_externalProgram
        && !m_backdrop && !m_dropShadow && !textureCacheSize())
        return;
    ScopedEglCurrent current(*m_context);
    if (!current.valid())
        CF_FATAL(cfRender) << "Cannot make EGL context current for renderer retirement";
    m_backdrop.reset();
    m_dropShadow.reset();
    m_pass.releaseResources();
    clearTextureCache();
    m_colorProgram.reset();
    m_textureProgram.reset();
    m_crossFadeProgram.reset();
    m_externalProgram.reset();
}

std::unique_ptr<EglRenderer> EglRenderer::create(gbm_device *device, uint32_t format)
{
    auto context = EglContext::create(device, format);
    if (!context)
        return nullptr;
    return std::unique_ptr<EglRenderer>(new EglRenderer(std::move(context), device));
}

std::unique_ptr<EglRenderTarget> EglRenderer::createTarget(gbm_surface *surface, const base::Size &size)
{
    auto target = EglRenderTarget::create(m_context->display(), m_context->config(), surface, size);
    if (!target || !m_context->makeCurrent(target->eglSurface()))
        return nullptr;
    if (!m_colorProgram && !initPrograms()) {
        m_context->makeCurrent(m_lastTarget ? m_lastTarget->eglSurface() : EGL_NO_SURFACE);
        return nullptr;
    }
    m_lastTarget = target.get();
    eglSwapInterval(m_context->display(), 1);
    return target;
}

bool EglRenderer::initPrograms(const char *fragmentOverride, const char *externalOverride,
                               const char *backdropOverride)
{
    auto color =
            GlProgram::create(shaders::color_vertex_shader,
                              (fragmentOverride ? std::string(fragmentOverride)
                                                : clippedFragment(shaders::color_fragment_shader))
                                      .c_str());
    auto texture = GlProgram::create(shaders::texture_vertex_shader,
                                     clippedFragment(shaders::texture_fragment_shader).c_str());
    auto crossFade = GlProgram::create(shaders::texture_vertex_shader,
                                       clippedFragment(shaders::crossfade_fragment_shader).c_str());
    if (!color || !texture || !crossFade)
        return false;
    auto external =
            GlProgram::create(shaders::texture_vertex_shader,
                              (externalOverride ? std::string(externalOverride)
                                                : clippedFragment(shaders::external_fragment_shader,
                                                                  shaders::external_extension))
                                      .c_str());
    if (!external)
        CF_WARNING(cfRender)
                << "GL_OES_EGL_image_external is unavailable; DMA-BUF buffers cannot be composited";
    // A driver that cannot build blur and glass still gets a desktop without
    // them.
    auto backdrop = std::make_unique<BackdropFilter>(m_context);
    backdrop->setScratchCacheCap(m_backdropScratchCacheCap);
    if (backdrop->initialize(backdropOverride))
        m_backdrop = std::move(backdrop);
    else
        CF_WARNING(cfRender) << "Blur and glass shaders are unavailable; drawing without them";
    auto dropShadow = std::make_unique<DropShadow>();
    if (dropShadow->initialize())
        m_dropShadow = std::move(dropShadow);
    else
        CF_WARNING(cfRender) << "The shadow shader is unavailable; drawing without shadows";
    m_colorProgram = std::move(color);
    m_textureProgram = std::move(texture);
    m_crossFadeProgram = std::move(crossFade);
    m_externalProgram = std::move(external);
    // A deleted program's name can come back on a new one.
    m_clipUniforms.clear();
    m_colorUniform = m_colorProgram.uniform("uColor");
    resolveTextureUniforms(m_textureUniforms, m_textureProgram);
    m_crossFadeUniforms = CrossFadeUniforms();
    m_crossFadeUniforms.fromTexture = m_crossFadeProgram.uniform("uFromTexture");
    m_crossFadeUniforms.toTexture = m_crossFadeProgram.uniform("uToTexture");
    m_crossFadeUniforms.fromTransform = m_crossFadeProgram.uniform("uFromTransform");
    m_crossFadeUniforms.toTransform = m_crossFadeProgram.uniform("uToTransform");
    m_crossFadeUniforms.fromBounds = m_crossFadeProgram.uniform("uFromBounds");
    m_crossFadeUniforms.toBounds = m_crossFadeProgram.uniform("uToBounds");
    m_crossFadeUniforms.flags = m_crossFadeProgram.uniform("uFlags");
    m_crossFadeUniforms.blend = m_crossFadeProgram.uniform("uBlend");
    m_crossFadeUniforms.alpha = m_crossFadeProgram.uniform("uAlpha");
    glUseProgram(m_crossFadeProgram);
    glUniform1i(m_crossFadeUniforms.fromTexture, 0);
    glUniform1i(m_crossFadeUniforms.toTexture, 1);
    if (m_externalProgram)
        resolveTextureUniforms(m_externalUniforms, m_externalProgram);
    return true;
}

void EglRenderer::resolveTextureUniforms(TextureUniforms &uniforms, const GlProgram &program)
{
    uniforms = TextureUniforms();
    uniforms.texture = program.uniform("uTexture");
    uniforms.alpha = program.uniform("uAlpha");
    uniforms.swizzle = program.uniform("uSwizzle");
    uniforms.hasAlpha = program.uniform("uHasAlpha");
    // The sampler always reads unit 0.
    glUseProgram(program);
    glUniform1i(uniforms.texture, 0);
}

EglRenderer::ClipUniforms &EglRenderer::clipUniforms(const GlProgram &program)
{
    for (ClipUniforms &entry : m_clipUniforms) {
        if (entry.program == program)
            return entry;
    }
    ClipUniforms entry;
    entry.program = program;
    entry.count = program.uniform("uClipCount");
    entry.clips = program.uniform("uClips");
    entry.clipRadii = program.uniform("uClipRadii");
    entry.viewportRect = program.uniform("uViewportRect");
    entry.outputTransform = program.uniform("uOutputTransform");
    entry.outlineBounds = program.uniform("uOutlineBounds");
    entry.outlineRadius = program.uniform("uOutlineRadius");
    entry.outlineWidth = program.uniform("uOutlineWidth");
    entry.continuousCorners = program.uniform("uContinuousCorners");
    m_clipUniforms.push_back(entry);
    return m_clipUniforms.back();
}

bool EglRenderer::makeCurrent(EglRenderTarget *target)
{
    if (!target || !m_context->makeCurrent(target->eglSurface()))
        return false;
    m_lastTarget = target;
    return true;
}

bool EglRenderer::makeContextCurrent()
{
    if (m_current)
        return true;
    if (m_lastTarget && !m_lastTarget->requiresRecreation()
        && !m_lastTarget->awaitingDiscardedBuffer())
        return makeCurrent(m_lastTarget);
    // Context-only uploads can use the existing retirement binding before
    // the unusable native target is retired, as between modesets.
    return m_context->makeCurrent();
}

void EglRenderer::releaseTarget(EglRenderTarget *target)
{
    if (!target || target != m_lastTarget)
        return;
    const bool failedPool = target->requiresRecreation() || target->awaitingDiscardedBuffer();
    // Native retirement is the caller's responsibility. GL caches belong
    // to the context, not this window surface: do not try to bind an
    // exhausted GBM pool just to delete them.
    const bool current = failedPool ? m_context->makeCurrent() : makeCurrent(target);
    if (!current)
        CF_FATAL(cfRender) << "Cannot make EGL context current for output texture retirement";
    if (m_backdrop)
        m_backdrop->resetTextures();
    clearTextureCache();
    m_current = nullptr;
    m_lastTarget = nullptr;
    // Left current, the EGLSurface and its GBM buffers would outlive
    // gbm_surface_destroy.
    if (!failedPool)
        m_context->makeCurrent();
}

void EglRenderer::waitFence(const SyncFence &fence)
{
    m_fences.wait(fence, m_current != nullptr, kFenceWaitMs);
}

SyncFence EglRenderer::createReleaseFence()
{
    return m_fences.release(m_current != nullptr);
}

GpuTimer::Mark EglRenderer::markDrawn()
{
    return m_current ? m_timer.mark() : GpuTimer::Mark();
}

std::optional<GpuTimer::Time> EglRenderer::drawnAt(const GpuTimer::Mark &mark)
{
    if (!mark.isValid() || !makeContextCurrent())
        return std::nullopt;
    return m_timer.reached(mark);
}

std::unique_ptr<Texture> EglRenderer::createTexture(const base::Size &size, const uint8_t *pixels,
                                                    int stride, PixelFormat format)
{
    if (!makeContextCurrent())
        return nullptr;
    return m_upload.create(size, pixels, stride, format);
}

bool EglRenderer::updateTexture(Texture *texture, const uint8_t *pixels, int stride,
                                PixelFormat format)
{
    if (!makeContextCurrent())
        return false;
    return m_upload.update(texture, pixels, stride, format);
}

bool EglRenderer::updateTexture(Texture *texture, const uint8_t *pixels, int stride,
                                PixelFormat format, const base::Region &damage)
{
    if (!makeContextCurrent())
        return false;
    return m_upload.update(texture, pixels, stride, format, damage);
}

std::shared_ptr<Texture> EglRenderer::importDmaBuf(const DmaBufAttributes &attributes)
{
    if (!makeContextCurrent() || !m_externalProgram)
        return nullptr;
    return m_importer.import(attributes);
}

ui::Bitmap EglRenderer::captureFrame(const std::function<void()> &paint)
{
    if (!m_current || m_pass.viewport().isEmpty())
        return {};
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    return m_pass.capture(*this, m_current->size(), paint);
}

ui::Bitmap EglRenderer::captureImage(const OutputRenderContext &context, const base::Size &size,
                                     const std::function<void()> &paint)
{
    if (!m_current)
        return {};
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    return m_pass.captureImage(*this, context, size, paint);
}

std::shared_ptr<PendingImage> EglRenderer::captureFrameLater(const std::function<void()> &paint)
{
    if (!m_current || m_pass.viewport().isEmpty())
        return nullptr;
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    return m_pass.readBack(*this, outputContext(), m_current->size(), paint);
}

std::shared_ptr<PendingImage> EglRenderer::captureImageLater(const OutputRenderContext &context,
                                                             const base::Size &size,
                                                             const std::function<void()> &paint)
{
    if (!m_current)
        return nullptr;
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    return m_pass.readBack(*this, context, size, paint);
}

bool EglRenderer::captureToDmaBuf(const OutputRenderContext &context, const base::Size &size,
                                  const DmaBufAttributes &attributes,
                                  const std::function<void()> &paint)
{
    if (!m_current || attributes.size != size)
        return false;
    const auto &formats = captureDmaBufFormats();
    const auto format = formats.find(attributes.format);
    if (format == formats.end()
        || std::find(format->second.begin(), format->second.end(), attributes.modifier)
                == format->second.end())
        return false;
    EGLImageKHR image = m_importer.createImage(attributes);
    if (image == EGL_NO_IMAGE_KHR)
        return false;
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    const bool ok = m_pass.captureToImage(*this, context, size, image, paint);
    auto destroyImage =
            reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    if (destroyImage)
        destroyImage(m_context->display(), image);
    return ok;
}

bool EglRenderer::copyOutputFrame(const base::Size &size)
{
    if (!m_current || !capturing || size != m_current->size()
        || !m_context->glVersion().starts_with("OpenGL ES 3"))
        return false;
    GLint destination = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &destination);
    if (static_cast<unsigned int>(destination) == m_frameFramebuffer)
        return false;
    const bool scissored = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    // Both are bottom-up, so the rows land as a paint would have put them.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_frameFramebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination);
    glBlitFramebuffer(0, 0, size.width(), size.height(), 0, 0, size.width(), size.height(),
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, destination);
    if (scissored)
        glEnable(GL_SCISSOR_TEST);
    return glGetError() == GL_NO_ERROR;
}

// One probe per format with a linear layout, so a client never learns of a
// format the frame path would refuse.
const DmaBufFormats &EglRenderer::captureDmaBufFormats() const
{
    if (m_captureFormats)
        return *m_captureFormats;
    m_captureFormats.emplace();
    if (!m_device)
        return *m_captureFormats;
    ScopedEglCurrent current(*m_context);
    auto imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!current.valid() || !imageTargetTexture)
        return *m_captureFormats;

    const int fd = gbm_device_get_fd(m_device);
    struct stat deviceStat = {};
    if (char *node = drmGetRenderDeviceNameFromFd(fd)) {
        if (stat(node, &deviceStat) == 0)
            m_captureDevice = deviceStat.st_rdev;
        free(node);
    }
    if (!m_captureDevice)
        m_captureDevice = m_importer.mainDevice();

    const auto renderable = [&](gbm_bo *bo, uint32_t format, uint64_t modifier) {
        DmaBufAttributes attributes;
        attributes.size = base::Size(16, 16);
        attributes.format = format;
        attributes.modifier = modifier;
        DmaBufPlane plane;
        plane.fd = ScopedFd(gbm_bo_get_fd(bo));
        plane.stride = gbm_bo_get_stride(bo);
        attributes.planes.push_back(std::move(plane));
        if (attributes.planes.front().fd.get() < 0)
            return false;
        EGLImageKHR image = m_importer.createImage(attributes);
        if (image == EGL_NO_IMAGE_KHR)
            return false;
        GLuint name = 0, framebuffer = 0;
        glGenTextures(1, &name);
        glBindTexture(GL_TEXTURE_2D, name);
        imageTargetTexture(GL_TEXTURE_2D, image);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, name, 0);
        const bool ok = glGetError() == GL_NO_ERROR
                && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &name);
        auto destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
        if (destroyImage)
            destroyImage(m_context->display(), image);
        return ok;
    };

    for (const uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}) {
        std::vector<uint64_t> modifiers;
        // Clients that name modifiers never offer INVALID, so an explicit
        // LINEAR is needed.
        const uint64_t linear = DRM_FORMAT_MOD_LINEAR;
        if (gbm_bo *bo = gbm_bo_create_with_modifiers2(m_device, 16, 16, format, &linear, 1,
                                                       GBM_BO_USE_RENDERING)) {
            if (gbm_bo_get_modifier(bo) == DRM_FORMAT_MOD_LINEAR
                && renderable(bo, format, DRM_FORMAT_MOD_LINEAR))
                modifiers.push_back(DRM_FORMAT_MOD_LINEAR);
            gbm_bo_destroy(bo);
        }
        // Some GBM backends, virgl among them, only allocate through the flag
        // and report INVALID.
        if (gbm_bo *bo = gbm_bo_create(m_device, 16, 16, format,
                                       GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR)) {
            const uint64_t modifier = gbm_bo_get_modifier(bo);
            if (std::find(modifiers.begin(), modifiers.end(), modifier) == modifiers.end()
                && renderable(bo, format, modifier))
                modifiers.push_back(modifier);
            gbm_bo_destroy(bo);
        }
        if (!modifiers.empty())
            m_captureFormats->emplace(format, std::move(modifiers));
    }
    CF_INFO(cfRender).printf("Captures can render into %zu DMA-BUF formats",
           m_captureFormats->size());
    return *m_captureFormats;
}

dev_t EglRenderer::captureDmaBufDevice() const
{
    captureDmaBufFormats();
    return m_captureDevice;
}

ui::Bitmap EglRenderer::renderToImage(const base::Size &size, const std::function<void()> &paint)
{
    if (!m_current)
        return {};
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    return m_pass.renderToImage(*this, size, paint);
}

bool EglRenderer::renderToTexture(std::unique_ptr<Texture> &texture, const base::Rect &bounds,
                                  const std::function<void()> &paint)
{
    return renderToTexture(texture, bounds, base::Rect(), paint);
}

bool EglRenderer::renderToTexture(std::unique_ptr<Texture> &texture, const base::Rect &bounds,
                                  const base::Rect &repaint, const std::function<void()> &paint)
{
    if (!m_current)
        return false;
    ScopedValue offscreen(m_renderingOffscreen);
    m_renderingOffscreen = true;
    return m_pass.render(*this, texture, bounds, paint, repaint);
}

std::unique_ptr<Texture> EglRenderer::renderShadow(const base::Size &size,
                                                   const std::vector<ShadowLobe> &lobes,
                                                   const std::function<void()> &paintCaster)
{
    if (!m_current || !m_dropShadow)
        return nullptr;
    // A clip of the node being painted would cut into the caster.
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    const double scale = rasterScale();
    setRasterScale(1);
    auto texture = m_dropShadow->render(*this, size, lobes, paintCaster);
    setRasterScale(scale);
    return texture;
}

void EglRenderer::enableTrilinearFiltering(Texture *texture)
{
    if (m_current)
        m_pass.generateMipmaps(texture);
}

void EglRenderer::limitMipmapLevel(Texture *texture, int level)
{
    if (m_current)
        m_pass.limitMipmapLevel(texture, level);
}

void EglRenderer::prepareDamage(const base::Region &damage, const std::vector<base::Rect> &samples)
{
    prepareDamage(damage, samples, !samples.empty());
}

void EglRenderer::prepareDamage(const base::Region &damage, const std::vector<base::Rect> &samples,
                                bool singleScissor)
{
    if (!m_current || capturing || m_renderingOffscreen || m_current->damagePrepared())
        return;
    applyRepaint(m_current->prepareDamageRegion(damage, samples, outputContext(), singleScissor));
}

bool EglRenderer::repaints(const base::Rect &logical) const
{
    if (!m_current || capturing || !m_repaint)
        return true;
    // Nested window passes can ask about the *output's* backdrop. Keep the
    // original mapping here instead of using the temporary offscreen context.
    return m_repaint->intersects(physicalDamage(logical, m_repaintContext, m_current->size()));
}

bool EglRenderer::drawsInto(const base::Rect &logical) const
{
    // An offscreen texture can have its own, independent partial repaint.
    if (!Renderer::drawsInto(logical))
        return false;
    return m_renderingOffscreen || !m_logicalRepaint || m_logicalRepaint->intersects(logical);
}

bool EglRenderer::endFrame()
{
    if (!m_current)
        return false;
    const bool ok = m_current->swap(m_swapState);
    ++m_framesEnded;
    if (m_backdrop) {
        m_backdrop->frameEnded();
        if (m_backdrop->mayHoldUnshown())
            scheduleBackdropRelease();
    }
    glDisable(GL_SCISSOR_TEST);
    m_repaint.reset();
    m_logicalRepaint.reset();
    paintClip.reset();
    m_current = nullptr;
    return ok;
}

void EglRenderer::setBackdropScratchCacheCap(uint64_t bytes)
{
    m_backdropScratchCacheCap = bytes;
    if (m_backdrop)
        m_backdrop->setScratchCacheCap(bytes);
}

BackdropFilter::MemoryStats EglRenderer::backdropMemoryStats() const
{
    auto stats = m_backdrop ? m_backdrop->memoryStats() : BackdropFilter::MemoryStats();
    stats.scratchCapBytes = m_backdropScratchCacheCap;
    return stats;
}

void EglRenderer::scheduleBackdropRelease()
{
    if (!m_backdropRelease) {
        m_backdropRelease = std::make_unique<base::Timer>();
        m_backdropRelease->setSingleShot(true);
        m_backdropRelease->onTimeout = [this] {
            releaseUnshownBackdrops();
        };
    }
    if (m_backdropRelease->isActive())
        return;
    m_framesAtRelease = m_framesEnded;
    m_backdropRelease->start(m_backdropReleaseDelay);
}

void EglRenderer::releaseUnshownBackdrops()
{
    if (!m_backdrop || !m_backdrop->mayHoldUnshown())
        return;
    // Frames drawn meanwhile restart the delay.
    if (m_current || m_framesEnded != m_framesAtRelease) {
        m_framesAtRelease = m_framesEnded;
        m_backdropRelease->start(m_backdropReleaseDelay);
        return;
    }
    ScopedEglCurrent current(*m_context);
    if (current.valid())
        m_backdrop->releaseUnshown();
}

void EglRenderer::invalidateFrame()
{
    if (m_current)
        m_current->invalidate();
}

void EglRenderer::tintFrame(const ColorTransform &transform)
{
    if (!m_current || transform.isIdentity())
        return;
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    glViewport(0, 0, m_current->size().width(), m_current->size().height());
    glDisable(GL_SCISSOR_TEST);
    static constexpr float vertices[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glUseProgram(m_colorProgram);
    applyRoundedClip(m_colorProgram);
    glUniform4f(m_colorUniform, transform.red, transform.green, transform.blue, 1);
    glVertexAttribPointer(GlProgram::kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(GlProgram::kPositionAttribute);
    glEnable(GL_BLEND);
    // The destination times the gains, its alpha kept.
    glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_ZERO, GL_ONE);
    if (m_repaint) {
        // The normal color fallback invalidates the target before painting,
        // so this is a full region. Do not write outside a declared damage
        // region even if a caller supplied an already repaired partial image.
        glEnable(GL_SCISSOR_TEST);
        paintDamageRects(*m_repaint, m_current->size().height(),
                         [] { glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); });
    } else {
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glDisable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisableVertexAttribArray(GlProgram::kPositionAttribute);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (m_repaint)
        applyRepaint(*m_repaint);
}

void EglRenderer::cancelFrame()
{
    glDisable(GL_SCISSOR_TEST);
    m_repaint.reset();
    m_logicalRepaint.reset();
    paintClip.reset();
    if (m_current)
        m_current->cancelFrame();
    m_current = nullptr;
}

void EglRenderer::setOutputContext(OutputRenderContext context)
{
    Renderer::setOutputContext(std::move(context));
    if (m_current)
        beginFrame(m_current);
}

bool EglRenderer::beginFrame(RenderTarget *target)
{
    auto *eglTarget = static_cast<EglRenderTarget *>(target);
    if (!eglTarget)
        return false;
    // A pool starved by an abandoned post must not require a successful
    // eglMakeCurrent() just to observe its grace deadline or terminal fault.
    const bool poolReady = eglTarget->checkDiscardedPool();
    if (poolReady && !makeCurrent(eglTarget))
        return false;
    if (!poolReady || !eglTarget->beginFrame()) {
        if (poolReady || m_current)
            glDisable(GL_SCISSOR_TEST);
        m_current = nullptr;
        m_repaint.reset();
        m_logicalRepaint.reset();
        paintClip.reset();
        return false;
    }
    m_current = eglTarget;
    const base::Rect content = outputContext().nativeContentRect.isEmpty()
            ? base::Rect(base::Point(), eglTarget->size())
            : outputContext().nativeContentRect;
    GLint framebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    m_frameFramebuffer = static_cast<unsigned int>(framebuffer);
    m_pass.setGeometry(content.size(), outputContext().logicalViewport.topLeft());
    glViewport(content.x(), eglTarget->size().height() - content.y() - content.height(),
               content.width(), content.height());
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    m_repaint.reset();
    m_logicalRepaint.reset();
    paintClip.reset();
    return true;
}

void EglRenderer::applyRepaint(const base::Region &repaint)
{
    m_repaint = repaint;
    m_repaintContext = outputContext();
    m_logicalRepaint = logicalRepaintRegion(repaint, m_repaintContext, m_current->size());
    paintClip = m_logicalRepaint ? std::optional<base::Rect>(m_logicalRepaint->boundingRect())
                                 : std::nullopt;
    // Leave the enclosing scissor as the GL pass restore point. Ordinary
    // scene draws further restrict it to the exact disjoint rectangles.
    const auto bounds = repaint.boundingRect();
    glEnable(GL_SCISSOR_TEST);
    glScissor(bounds.x(), m_current->size().height() - bounds.bottom(),
              bounds.width(), bounds.height());
}

} // namespace cutefish::render
