// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/gl_render_pass.h"

#include <GLES3/gl3.h>
// Extension declarations require the core GL types first.
#include <GLES2/gl2ext.h>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>

#include "render/gl_program.h"
#include <cassert>
#include "base/geometry.h"

namespace cutefish::render {
namespace {

// Every draw sets its own program, textures, blend and attributes, so only the
// framebuffer, viewport and scissor are saved; pixel transfer buffer bindings
// are dropped.
class ScopedGlState
{
public:
    ScopedGlState(const EglContext &context, std::array<int, 4> &trackedViewport)
        : es3(context.glVersion().starts_with("OpenGL ES 3"))
        , m_trackedViewport(trackedViewport)
        , m_savedTrackedViewport(trackedViewport)
    {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        if (es3) {
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        scissored = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
    }

    ~ScopedGlState()
    {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        if (es3)
            glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        m_trackedViewport = m_savedTrackedViewport;
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        scissored ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
    }

    ScopedGlState(const ScopedGlState &) = delete;
    ScopedGlState &operator=(const ScopedGlState &) = delete;

private:
    bool es3;
    std::array<int, 4> &m_trackedViewport;
    std::array<int, 4> m_savedTrackedViewport;
    GLint framebuffer = 0, readFramebuffer = 0, viewport[4] = {}, scissor[4] = {};
    bool scissored = false;
};

class Framebuffer
{
public:
    explicit Framebuffer(GLuint texture)
    {
        glGenFramebuffers(1, &m_name);
        glBindFramebuffer(GL_FRAMEBUFFER, m_name);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    }

    ~Framebuffer() { glDeleteFramebuffers(1, &m_name); }

    Framebuffer(const Framebuffer &) = delete;
    Framebuffer &operator=(const Framebuffer &) = delete;

    bool complete() const
    {
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

private:
    GLuint m_name = 0;
};

class RendererState
{
public:
    explicit RendererState(Renderer &renderer)
        : m_renderer(renderer)
        , m_context(renderer.outputContext())
        , m_scale(renderer.rasterScale())
        , m_submission(renderer.presentationSubmission)
        , m_capturing(renderer.capturing)
        , m_backdropScope(std::exchange(renderer.backdropScope, 0))
        , m_paintClip(std::exchange(renderer.paintClip, std::nullopt))
    {
        renderer.presentationSubmission = nullptr;
    }

    ~RendererState()
    {
        m_renderer.Renderer::setOutputContext(m_context);
        m_renderer.setRasterScale(m_scale);
        m_renderer.presentationSubmission = m_submission;
        m_renderer.capturing = m_capturing;
        m_renderer.backdropScope = m_backdropScope;
        m_renderer.paintClip = m_paintClip;
    }

    RendererState(const RendererState &) = delete;
    RendererState &operator=(const RendererState &) = delete;

private:
    Renderer &m_renderer;
    OutputRenderContext m_context;
    double m_scale;
    PresentationSubmission *m_submission;
    bool m_capturing;
    uint64_t m_backdropScope;
    std::optional<base::Rect> m_paintClip;
};

std::unique_ptr<GlTexture> allocate(const std::shared_ptr<EglContext> &context, const base::Size &size,
                                    GLint filter)
{
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size.width(), size.height(), 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    return std::make_unique<GlTexture>(name, size, PixelFormat::Rgba8888, GL_TEXTURE_2D, context);
}

// Convert the red and blue bytes of one RGBA pixel, regardless of alignment.
uint32_t swappedRedBlue(const uint8_t *bytes)
{
    uint32_t pixel;
    std::memcpy(&pixel, bytes, sizeof(pixel));
    constexpr uint32_t redBlue = std::endian::native == std::endian::little
            ? 0x00ff00ffu : 0xff00ff00u;
    return (pixel & ~redBlue) | std::rotl(pixel & redBlue, 16);
}

class GlPendingImage : public PendingImage
{
public:
    GlPendingImage(std::shared_ptr<EglContext> context, GLuint buffer, const base::Size &size, bool bottomUp)
        : m_context(std::move(context))
        , m_buffer(buffer)
        , m_size(size)
        , m_bottomUp(bottomUp)
    {
    }

