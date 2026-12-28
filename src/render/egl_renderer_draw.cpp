// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_renderer.h"
#include "render/gl_damage_clip.h"

#include <GLES3/gl3.h>
// Extension declarations require the core GL types first.
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

#include "base/transform.h"

namespace cutefish::render {

template <typename Draw>
void EglRenderer::paintDamage(Draw &&draw, std::span<const float> vertices)
{
    if (!m_current || !m_repaint || m_renderingOffscreen || m_repaint->rectCount() <= 1) {
        draw();
        return;
    }
    // GLES has one scissor. Keep one scene traversal (all its stateful
    // backdrop/animation/presentation work), and submit each primitive once
    // for each intersecting, nonoverlapping physical rect. In particular a
    // translucent primitive cannot blend a shared pixel twice.
    const base::Rect viewport = m_repaintContext.nativeContentRect.isEmpty()
            ? base::Rect(base::Point(), m_current->size()) : m_repaintContext.nativeContentRect;
    paintDamageRects(*m_repaint, m_current->size().height(), draw,
                     primitiveBounds(vertices, viewport));
}

void EglRenderer::clear(const Color &color)
{
    glClearColor(color.r, color.g, color.b, color.a);
    paintDamage([] { glClear(GL_COLOR_BUFFER_BIT); });
}

void EglRenderer::quadFor(const base::RectF &rect, float *vertices) const
{
    quadFor({rect.topLeft(), rect.topRight(), rect.bottomLeft(), rect.bottomRight()}, vertices);
}

void EglRenderer::quadFor(const std::array<base::PointF, 4> &corners, float *vertices) const
{
    const bool quarterTurn = outputContext().transform == 1 || outputContext().transform == 3;
    const float width =
            (quarterTurn ? m_pass.viewport().height() : m_pass.viewport().width()) / rasterScale();
    const float height =
            (quarterTurn ? m_pass.viewport().width() : m_pass.viewport().height()) / rasterScale();
    if (width <= 0.0f || height <= 0.0f)
        return;

    const auto map = [&](const base::PointF &point) {
        base::PointF normalized(point.x() / width, point.y() / height);
        switch (outputContext().transform) {
        case 1:
            normalized = {normalized.y(), 1.0 - normalized.x()};
            break;
        case 2:
            normalized = {1.0 - normalized.x(), 1.0 - normalized.y()};
            break;
        case 3:
            normalized = {1.0 - normalized.y(), normalized.x()};
            break;
        default:
            break;
        }
        return base::PointF(normalized.x() * 2.0 - 1.0, 1.0 - normalized.y() * 2.0);
    };
    for (int index = 0; index < 4; ++index) {
        const base::PointF point = map(corners[index]);
        vertices[index * 2] = point.x();
        vertices[index * 2 + 1] = point.y();
    }
}

void EglRenderer::applyRoundedClip(const GlProgram &program)
{
    ClipUniforms::State state;
    state.count = int(m_roundedClips.size());
    // Without a clip or outline windowCoverage() never reads the viewport.
    // Still upload count/outline resets and the corner style used by glass.
    // An active clip always queries GL, including in externally set viewports.
    if (!m_roundedClips.empty() || m_outlineWidth > 0)
        glGetIntegerv(GL_VIEWPORT, state.viewport);
    state.transform = outputContext().transform;
    const auto device = [&](const RoundedShape &shape) {
        return base::RectF((shape.bounds.topLeft() - m_pass.offset()) * rasterScale(),
                      shape.bounds.size() * rasterScale());
    };
    const size_t count = std::min(m_roundedClips.size(), size_t(16));
    size_t emitted = 0;
    for (size_t i = 0; i < count; ++i) {
        const base::RectF rect = device(m_roundedClips[i]);
        if (m_roundedClips[i].excluded && (rect.width() <= 0 || rect.height() <= 0))
            continue;
        state.bounds[emitted * 4] = rect.x();
        state.bounds[emitted * 4 + 1] = rect.y();
        state.bounds[emitted * 4 + 2] = m_roundedClips[i].excluded ? -rect.width() : rect.width();
        state.bounds[emitted * 4 + 3] = rect.height();
        state.radii[emitted * 2] =
                m_roundedClips[i].radius * m_roundedClips[i].radiusScale.width() * rasterScale();
        state.radii[emitted * 2 + 1] =
                m_roundedClips[i].radius * m_roundedClips[i].radiusScale.height() * rasterScale();
        ++emitted;
    }
    state.count = int(m_roundedClips.size() > 16 ? m_roundedClips.size() : emitted);
    const base::RectF outline = device(m_outlineShape);
    state.outline[0] = outline.x();
    state.outline[1] = outline.y();
    state.outline[2] = outline.width();
    state.outline[3] = outline.height();
    state.outlineRadii[0] =
            m_outlineShape.radius * m_outlineShape.radiusScale.width() * rasterScale();
    state.outlineRadii[1] =
            m_outlineShape.radius * m_outlineShape.radiusScale.height() * rasterScale();
    state.outlineWidth = m_outlineWidth;
    state.continuous = continuousCorners() ? 1.0f : 0.0f;

    ClipUniforms &uniforms = clipUniforms(program);
    if (uniforms.uploaded && *uniforms.uploaded == state)
        return;
    const bool clipsChanged = !uniforms.uploaded
            || !std::equal(std::begin(state.bounds), std::end(state.bounds),
                           std::begin(uniforms.uploaded->bounds))
            || !std::equal(std::begin(state.radii), std::end(state.radii),
                           std::begin(uniforms.uploaded->radii));
    glUniform1i(uniforms.count, state.count);
    glUniform4f(uniforms.viewportRect, state.viewport[0], state.viewport[1], state.viewport[2],
                state.viewport[3]);
    glUniform1i(uniforms.outputTransform, int(state.transform));
    if (clipsChanged) {
        glUniform4fv(uniforms.clips, 16, state.bounds);
        glUniform2fv(uniforms.clipRadii, 16, state.radii);
    }
    glUniform4f(uniforms.outlineBounds, state.outline[0], state.outline[1], state.outline[2],
                state.outline[3]);
    glUniform2f(uniforms.outlineRadius, state.outlineRadii[0], state.outlineRadii[1]);
    glUniform1f(uniforms.outlineWidth, state.outlineWidth);
    glUniform1f(uniforms.continuousCorners, state.continuous);
    uniforms.uploaded = state;
}

void EglRenderer::drawRoundedOutline(const RoundedShape &shape, const Color &color, double widthPx)
{
    if (widthPx <= 0)
        return;
    m_outlineShape = shape;
    m_outlineWidth = widthPx;
    const double fringe = 0.5 / rasterScale();
    const base::RectF bounds = shape.bounds.adjusted(-fringe, -fringe, fringe, fringe);
    const double bandX =
            std::min(bounds.width() / 2,
                     std::max(shape.radius * shape.radiusScale.width(), widthPx / rasterScale())
                             + 2 * fringe);
    const double bandY =
            std::min(bounds.height() / 2,
                     std::max(shape.radius * shape.radiusScale.height(), widthPx / rasterScale())
                             + 2 * fringe);
    // One draw with disjoint strips avoids shading the transparent window interior.
    fillColorRects(
            {{bounds.x(), bounds.y(), bounds.width(), bandY},
             {bounds.x(), bounds.bottom() - bandY, bounds.width(), bandY},
             {bounds.x(), bounds.y() + bandY, bandX, bounds.height() - 2 * bandY},
             {bounds.right() - bandX, bounds.y() + bandY, bandX, bounds.height() - 2 * bandY}},
            color);
    m_outlineWidth = 0;
}

void EglRenderer::fillRect(const base::Rect &rect, const Color &color)
{
    fillRectF(rect, color);
}

void EglRenderer::fillRectF(const base::RectF &rect, const Color &color)
{
    fillColorRects({rect}, color);
}

void EglRenderer::fillColorRects(std::initializer_list<base::RectF> rects, const Color &color)
{
    if (!m_current)
        return;
    assert(rects.size() <= 4);
    float vertices[48] = {};
    int count = 0;
    for (const auto &rect : rects) {
        if (rect.isEmpty())
            continue;
        float quad[8];
        quadFor(rect.translated(-m_pass.offset()), quad);
        for (int index : {0, 1, 2, 2, 1, 3}) {
            vertices[count++] = quad[index * 2];
            vertices[count++] = quad[index * 2 + 1];
        }
    }
    if (!count)
        return;

    glUseProgram(m_colorProgram);
    applyRoundedClip(m_colorProgram);
    glUniform4f(m_colorUniform, color.r * color.a, color.g * color.a, color.b * color.a, color.a);
    glVertexAttribPointer(GlProgram::kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(GlProgram::kPositionAttribute);

    if (color.a < 1.0f || !m_roundedClips.empty() || m_outlineWidth > 0) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    paintDamage([&] { glDrawArrays(GL_TRIANGLES, 0, count / 2); },
                {vertices, size_t(count)});

    glDisable(GL_BLEND);
    glDisableVertexAttribArray(GlProgram::kPositionAttribute);
}

void EglRenderer::drawTexture(Texture *texture, const base::Rect &target, float alpha)
{
    drawTextureF(texture, target, alpha);
}

void EglRenderer::drawTextureF(Texture *texture, const base::RectF &target, float alpha)
{
    drawTextureTransformed(texture, target, base::AffineTransform(), alpha);
}

void EglRenderer::drawCrossFade(Texture *from, const base::RectF &fromTarget, Texture *to,
                                const base::RectF &toTarget, float blend, float alpha)
{
    auto *fromGl = dynamic_cast<GlTexture *>(from);
    auto *toGl = dynamic_cast<GlTexture *>(to);
    if (!m_current || !m_crossFadeProgram || !fromGl || !toGl || fromTarget.isEmpty()
        || toTarget.isEmpty() || fromGl->target() != GL_TEXTURE_2D
        || toGl->target() != GL_TEXTURE_2D) {
        Renderer::drawCrossFade(from, fromTarget, to, toTarget, blend, alpha);
        return;
    }
    const base::RectF bounds = fromTarget.united(toTarget);
    if (bounds.isEmpty())
        return;

    const auto layerParams = [&](const GlTexture &tex, const base::RectF &target,
                                 float transform[4], float uvBounds[4]) {
        float cx = 0;
        float cy = 0;
        float cw = 1;
        float ch = 1;
        if (!tex.contentPixels.isEmpty()) {
            cx = float(tex.contentPixels.x() / tex.size().width());
            cy = float(tex.contentPixels.y() / tex.size().height());
            cw = float(tex.contentPixels.width() / tex.size().width());
            ch = float(tex.contentPixels.height() / tex.size().height());
        }
        const float sx = float(bounds.width() / target.width()) * cw;
        const float ox = float((bounds.x() - target.x()) / target.width()) * cw + cx;
        const float sy = float(bounds.height() / target.height()) * ch;
        const float oy = float((bounds.y() - target.y()) / target.height()) * ch + cy;
        transform[0] = sx;
        transform[2] = ox;
        uvBounds[0] = cx;
        uvBounds[2] = cx + cw;
        if (tex.inverted) {
            transform[1] = -sy;
            transform[3] = 1.0f - oy;
            uvBounds[1] = 1.0f - (cy + ch);
            uvBounds[3] = 1.0f - cy;
        } else {
            transform[1] = sy;
            transform[3] = oy;
            uvBounds[1] = cy;
            uvBounds[3] = cy + ch;
        }
    };

    float fromTransform[4];
    float fromBounds[4];
    float toTransform[4];
    float toBounds[4];
    layerParams(*fromGl, fromTarget, fromTransform, fromBounds);
    layerParams(*toGl, toTarget, toTransform, toBounds);

    float vertices[8];
    quadFor(bounds.translated(-m_pass.offset()), vertices);
    static constexpr float kTexCoords[8] = {0, 0, 1, 0, 0, 1, 1, 1};

    glUseProgram(m_crossFadeProgram);
    applyRoundedClip(m_crossFadeProgram);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, fromGl->name());
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, toGl->name());