    ~GlPendingImage() override
    {
        ScopedEglCurrent current(*m_context);
        if (current.valid())
            glDeleteBuffers(1, &m_buffer);
    }

    ui::Bitmap take() override
    {
        // Output sessions of one output share the read.
        if (m_taken)
            return m_image;
        m_taken = true;
        ScopedEglCurrent current(*m_context);
        if (!current.valid())
            return {};
        GLint previous = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previous);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer);
        const size_t bytes = size_t(m_size.width()) * m_size.height() * 4;
        ui::Bitmap image(m_size, ui::Bitmap::Format::Argb32Premultiplied);
        const void *pixels = image.isNull()
                ? nullptr
                : glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT);
        if (pixels) {
            std::memcpy(image.bits(), pixels, bytes);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, previous);
        if (pixels) {
            // Keep the contiguous PBO read: mappings may be uncached. Flip
            // rows and swap red/blue in owned CPU memory, without extra images.
            uint8_t *data = image.bits();
            const int pairs = m_bottomUp ? m_size.height() / 2 : 0;
            for (int y = 0; y < pairs; ++y) {
                uint8_t *top = data + size_t(y) * image.stride();
                uint8_t *bottom = data + size_t(m_size.height() - 1 - y) * image.stride();
                for (int x = 0; x < m_size.width(); ++x) {
                    const size_t i = size_t(x) * 4;
                    const uint32_t first = swappedRedBlue(top + i);
                    const uint32_t last = swappedRedBlue(bottom + i);
                    std::memcpy(top + i, &last, sizeof(last));
                    std::memcpy(bottom + i, &first, sizeof(first));
                }
            }
            for (int y = pairs; y < m_size.height() - pairs; ++y) {
                uint8_t *row = data + size_t(y) * image.stride();
                for (int x = 0; x < m_size.width(); ++x) {
                    uint8_t *bytes = row + size_t(x) * 4;
                    const uint32_t pixel = swappedRedBlue(bytes);
                    std::memcpy(bytes, &pixel, sizeof(pixel));
                }
            }
            m_image = std::move(image);
        }
        return m_image;
    }

private:
    std::shared_ptr<EglContext> m_context;
    GLuint m_buffer;
    base::Size m_size;
    bool m_bottomUp;
    bool m_taken = false;
    ui::Bitmap m_image;
};

} // namespace

base::Rect BackdropSource::framebufferRect(const base::Rect &rect) const
{
    const base::Size layout = oriented();
    const base::Rect r = rect.translated(-offset.toPoint());
    base::Rect turned = r;
    switch (transform) {
    case 1:
        turned = base::Rect(r.y(), layout.width() - r.x() - r.width(), r.height(), r.width());
        break;
    case 2:
        turned = base::Rect(layout.width() - r.x() - r.width(), layout.height() - r.y() - r.height(),
                       r.width(), r.height());
        break;
    case 3:
        turned = base::Rect(layout.height() - r.y() - r.height(), r.x(), r.height(), r.width());
        break;
    }
    return base::Rect(turned.x(), size.height() - turned.y() - turned.height(), turned.width(),
                 turned.height());
}

void GlRenderPass::setGlViewport(int x, int y, int width, int height)
{
    m_glViewport = {x, y, width, height};
    glViewport(x, y, width, height);
}

std::vector<BackdropSource> GlRenderPass::backdropSources(double scale, uint32_t transform) const
{
    auto sources = m_sources;
    GLint framebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    sources.push_back({static_cast<unsigned int>(framebuffer), m_viewport, m_offset, transform,
                       m_targetTexture});
    for (auto &source : sources)
        source.offset *= scale;
    return sources;
}

ui::Bitmap GlRenderPass::capture(Renderer &renderer, const base::Size &size,
                                 const std::function<void()> &paint)
{
    return captureImage(renderer, renderer.outputContext(), size, paint);
}

std::unique_ptr<GlTexture> GlRenderPass::captureTexture(Renderer &renderer,
                                                        const OutputRenderContext &context,
                                                        const base::Size &size,
                                                        const std::function<void()> &paint)
{
    if (size.isEmpty())
        return nullptr;
    const GLint limit = maxTextureSize();
    if (size.width() > limit || size.height() > limit)
        return nullptr;
    auto texture = allocate(m_context, size, GL_NEAREST);
    Framebuffer framebuffer(texture->name());
    // Match the window-system row order when filtering the capture. Opposite
    // blit directions can round the same background sample differently.
    static const auto setParameter = reinterpret_cast<PFNGLFRAMEBUFFERPARAMETERIMESAPROC>(
            eglGetProcAddress("glFramebufferParameteriMESA"));
    if (!m_topDownCapture.has_value())
        m_topDownCapture = setParameter && m_context->supportsGl("GL_MESA_framebuffer_flip_y");
    if (*m_topDownCapture)
        setParameter(GL_FRAMEBUFFER, GL_FRAMEBUFFER_FLIP_Y_MESA, GL_TRUE);
    if (!framebuffer.complete())
        return nullptr;
    ScopedValue viewport(m_viewport);
    ScopedValue offset(m_offset);
    ScopedValue targetTexture(m_targetTexture);
    m_targetTexture = nullptr;
    renderer.Renderer::setOutputContext(context);
    // Letterboxed content keeps its place in the buffer, as on the display.
    const base::Rect content = context.nativeContentRect.isEmpty() ? base::Rect(base::Point(), size)
                                                              : context.nativeContentRect;
    m_viewport = content.size();
    m_offset = context.logicalViewport.topLeft();
    setGlViewport(content.x(), size.height() - content.y() - content.height(), content.width(),
                  content.height());
    glDisable(GL_SCISSOR_TEST);
    renderer.capturing = true;
    renderer.clear({0, 0, 0, 0});
    paint();
    // The flip belongs to this framebuffer. A new attachment reads the stored rows.
    texture->inverted = !*m_topDownCapture;
    return texture;
}

ui::Bitmap GlRenderPass::captureImage(Renderer &renderer, const OutputRenderContext &context,
                                      const base::Size &size, const std::function<void()> &paint)
{
    ScopedGlState state(*m_context, m_glViewport);
    RendererState rendererState(renderer);
    ui::Bitmap image(size, ui::Bitmap::Format::Rgba8888Premultiplied);
    if (image.isNull())
        return {};
    auto texture = captureTexture(renderer, context, size, paint);
    if (!texture)
        return {};
    Framebuffer framebuffer(texture->name());
    if (!framebuffer.complete())
        return {};
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, image.bits());
    if (glGetError() != GL_NO_ERROR)
        return {};
    if (texture->inverted)
        image = image.mirrored(false, true);
    return image.converted(ui::Bitmap::Format::Argb32Premultiplied);
}

std::shared_ptr<PendingImage> GlRenderPass::readBack(Renderer &renderer,
                                                     const OutputRenderContext &context,
                                                     const base::Size &size,
                                                     const std::function<void()> &paint)
{
    if (!m_context->glVersion().starts_with("OpenGL ES 3"))
        return nullptr;
    ScopedGlState state(*m_context, m_glViewport);
    RendererState rendererState(renderer);
    auto texture = captureTexture(renderer, context, size, paint);
    if (!texture)
        return nullptr;
    Framebuffer framebuffer(texture->name());
    if (!framebuffer.complete())
        return nullptr;
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    auto pending = std::make_shared<GlPendingImage>(m_context, buffer, size, texture->inverted);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(size.width()) * size.height() * 4, nullptr,
                 GL_STREAM_READ);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    // Into the buffer: returns once queued, not once the GPU is done.
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (glGetError() != GL_NO_ERROR)
        return nullptr;
    return pending;
}