    glUniform4fv(m_crossFadeUniforms.fromTransform, 1, fromTransform);
    glUniform4fv(m_crossFadeUniforms.toTransform, 1, toTransform);
    glUniform4fv(m_crossFadeUniforms.fromBounds, 1, fromBounds);
    glUniform4fv(m_crossFadeUniforms.toBounds, 1, toBounds);
    const float fromSwizzle = pixelFormatIsBgr(fromGl->format()) ? 1.0f : 0.0f;
    const float fromHasAlpha =
            pixelFormatHasAlpha(fromGl->format()) && !fromGl->contentOpaque ? 1.0f : 0.0f;
    const float toSwizzle = pixelFormatIsBgr(toGl->format()) ? 1.0f : 0.0f;
    const float toHasAlpha =
            pixelFormatHasAlpha(toGl->format()) && !toGl->contentOpaque ? 1.0f : 0.0f;
    glUniform4f(m_crossFadeUniforms.flags, fromSwizzle, fromHasAlpha, toSwizzle, toHasAlpha);
    glUniform1f(m_crossFadeUniforms.blend, std::clamp(blend, 0.0f, 1.0f));
    glUniform1f(m_crossFadeUniforms.alpha, alpha);

    const GLuint positionAttr = GlProgram::kPositionAttribute;
    const GLuint coordAttr = GlProgram::kTexCoordAttribute;
    glVertexAttribPointer(positionAttr, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(positionAttr);
    glVertexAttribPointer(coordAttr, 2, GL_FLOAT, GL_FALSE, 0, kTexCoords);
    glEnableVertexAttribArray(coordAttr);

    if (m_pass.blendMode() == GlRenderPass::BlendMode::Copy) {
        glDisable(GL_BLEND);
    } else {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    paintDamage([] { glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); }, vertices);

    glDisable(GL_BLEND);
    glDisableVertexAttribArray(positionAttr);
    glDisableVertexAttribArray(coordAttr);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void EglRenderer::drawTextureTransformed(Texture *texture, const base::RectF &target,
                                         const base::AffineTransform &transform, float alpha)
{
    base::AffineTransform mapping;
    if (auto *gl = dynamic_cast<GlTexture *>(texture); gl && !gl->contentPixels.isEmpty()) {
        mapping.translate(gl->contentPixels.x() / gl->size().width(),
                          gl->contentPixels.y() / gl->size().height());
        mapping.scale(gl->contentPixels.width() / gl->size().width(),
                      gl->contentPixels.height() / gl->size().height());
    }
    drawTextureMappedF(texture, target, alpha, mapping, transform);
}

void EglRenderer::drawTextureMapped(Texture *texture, const base::Rect &target, float alpha,
                                    const base::AffineTransform &mapping)
{
    base::RectF aligned;
    base::AffineTransform texelMapping;
    alignTextureDraw(texture, target, mapping, aligned, texelMapping);
    drawTextureMappedF(texture, aligned, alpha, texelMapping);
}

bool EglRenderer::drawCoveredTexture(Texture *texture, Texture *covering,
                                     const base::Rect &target, float alpha,
                                     const base::AffineTransform &mapping)
{
    auto *glTexture = dynamic_cast<GlTexture *>(texture);
    auto *coverTexture = dynamic_cast<GlTexture *>(covering);
    if (!m_current || !glTexture || !coverTexture || m_outlineWidth > 0
        || m_roundedClips.size() > 16 || rasterScale() <= 0
        || outputContext().transform != 0 || overwriteOpaque
        || (pixelFormatHasAlpha(coverTexture->format()) && !coverTexture->contentOpaque)
        || (coverTexture->target() == GL_TEXTURE_EXTERNAL_OES && !m_externalProgram))
        return false;

    // Equal logical bounds can have different buffer sizes and raster
    // alignment. Only omit pixels guaranteed covered by the actual child draw.
    base::RectF outer, cover;
    base::AffineTransform uv, coverUv;
    alignTextureDraw(texture, target, mapping, outer, uv);
    alignTextureDraw(covering, target, {}, cover, coverUv);
    if (outer.isEmpty() || cover.isEmpty())
        return false;
    auto hole = pixelsInside(target).intersected(pixelsInside(cover));
    if (m_roundedClips.empty())
        return hole == outer && hole == pixelsAround(target);

    // Both layers contribute at antialiased edges. Keep the corners and
    // two extra device pixels for filtering and alignment.
    for (const auto &clip : m_roundedClips) {
        if (clip.excluded)
            return false;
        const double x = cornerExtent(clip.radius * clip.radiusScale.width(),
                                      clip.bounds.width() / 2) + 2 / rasterScale();
        const double y = cornerExtent(clip.radius * clip.radiusScale.height(),
                                      clip.bounds.height() / 2) + 2 / rasterScale();
        if (clip.bounds.width() <= 2 * x || clip.bounds.height() <= 2 * y)
            return false;
        hole = hole.intersected(clip.bounds.adjusted(x, y, -x, -y));
    }
    if (hole.isEmpty())
        return false;

    // Align once so adjacent strips agree on both texels and shared edges.
    const auto inside = pixelsInside(hole).intersected(outer);
    if (inside.isEmpty())
        return false;
    TextureQuad quads[4];
    size_t count = 0;
    const auto strip = [&](double l, double t, double r, double b) {
        if (l >= r || t >= b)
            return;
        const base::AffineTransform part((r - l) / outer.width(), 0, 0,
                                         (b - t) / outer.height(),
                                         (l - outer.left()) / outer.width(),
                                         (t - outer.top()) / outer.height());
        textureQuad(*glTexture, base::RectF::fromEdges(l, t, r, b), part * uv, {},
                    quads[count++]);
    };
    strip(outer.left(), outer.top(), outer.right(), inside.top());
    strip(outer.left(), inside.bottom(), outer.right(), outer.bottom());
    strip(outer.left(), inside.top(), inside.left(), inside.bottom());
    strip(inside.right(), inside.top(), outer.right(), inside.bottom());
    drawTextureQuads(glTexture, quads, count, alpha);
    return true;
}

void EglRenderer::drawTextureMappedRects(Texture *texture, std::span<const MappedRect> rects,
                                         float alpha)
{
    auto *glTexture = dynamic_cast<GlTexture *>(texture);
    if (!m_current || !glTexture)
        return;
    constexpr size_t kBatch = 16;
    TextureQuad quads[kBatch];
    size_t count = 0;
    for (const MappedRect &rect : rects) {
        base::RectF aligned;
        base::AffineTransform texelMapping;
        alignTextureDraw(texture, rect.target, rect.mapping, aligned, texelMapping);
        if (aligned.isEmpty())
            continue;
        textureQuad(*glTexture, aligned, texelMapping, base::AffineTransform(), quads[count++]);
        if (count == kBatch) {
            drawTextureQuads(glTexture, quads, count, alpha);
            count = 0;
        }
    }
    if (count)
        drawTextureQuads(glTexture, quads, count, alpha);
}

void EglRenderer::drawTextureGrid(Texture *texture, const std::vector<base::PointF> &points,
                                  int columns, int rows, float alpha)
{
    auto *glTexture = dynamic_cast<GlTexture *>(texture);
    const size_t count = size_t(columns + 1) * size_t(rows + 1);
    if (!m_current || !glTexture || columns < 1 || rows < 1 || points.size() != count)
        return;
    if (count > std::numeric_limits<uint16_t>::max()) {
        Renderer::drawTextureGrid(texture, points, columns, rows, alpha);
        return;
    }
    // The texture's content, as drawTextureTransformed() maps it.
    base::AffineTransform mapping;
    if (!glTexture->contentPixels.isEmpty()) {
        mapping.translate(glTexture->contentPixels.x() / glTexture->size().width(),
                          glTexture->contentPixels.y() / glTexture->size().height());
        mapping.scale(glTexture->contentPixels.width() / glTexture->size().width(),
                      glTexture->contentPixels.height() / glTexture->size().height());
    }

    m_gridVertices.resize(count * 2);
    for (size_t i = 0; i < count; i += 4) {
        std::array<base::PointF, 4> corners;
        for (size_t j = 0; j < 4; ++j)
            corners[j] = points[std::min(i + j, count - 1)] - m_pass.offset();
        float mapped[8];
        quadFor(corners, mapped);
        std::copy_n(mapped, std::min<size_t>(8, (count - i) * 2), m_gridVertices.begin() + ptrdiff_t(i * 2));
    }
    m_gridTexCoords.resize(count * 2);
    for (int row = 0; row <= rows; ++row) {
        for (int column = 0; column <= columns; ++column) {
            const base::PointF uv = mapping.map(base::PointF(double(column) / columns, double(row) / rows));
            const size_t i = size_t(row) * size_t(columns + 1) + size_t(column);
            m_gridTexCoords[i * 2] = float(uv.x());
            m_gridTexCoords[i * 2 + 1] = float(glTexture->inverted ? 1 - uv.y() : uv.y());
        }
    }
    if (m_gridIndexColumns != columns || m_gridIndexRows != rows) {
        m_gridIndexColumns = columns;
        m_gridIndexRows = rows;
        m_gridIndices.clear();
        m_gridIndices.reserve(size_t(columns) * size_t(rows) * 6);
        for (int row = 0; row < rows; ++row) {
            for (int column = 0; column < columns; ++column) {
                const auto at = [&](int c, int r) { return uint16_t(r * (columns + 1) + c); };
                // The two triangles drawTextureQuads() makes of a quad.
                for (const uint16_t index : {at(column, row), at(column + 1, row), at(column, row + 1),
                                             at(column, row + 1), at(column + 1, row), at(column + 1, row + 1)})
                    m_gridIndices.push_back(index);
            }
        }
    }
    drawTextureTriangles(glTexture, m_gridVertices, m_gridTexCoords.data(), m_gridIndices.data(),
                         int(m_gridIndices.size()), alpha);
}

void EglRenderer::alignTextureDraw(const Texture *texture, const base::RectF &target,
                                   const base::AffineTransform &mapping, base::RectF &aligned,
                                   base::AffineTransform &texelMapping) const
{
    aligned = target;
    texelMapping = mapping;
    if (texture && rasterScale() > 0) {
        const base::Size pixels = texture->size();
        const auto sourcePoint = [&](const base::PointF &point) {
            const base::PointF uv = mapping.map(point);
            return base::PointF(uv.x() * pixels.width(), uv.y() * pixels.height());
        };
        const base::PointF source = sourcePoint({0, 0});
        const base::PointF horizontal = sourcePoint({1, 0}) - source;
        const base::PointF vertical = sourcePoint({0, 1}) - source;
        const base::SizeF sourceSize(std::hypot(horizontal.x(), horizontal.y()),
                                std::hypot(vertical.x(), vertical.y()));
        const base::Size deviceSize(base::roundToInt(target.width() * rasterScale()),
                               base::roundToInt(target.height() * rasterScale()));
        const auto equalPixel = [](double a, double b) {
            return std::abs(a - b) < 0.001;
        };
        // A device-pixel size need not be whole logical units, so the last row
        // or column is repeated or left out.
        const auto nearPixel = [&](double a, double b) {
            return equalPixel(a, std::round(a)) && std::abs(a - b) < 1.001;
        };
        if (nearPixel(sourceSize.width(), deviceSize.width())
            && nearPixel(sourceSize.height(), deviceSize.height())
            && equalPixel(source.x(), std::round(source.x()))
            && equalPixel(source.y(), std::round(source.y()))) {
            if (!equalPixel(sourceSize.width(), deviceSize.width())
                || !equalPixel(sourceSize.height(), deviceSize.height()))
                texelMapping = base::AffineTransform::fromScale(deviceSize.width() / sourceSize.width(),
                                                     deviceSize.height() / sourceSize.height())
                        * mapping;
            // Keeps native-density texels on physical pixels.
            aligned = base::RectF(pixelAligned(target.topLeft()), base::SizeF(deviceSize) / rasterScale());
            return;
        }
        // Covers every physical pixel its edges touch, so adjacent surfaces
        // leave no partly covered row between them.
        if (mapping.m12() == 0 && mapping.m21() == 0 && target.width() > 0 && target.height() > 0) {
            const base::RectF outer = pixelsAround(target);
            const auto toTarget = base::AffineTransform(outer.width() / target.width(), 0, 0,
                                                        outer.height() / target.height(),
                                                        (outer.x() - target.x()) / target.width(),
                                                        (outer.y() - target.y()) / target.height());
            texelMapping = toTarget * mapping;
            aligned = outer;
        }
    }
}

void EglRenderer::textureQuad(const GlTexture &texture, const base::RectF &target,
                              const base::AffineTransform &mapping, const base::AffineTransform &geometry,
                              TextureQuad &quad) const
{
    const auto corner = [&](const base::PointF &point) {
        return geometry.map(point) - m_pass.offset();
    };
    quadFor({corner(target.topLeft()), corner(target.topRight()), corner(target.bottomLeft()),
             corner(target.bottomRight())},
            quad.vertices);
    // Matches the vertex order in quadFor(); the image origin is top left.
    for (int i = 0; i < 4; ++i) {
        const base::PointF uv = mapping.map(base::PointF(i % 2, i / 2));
        quad.texCoords[2 * i] = uv.x();
        quad.texCoords[2 * i + 1] = texture.inverted ? 1 - uv.y() : uv.y();
    }
}

void EglRenderer::drawTextureMappedF(Texture *texture, const base::RectF &target, float alpha,
                                     const base::AffineTransform &mapping, const base::AffineTransform &geometry)
{
    auto *glTexture = dynamic_cast<GlTexture *>(texture);
    if (!m_current || !glTexture || target.isEmpty())
        return;
    TextureQuad quad;
    textureQuad(*glTexture, target, mapping, geometry, quad);
    drawTextureQuads(glTexture, &quad, 1, alpha);
}

void EglRenderer::drawTextureQuads(GlTexture *glTexture, const TextureQuad *quads, size_t count,
                                   float alpha)
{
    if (!count)
        return;
    // Each quad as two triangles, the same two a strip of its corners makes.
    float vertices[16 * 12];
    float texCoords[16 * 12];
    int filled = 0;
    for (size_t q = 0; q < count; ++q) {
        for (int index : {0, 1, 2, 2, 1, 3}) {
            vertices[filled] = quads[q].vertices[index * 2];
            texCoords[filled++] = quads[q].texCoords[index * 2];
            vertices[filled] = quads[q].vertices[index * 2 + 1];
            texCoords[filled++] = quads[q].texCoords[index * 2 + 1];
        }
    }
    drawTextureTriangles(glTexture, {vertices, size_t(filled)}, texCoords, nullptr, filled / 2, alpha);
}

void EglRenderer::drawTextureTriangles(GlTexture *glTexture, std::span<const float> vertices, const float *texCoords,
                                       const uint16_t *indices, int count, float alpha)
{
    const bool external = glTexture->target() == GL_TEXTURE_EXTERNAL_OES;
    if (external && !m_externalProgram)
        return;

    const GlProgram &program = external ? m_externalProgram : m_textureProgram;
    TextureUniforms &uniforms = external ? m_externalUniforms : m_textureUniforms;
    glUseProgram(program);
    applyRoundedClip(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(glTexture->target(), glTexture->name());
    const bool hasAlpha = pixelFormatHasAlpha(glTexture->format()) && !glTexture->contentOpaque;
    // An XRGB buffer drawn whole shades to alpha 1; blending it only costs a read.
    const bool opaque = !hasAlpha && (alpha >= 1 || overwriteOpaque)
            && m_roundedClips.empty() && m_outlineWidth <= 0;
    // Scaled in the blend stage with alpha kept at 1: a blur reading alpha
    // below 1 lets the sharp backdrop through.
    const bool darkened =
            opaque && alpha < 1 && m_pass.blendMode() != GlRenderPass::BlendMode::Copy;
    const float shaderAlpha = darkened ? 1.0f : alpha;
    if (shaderAlpha != uniforms.lastAlpha) {
        glUniform1f(uniforms.alpha, shaderAlpha);
        uniforms.lastAlpha = shaderAlpha;
    }
    const float swizzle = !external && pixelFormatIsBgr(glTexture->format()) ? 1.0f : 0.0f;
    if (!external && swizzle != uniforms.lastSwizzle) {
        glUniform1f(uniforms.swizzle, swizzle);
        uniforms.lastSwizzle = swizzle;
    }
    if (float(hasAlpha) != uniforms.lastHasAlpha) {
        glUniform1f(uniforms.hasAlpha, hasAlpha ? 1.0f : 0.0f);
        uniforms.lastHasAlpha = float(hasAlpha);
    }

    const GLuint positionAttr = GlProgram::kPositionAttribute;
    const GLuint coordAttr = GlProgram::kTexCoordAttribute;
    glVertexAttribPointer(positionAttr, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
    glEnableVertexAttribArray(positionAttr);
    glVertexAttribPointer(coordAttr, 2, GL_FLOAT, GL_FALSE, 0, texCoords);
    glEnableVertexAttribArray(coordAttr);

    if (darkened) {
        glEnable(GL_BLEND);
        glBlendColor(alpha, alpha, alpha, 1);
        glBlendFuncSeparate(GL_CONSTANT_COLOR, GL_ZERO, GL_ONE, GL_ZERO);
    } else if (m_pass.blendMode() == GlRenderPass::BlendMode::Copy || opaque) {
        glDisable(GL_BLEND);
    } else {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    paintDamage([&] {
        if (indices)
            glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, indices);
        else
            glDrawArrays(GL_TRIANGLES, 0, count);
    }, vertices);

    glDisable(GL_BLEND);
    glDisableVertexAttribArray(positionAttr);
    glDisableVertexAttribArray(coordAttr);
    glBindTexture(glTexture->target(), 0);
}

bool EglRenderer::keepsBackdrop(uint64_t scope, uint64_t owner) const
{
    return m_backdrop && m_backdrop->keeps(scope, owner);
}

std::optional<base::Rect> EglRenderer::keptBackdropChange(uint64_t scope, uint64_t owner) const
{
    return m_backdrop ? m_backdrop->keptChange(scope, owner) : std::nullopt;
}

void EglRenderer::beginBackdropPass(uint64_t scope, const std::vector<KeptBackdrop> &kept)
{
    if (m_backdrop)
        m_backdrop->beginPass(scope, kept);
}

void EglRenderer::drawBackgroundBlur(const base::Rect &bounds, int radius, const base::Rect &clip,
                                     const GlassParams &glass, const ui::Path &shape,
                                     uint64_t owner)
{
    if (!m_current || !m_backdrop)
        return;
    const double scale = rasterScale();
    const auto coverage = [scale](const base::Rect &rect) {
        return base::RectF(base::PointF(rect.topLeft()) * scale, base::SizeF(rect.size()) * scale).toEnclosingRect();
    };
    ScopedValue clips(m_roundedClips);
    for (auto &shape : m_roundedClips) {
        shape.bounds = base::RectF(shape.bounds.topLeft() * scale, shape.bounds.size() * scale);
        shape.radius *= scale;
    }
    const auto sources = m_pass.backdropSources(scale, outputContext().transform);
    const base::PointF offset = m_pass.offset();
    // `clip` is the surface; its texture lands on physical pixels, so the body does too.
    const base::PointF snap = pixelAligned(clip.topLeft()) - base::PointF(clip.topLeft());

    struct RestoreGeometry {
        EglRenderer &renderer;
        GlRenderPass &pass;
        base::PointF offset;
        double scale;

        ~RestoreGeometry()
        {
            pass.setGeometry(pass.viewport(), offset);
            renderer.setRasterScale(scale);
        }
    } restore {*this, m_pass, offset, scale};

    m_pass.setGeometry(m_pass.viewport(), offset * scale);
    setRasterScale(1);
    m_backdrop->draw(
            *this, base::RectF((bounds.topLeft() + snap) * scale, base::SizeF(bounds.size()) * scale),
            base::roundToInt(radius * scale), coverage(clip), glass, scale, shape.translated(snap.x(), snap.y()),
            sources, m_roundedClips,
            [this](const base::RectF &rect, float *vertices) {
                quadFor(rect.translated(-m_pass.offset()), vertices);
            },
            [this](const GlProgram &program) {
                applyRoundedClip(program);
            },
            backdropScope, owner, {},
            !m_renderingOffscreen && m_repaint && m_repaint->rectCount() > 1 ? &*m_repaint : nullptr,
            m_current->size().height());
}

void EglRenderer::drawBackgroundBlurItems(const base::Rect &bounds, const std::vector<BackdropItem> &items,
                                          const base::Rect &clip, const GlassParams &glass, uint64_t owner)
{
    if (!m_current || !m_backdrop || items.empty() || bounds.isEmpty())
        return;
    const double scale = rasterScale();
    const auto coverage = [scale](const base::Rect &rect) {
        return base::RectF(base::PointF(rect.topLeft()) * scale, base::SizeF(rect.size()) * scale).toEnclosingRect();
    };
    ScopedValue clips(m_roundedClips);
    for (auto &shape : m_roundedClips) {
        shape.bounds = base::RectF(shape.bounds.topLeft() * scale, shape.bounds.size() * scale);
        shape.radius *= scale;
    }
    const auto sources = m_pass.backdropSources(scale, outputContext().transform);
    const base::PointF offset = m_pass.offset();
    const base::PointF snap = pixelAligned(clip.topLeft()) - base::PointF(clip.topLeft());

    std::vector<BackdropItem> deviceItems;
    deviceItems.reserve(items.size());
    for (const BackdropItem &item : items) {
        BackdropItem scaled;
        scaled.rect = base::RectF((item.rect.topLeft() + snap) * scale, item.rect.size() * scale);
        scaled.radius = item.radius * scale;
        scaled.opacity = item.opacity;
        scaled.circular = item.circular;
        scaled.glass = item.glass;
        if (!item.clip.isEmpty())
            scaled.clip = base::RectF((item.clip.topLeft() + snap) * scale, item.clip.size() * scale);
        deviceItems.push_back(scaled);
    }

    struct RestoreGeometry {
        EglRenderer &renderer;
        GlRenderPass &pass;
        base::PointF offset;
        double scale;

        ~RestoreGeometry()
        {
            pass.setGeometry(pass.viewport(), offset);
            renderer.setRasterScale(scale);
        }
    } restore {*this, m_pass, offset, scale};

    m_pass.setGeometry(m_pass.viewport(), offset * scale);
    setRasterScale(1);
    m_backdrop->draw(
            *this, base::RectF((bounds.topLeft() + snap) * scale, base::SizeF(bounds.size()) * scale), 0,
            coverage(clip), glass, scale, {}, sources, m_roundedClips,
            [this](const base::RectF &rect, float *vertices) {
                quadFor(rect.translated(-m_pass.offset()), vertices);
            },
            [this](const GlProgram &program) {
                applyRoundedClip(program);
            },
            backdropScope, owner, deviceItems,
            !m_renderingOffscreen && m_repaint && m_repaint->rectCount() > 1 ? &*m_repaint : nullptr,
            m_current->size().height());
}

} // namespace cutefish::render