std::shared_ptr<PendingImage> GlRenderPass::readFramebuffer(unsigned int framebuffer,
                                                          const base::Size &size,
                                                          std::optional<bool> &supportedFormat)
{
    if (!m_context->glVersion().starts_with("OpenGL ES 3") || size.isEmpty())
        return nullptr;
    const int limit = maxTextureSize();
    if (size.width() > limit || size.height() > limit)
        return nullptr;
    ScopedGlState state(*m_context, m_glViewport);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    // The existing capture resolves into RGBA8 first. Restrict the shortcut
    // to equivalent single-sample 8-bit sources; other formats keep that path.
    if (!supportedFormat.has_value()) {
        GLint red = 0, green = 0, blue = 0, alpha = 0, samples = 0, encoding = 0, component = 0;
        glGetIntegerv(GL_RED_BITS, &red);
        glGetIntegerv(GL_GREEN_BITS, &green);
        glGetIntegerv(GL_BLUE_BITS, &blue);
        glGetIntegerv(GL_ALPHA_BITS, &alpha);
        glGetIntegerv(GL_SAMPLES, &samples);
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,
                                              framebuffer ? GL_COLOR_ATTACHMENT0 : GL_BACK,
                                              GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING, &encoding);
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,
                                              framebuffer ? GL_COLOR_ATTACHMENT0 : GL_BACK,
                                              GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &component);
        if (glGetError() != GL_NO_ERROR)
            return nullptr;
        supportedFormat = red == 8 && green == 8 && blue == 8 && (alpha == 0 || alpha == 8)
                && samples == 0 && encoding == GL_LINEAR && component == GL_UNSIGNED_NORMALIZED;
    }
    if (!*supportedFormat)
        return nullptr;
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    auto pending = std::make_shared<GlPendingImage>(m_context, buffer, size, true);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(size.width()) * size.height() * 4, nullptr,
                 GL_STREAM_READ);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (glGetError() != GL_NO_ERROR)
        return nullptr;
    return pending;
}

// Drawn flipped into a GL_TEXTURE_2D bound to the DMA-BUF's EGLImage, so the
// pixels never leave the GPU.
bool GlRenderPass::captureToImage(Renderer &renderer, const OutputRenderContext &context,
                                  const base::Size &size, EGLImageKHR image,
                                  const std::function<void()> &paint)
{
    ScopedGlState state(*m_context, m_glViewport);
    RendererState rendererState(renderer);
    auto imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!imageTargetTexture || image == EGL_NO_IMAGE_KHR)
        return false;
    auto texture = captureTexture(renderer, context, size, paint);
    if (!texture)
        return false;

    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    imageTargetTexture(GL_TEXTURE_2D, image);
    glBindTexture(GL_TEXTURE_2D, 0);
    bool complete = glGetError() == GL_NO_ERROR;
    if (complete) {
        Framebuffer framebuffer(name);
        complete = framebuffer.complete();
        if (complete) {
            // Write the first image row to the first row in DMA-BUF memory.
            OutputRenderContext flat;
            flat.outputId = context.outputId;
            flat.logicalViewport = base::Rect(base::Point(), size);
            flat.nativeTargetSize = size;
            flat.nativeContentRect = base::Rect(base::Point(), size);
            ScopedValue viewport(m_viewport);
            ScopedValue offset(m_offset);
            ScopedValue blend(m_blendMode);
            renderer.Renderer::setOutputContext(flat);
            m_viewport = size;
            m_offset = base::PointF();
            // The client reuses its buffers, so every pixel has to be written.
            m_blendMode = BlendMode::Copy;
            setGlViewport(0, 0, size.width(), size.height());
            glDisable(GL_SCISSOR_TEST);
            texture->inverted = !texture->inverted;
            renderer.drawTexture(texture.get(), base::Rect(base::Point(), size));
            glFlush();
        }
    }
    glDeleteTextures(1, &name);
    return complete;
}

ui::Bitmap GlRenderPass::renderToImage(Renderer &renderer, const base::Size &size,
                                       const std::function<void()> &paint)
{
    RendererState rendererState(renderer);
    if (size.isEmpty())
        return {};
    ScopedGlState state(*m_context, m_glViewport);
    const GLint limit = maxTextureSize();
    if (size.width() > limit || size.height() > limit)
        return {};
    ui::Bitmap image(size, ui::Bitmap::Format::Rgba8888Premultiplied);
    if (image.isNull())
        return {};
    auto texture = allocate(m_context, size, GL_NEAREST);
    GLint previous = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
    Framebuffer framebuffer(texture->name());
    if (!framebuffer.complete())
        return {};
    ScopedValue sources(m_sources);
    ScopedValue viewport(m_viewport);
    ScopedValue offset(m_offset);
    ScopedValue targetTexture(m_targetTexture);
    m_sources.push_back({static_cast<unsigned int>(previous), m_viewport, m_offset,
                         renderer.outputContext().transform, m_targetTexture});
    m_targetTexture = nullptr;
    auto context = renderer.outputContext();
    context.transform = 0;
    context.scale = 1;
    context.logicalViewport = base::Rect(base::Point(), size);
    context.nativeContentRect = base::Rect(base::Point(), size);
    renderer.Renderer::setOutputContext(context);
    m_viewport = size;
    m_offset = base::PointF();
    setGlViewport(0, 0, size.width(), size.height());
    glDisable(GL_SCISSOR_TEST);
    renderer.clear({0, 0, 0, 0});
    paint();
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, image.bits());
    if (glGetError() != GL_NO_ERROR)
        return {};
    return image.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
}

bool GlRenderPass::render(Renderer &renderer, std::unique_ptr<Texture> &texture,
                          const base::Rect &bounds, const std::function<void()> &paint,
                          const base::Rect &repaint)
{
    RendererState rendererState(renderer);
    if (bounds.isEmpty())
        return false;
    ScopedGlState state(*m_context, m_glViewport);
    // Device pixels from the viewport's origin, which may fall inside a pixel
    // at a fractional scale.
    const base::PointF origin = renderer.outputContext().logicalViewport.topLeft();
    const base::RectF deviceBounds((base::PointF(bounds.topLeft()) - origin) * renderer.rasterScale(),
                              base::SizeF(bounds.size()) * renderer.rasterScale());
    const base::Rect coverage = deviceBounds.toEnclosingRect();
    // Sized for the largest rounding of a fractional origin, so a moving window
    // keeps its texture; the spare row and column stay clear.
    const bool fractional = renderer.rasterScale() != std::floor(renderer.rasterScale());
    const base::Size allocation(int(std::ceil(bounds.width() * renderer.rasterScale())) + fractional,
                           int(std::ceil(bounds.height() * renderer.rasterScale())) + fractional);
    assert(allocation.width() >= coverage.width() && allocation.height() >= coverage.height());
    const GLint limit = maxTextureSize();
    if (allocation.width() > limit || allocation.height() > limit)
        return false;
    auto *target = dynamic_cast<GlTexture *>(texture.get());
    // Only a texture of this size still holds what lies outside `repaint`.
    base::Rect scissor;
    if (!target || target->size() != allocation) {
        texture = allocate(m_context, allocation, GL_LINEAR);
        target = static_cast<GlTexture *>(texture.get());
        target->inverted = true;
    } else if (!repaint.isEmpty()) {
        scissor = base::RectF((base::PointF(repaint.topLeft()) - origin) * renderer.rasterScale(),
                         base::SizeF(repaint.size()) * renderer.rasterScale())
                          .toEnclosingRect()
                          .translated(-coverage.topLeft())
                          .intersected(base::Rect(base::Point(), allocation));
    }
    if (target->mipmapped) {
        // The smaller levels would keep showing the previous contents.
        glBindTexture(GL_TEXTURE_2D, target->name());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        target->mipmapped = false;
    }
    target->contentPixels = deviceBounds.translated(-coverage.topLeft());
    GLint previous = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
    // One framebuffer object per nesting depth, kept between passes: a blur
    // inside a window's pass copies out of the window's framebuffer.
    const size_t depth = m_sources.size();
    while (m_framebuffers.size() <= depth) {
        GLuint name = 0;
        glGenFramebuffers(1, &name);
        m_framebuffers.push_back(name);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffers[depth]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target->name(), 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    ScopedValue sources(m_sources);
    ScopedValue viewport(m_viewport);
    ScopedValue offset(m_offset);
    ScopedValue targetTexture(m_targetTexture);
    m_sources.push_back({static_cast<unsigned int>(previous), m_viewport, m_offset,
                         renderer.outputContext().transform, m_targetTexture});
    m_targetTexture = target;
    auto context = renderer.outputContext();
    context.transform = 0;
    context.scale = renderer.rasterScale();
    renderer.Renderer::setOutputContext(context);
    m_viewport = allocation;
    m_offset = origin + base::PointF(coverage.topLeft()) / renderer.rasterScale();
    setGlViewport(0, 0, allocation.width(), allocation.height());
    if (scissor.isEmpty()) {
        glDisable(GL_SCISSOR_TEST);
    } else {
        // Rows are bottom-up in the texture.
        glEnable(GL_SCISSOR_TEST);
        glScissor(scissor.x(), allocation.height() - scissor.y() - scissor.height(),
                  scissor.width(), scissor.height());
    }
    // The scissor rounds out at a fractional scale; a pixel more keeps what reaches its edge.
    renderer.paintClip = scissor.isEmpty() ? bounds
                                           : bounds.intersected(repaint.adjusted(-1, -1, 1, 1));
    renderer.clear({0, 0, 0, 0});
    paint();
    return true;
}

void GlRenderPass::releaseResources()
{
    if (!m_framebuffers.empty())
        glDeleteFramebuffers(GLsizei(m_framebuffers.size()), m_framebuffers.data());
    m_framebuffers.clear();
}

int GlRenderPass::maxTextureSize()
{
    if (!m_maxTextureSize) {
        GLint limit = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
        m_maxTextureSize = limit;
    }
    return m_maxTextureSize;
}

void GlRenderPass::generateMipmaps(Texture *texture)
{
    auto *target = dynamic_cast<GlTexture *>(texture);
    if (!target || target->mipmapped || target->target() != GL_TEXTURE_2D)
        return;
    // GLES 2 only mipmaps power-of-two sizes.
    if (!m_context->glVersion().starts_with("OpenGL ES 3")
        && !m_context->supportsGl("GL_OES_texture_npot"))
        return;
    glBindTexture(GL_TEXTURE_2D, target->name());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    target->mipmapped = glGetError() == GL_NO_ERROR;
    if (!target->mipmapped)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void GlRenderPass::limitMipmapLevel(Texture *texture, int level)
{
    auto *target = dynamic_cast<GlTexture *>(texture);
    // GLES 2 has no LOD range.
    if (!target || !target->mipmapped || !m_context->glVersion().starts_with("OpenGL ES 3"))
        return;
    glBindTexture(GL_TEXTURE_2D, target->name());
    // 1000 is GL's initial GL_TEXTURE_MAX_LOD.
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, level < 0 ? 1000.0f : float(level));
    glBindTexture(GL_TEXTURE_2D, 0);
}

} // namespace cutefish::render
