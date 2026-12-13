// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/backdrop_filter.h"

#include <algorithm>
#include <cmath>

#include "render/damage.h"
#include "render/gaussian_kernel.h"
#include "render/shape_mask.h"
#include "render_shaders.h"
#include <cassert>
#include "base/geometry.h"
#include "base/transform.h"
#include "ui/geometry_conversions.h"

namespace cutefish::render {

bool BackdropFilter::initialize(const char *fragmentOverride)
{
    GlProgram blur =
            GlProgram::create(shaders::texture_vertex_shader,
                              (fragmentOverride ? std::string(fragmentOverride)
                                                : fragmentPrecisionDefines() + shaders::blur_fragment_shader)
                                      .c_str());
    GlProgram mask = GlProgram::create(
            shaders::texture_vertex_shader,
            (fragmentOverride ? std::string(fragmentOverride)
                              : clippedFragment(shaders::blur_mask_fragment_shader))
                    .c_str());
    GlProgram glass =
            GlProgram::create(shaders::texture_vertex_shader,
                              (fragmentOverride ? std::string(fragmentOverride)
                                                : clippedFragment(shaders::glass_fragment_shader))
                                      .c_str());
    if (!blur || !mask || !glass)
        return false;
    m_blurProgram = std::move(blur);
    m_blurMaskProgram = std::move(mask);
    m_glassProgram = std::move(glass);
    // The samplers all read unit 0 (uShape, where used, is bound to unit 1
    // explicitly); written once here so a draw need not.
    glUseProgram(m_blurProgram);
    glUniform1i(m_blurProgram.uniform("uTexture"), 0);
    glUseProgram(m_blurMaskProgram);
    glUniform1i(m_blurMaskProgram.uniform("uTexture"), 0);
    glUseProgram(m_glassProgram);
    glUniform1i(m_glassProgram.uniform("uTexture"), 0);
    return true;
}

void BackdropFilter::resetTextures()
{
    m_opaque.clear();
    m_scratch.clear();
    m_masks.clear();
    m_kept.clear();
    m_mayHoldUnshown = false;
}

void BackdropFilter::frameEnded()
{
    m_profile.frameEnded();
    ++m_frame;
    const auto stale = [this](const auto &entry) {
        return m_frame - entry.used > kUnusedFrames;
    };
    m_scratch.remove_if(stale);
    m_masks.remove_if(stale);
    if (m_kept.remove_if(stale))
        m_mayHoldUnshown = true;
}

void BackdropFilter::releaseUnshown()
{
    const auto unshown = [this](const auto &entry) {
        return isUnshown(entry.users);
    };
    // A shown surface also leaves the sets of sizes it no longer has, such as
    // each frame of a resize.
    m_scratch.remove_if([&](const Scratch &entry) {
        return unshown(entry) || !fitsKept(entry);
    });
    m_masks.remove_if(unshown);
    m_mayHoldUnshown = false;
}

bool BackdropFilter::fitsKept(const Scratch &scratch) const
{
    if (scratch.users.anonymous)
        return true;
    return std::any_of(m_kept.begin(), m_kept.end(), [&](const Kept &entry) {
        return entry.allocated == scratch.size
                && (scratch.coverage.isEmpty() || scratch.coverage == entry.coverage.size())
                && std::find(scratch.users.users.begin(), scratch.users.users.end(),
                             User {entry.scope, entry.owner})
                != scratch.users.users.end();
    });
}

bool BackdropFilter::hasKept(const User &user) const
{
    return std::any_of(m_kept.begin(), m_kept.end(), [&](const Kept &entry) {
        return entry.scope == user.scope && entry.owner == user.owner;
    });
}

void BackdropFilter::addUser(Users &users, const User &user) const
{
    if (users.anonymous)
        return;
    if (!user.scope || !user.owner) {
        users.anonymous = true;
        users.users.clear();
        return;
    }
    std::erase_if(users.users, [&](const User &other) {
        return other != user && !hasKept(other);
    });
    if (std::find(users.users.begin(), users.users.end(), user) == users.users.end())
        users.users.push_back(user);
}

bool BackdropFilter::isUnshown(const Users &users) const
{
    return !users.anonymous && std::none_of(users.users.begin(), users.users.end(), [this](const User &user) {
        return hasKept(user);
    });
}

bool BackdropFilter::keeps(uint64_t scope, uint64_t owner) const
{
    return std::any_of(m_kept.begin(), m_kept.end(), [&](const Kept &entry) {
        return entry.scope == scope && entry.owner == owner && entry.result
                && entry.changed.isEmpty();
    });
}

std::optional<base::Rect> BackdropFilter::keptChange(uint64_t scope, uint64_t owner) const
{
    for (const Kept &entry : m_kept) {
        if (entry.scope == scope && entry.owner == owner && entry.result && !entry.drawn
            && !entry.coverage.isEmpty())
            return entry.changed;
    }
    return std::nullopt;
}

void BackdropFilter::beginPass(uint64_t scope, const std::vector<KeptBackdrop> &kept)
{
    const auto find = [&](uint64_t owner) {
        return std::find_if(kept.begin(), kept.end(), [&](const KeptBackdrop &backdrop) {
            return backdrop.owner == owner;
        });
    };
    // A result whose redo the last pass never drew is out of date.
    if (m_kept.remove_if([&](const Kept &entry) {
            return entry.scope == scope && (find(entry.owner) == kept.end() || !entry.changed.isEmpty());
        }))
        m_mayHoldUnshown = true;
    for (Kept &entry : m_kept) {
        if (entry.scope != scope)
            continue;
        const KeptBackdrop &backdrop = *find(entry.owner);
        // Stale, as a growing blur is, it is made again in the textures it
        // has rather than new ones.
        if (backdrop.stale) {
            entry.coverage = base::Rect();
            entry.frost.size = base::Size();
        }
        entry.changed = backdrop.changed;
        entry.drawn = false;
        entry.used = m_frame;
    }
}

BackdropFilter::Scratch &BackdropFilter::scratch(const User &user, const base::Size &coverage,
                                                 const base::Size &size, bool exact)
{
    auto found = std::find_if(m_scratch.begin(), m_scratch.end(), [&](const Scratch &entry) {
        return entry.coverage == coverage && entry.size == size;
    });
    // A plain blur takes the smallest set it fits in, so overview windows share
    // a few sets.
    if (coverage.isEmpty() && !exact) {
        for (auto entry = m_scratch.begin(); entry != m_scratch.end(); ++entry) {
            if (!entry->coverage.isEmpty() || entry->size.width() < size.width()
                || entry->size.height() < size.height())
                continue;
            if (found == m_scratch.end()
                || entry->size.width() * entry->size.height()
                        < found->size.width() * found->size.height())
                found = entry;
        }
    }
    if (found == m_scratch.end()) {
        if (m_scratch.size() == kCachedSizes)
            m_scratch.pop_back();
        m_scratch.push_front({coverage, size});
        // A size the user's kept blur does not have yet leaves the old set behind.
        if (std::any_of(m_kept.begin(), m_kept.end(), [&](const Kept &entry) {
                return entry.scope == user.scope && entry.owner == user.owner && !entry.allocated.isEmpty();
            }))
            m_mayHoldUnshown = true;
    } else {
        m_scratch.splice(m_scratch.begin(), m_scratch, found);
    }
    m_scratch.front().used = m_frame;
    addUser(m_scratch.front().users, user);
    return m_scratch.front();
}

Texture *BackdropFilter::mask(Renderer &renderer, const User &user, const ui::Path &shape,
                              const ShapeRaster &raster)
{
    auto found = std::find_if(m_masks.begin(), m_masks.end(), [&](const Mask &entry) {
        return entry.raster == raster && entry.shape == shape;
    });
    if (found == m_masks.end()) {
        const ui::Bitmap image = rasterizeShape(shape, raster);
        auto texture = labelled(renderer.createTexture(image.size(), image.constBits(), int(image.stride()),
                                                       PixelFormat::Rgba8888),
                                "glass mask");
        if (!texture)
            return nullptr;
        if (m_masks.size() == kCachedSizes)
            m_masks.pop_back();
        m_masks.push_front({shape, raster, 0, std::move(texture)});
    } else {
        m_masks.splice(m_masks.begin(), m_masks, found);
    }
    m_masks.front().used = m_frame;
    addUser(m_masks.front().users, user);
    return m_masks.front().texture.get();
}

void BackdropFilter::applyGlassMaterial(const GlProgram &program, const GlassParams &glass,
                                        const base::Size &coverage, double scale)
{
    const auto uniform = [&program](const char *name) {
        return program.uniform(name);
    };
    glUniform2f(uniform("uCoverage"), coverage.width(), coverage.height());
    glUniform1f(uniform("uBevel"), std::max(glass.bevel, 0.0f) * scale);
    glUniform1f(uniform("uDepth"), std::max(glass.depth, 0.0f) * scale);
    glUniform1f(uniform("uEta"), 1.0f / std::max(glass.ior, 1.001f));
    glUniform1f(uniform("uProfile"), std::max(glass.profile, 1.01f));
    glUniform1f(uniform("uDisplacement"), glass.displacement * scale);
    glUniform1f(uniform("uChroma"), std::clamp(glass.chroma, 0.0f, 1.0f));
    // Frames running long: one ray and no colour fringe, as the halo is dropped.
    glUniform1f(uniform("uLite"), effectsLite() ? 1.0f : 0.0f);
    // Surface-local y grows downwards; the z term places the light above the
    // glass.
    const float angle = float(glass.lightAngle * M_PI / 180.0);
    const float light[3] = {std::cos(angle), std::sin(angle), 0.38f};
    const float length = std::sqrt(light[0] * light[0] + light[1] * light[1] + light[2] * light[2]);
    glUniform3f(uniform("uLight"), light[0] / length, light[1] / length, light[2] / length);
    glUniform3f(uniform("uSpecular"), std::max(glass.specularIntensity, 0.0f),
                std::max(glass.shininess, 1.0f), std::max(glass.sheen, 0.0f));
    glUniform2f(uniform("uAmbient"), std::clamp(glass.ambientOcclusion, 0.0f, 1.0f),
                std::max(glass.ambientOcclusionRadius, 0.001f) * scale);
    glUniform1f(uniform("uSaturation"), std::max(glass.saturation, 0.0f));
    // The shader derives the hairline widths from one logical pixel.
    glUniform2f(uniform("uRim"), std::clamp(glass.rim, 0.0f, 1.0f), std::max(1.0f, float(scale)));
    glUniform1f(uniform("uRimReflects"), glass.rimStyle == GlassRim::Reflection ? 1.0f : 0.0f);
    glUniform4f(uniform("uTint"), glass.tintRed, glass.tintGreen, glass.tintBlue,
                std::clamp(glass.tintAlpha, 0.0f, 1.0f));
}

bool BackdropFilter::blitReduced(const BackdropSource &source, const base::Rect &coverage,
                                 const base::Size &reduced, unsigned int destination)
{
    if (source.transform || !m_context->glVersion().starts_with("OpenGL ES 3"))
        return false;
    if (!base::Rect(source.offset.toPoint(), source.oriented()).contains(coverage))
        return false;
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[2] < reduced.width() || viewport[3] < reduced.height())
        return false;
    const base::Rect physical = source.framebufferRect(coverage);
    // Both are bottom-up; the pass's top left is the top of its rows.
    const int top = viewport[1] + viewport[3];
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source.framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination);
    glBlitFramebuffer(physical.x(), physical.y(), physical.x() + physical.width(),
                      physical.y() + physical.height(), viewport[0], top - reduced.height(),
                      viewport[0] + reduced.width(), top, GL_COLOR_BUFFER_BIT,
                      reduced == coverage.size() ? GL_NEAREST : GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, destination);
    return glGetError() == GL_NO_ERROR;
}

bool BackdropFilter::captureBackdrop(Renderer &renderer, Scratch &textures,
                                     const std::vector<BackdropSource> &sources,
                                     const base::Rect &coverage, const base::Size &reduced,
                                     const base::Rect &allocatedBounds, const base::Rect &texels)
{
    const base::Rect reducedBounds(base::Point(), reduced);
    // A pixel more each way for the linear filter.
    base::Rect copied = coverage;
    if (!texels.isEmpty()) {
        const double sx = double(coverage.width()) / reduced.width();
        const double sy = double(coverage.height()) / reduced.height();
        copied = base::Rect::fromEdges(coverage.left() + int(std::floor(texels.left() * sx)) - 1,
                                       coverage.top() + int(std::floor(texels.top() * sy)) - 1,
                                       coverage.left() + int(std::ceil(texels.right() * sx)) + 1,
                                       coverage.top() + int(std::ceil(texels.bottom() * sy)) + 1)
                         .intersected(coverage);
    }
    bool complete = true;
    return renderer.renderToTexture(
                textures.source, allocatedBounds, texels,
                [&] {
                    GLint destination = 0;
                    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &destination);
                    size_t first = 0;
                    if (!sources.empty() && blitReduced(sources.front(), coverage, reduced, destination))
                        first = 1;
                    for (size_t i = first; i < sources.size(); ++i) {
                        const auto &source = sources[i];
                        // A turned capture is sized by its area, which then keeps its size.
                        const base::Rect area = (source.transform ? coverage : copied).intersected(
                                base::Rect(source.offset.toPoint(), source.oriented()));
                        if (area.isEmpty())
                            continue;
                        if (!source.transform && source.texture) {
                            const auto *gl = static_cast<const GlTexture *>(source.texture);
                            const base::RectF content = gl->contentPixels.isEmpty()
                                    ? base::RectF(base::PointF(), base::SizeF(source.size))
                                    : gl->contentPixels;
                            const double sx = double(reduced.width()) / coverage.width();
                            const double sy = double(reduced.height()) / coverage.height();
                            const base::RectF target(
                                    (source.offset.x() + content.x() - coverage.x()) * sx,
                                    (source.offset.y() + content.y() - coverage.y()) * sy,
                                    content.width() * sx, content.height() * sy);
                            renderer.drawTextureF(source.texture, target, 1);
                            continue;
                        }
                        const base::Rect physical = source.framebufferRect(area);
                        // A turned framebuffer is copied as it lies and drawn upright below.
                        const base::Size captureSize =
                                source.transform ? physical.size() : coverage.size();
                        glBindFramebuffer(GL_FRAMEBUFFER, source.framebuffer);
                        GLint alphaBits = 0;
                        glGetIntegerv(GL_ALPHA_BITS, &alphaBits);
                        glBindFramebuffer(GL_FRAMEBUFFER, destination);
                        GlTexture *capture = nullptr;
                        if (alphaBits == 0) {
                            if (!textures.opaqueCapture
                                || textures.opaqueCapture->size() != captureSize) {
                                GLuint name = 0;
                                glGenTextures(1, &name);
                                glBindTexture(GL_TEXTURE_2D, name);
                                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, captureSize.width(),
                                             captureSize.height(), 0, GL_RGB, GL_UNSIGNED_BYTE,
                                             nullptr);
                                textures.opaqueCapture = std::make_unique<GlTexture>(
                                        name, captureSize, PixelFormat::Rgbx8888, GL_TEXTURE_2D,
                                        m_context);
                                static_cast<GlTexture *>(textures.opaqueCapture.get())->inverted =
                                        true;
                            }
                            capture = static_cast<GlTexture *>(textures.opaqueCapture.get());
                        } else {
                            // Cleared wherever the draw below reads, past this source too.
                            const base::Rect cleared = source.transform
                                    ? base::Rect()
                                    : copied.translated(-coverage.topLeft());
                            if (!renderer.renderToTexture(textures.capture,
                                                          base::Rect(base::Point(), captureSize),
                                                          cleared, [] { })) {
                                complete = false;
                                break;
                            }
                            capture = static_cast<GlTexture *>(textures.capture.get());
                        }
                        // Match RGB outputs when copying; virgl cannot copy them into RGBA.
                        glBindFramebuffer(GL_FRAMEBUFFER, source.framebuffer);
                        glBindTexture(GL_TEXTURE_2D, capture->name());
                        if (source.transform) {
                            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, physical.x(), physical.y(),
                                                physical.width(), physical.height());
                        } else {
                            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, area.x() - coverage.x(),
                                                coverage.height() - (area.y() - coverage.y())
                                                        - area.height(),
                                                physical.x(), physical.y(), physical.width(),
                                                physical.height());
                        }
                        glBindFramebuffer(GL_FRAMEBUFFER, destination);
                        if (!source.transform) {
                            renderer.drawTexture(capture, reducedBounds, 1);
                            continue;
                        }
                        const double sx = double(reduced.width()) / coverage.width();
                        const double sy = double(reduced.height()) / coverage.height();
                        const base::RectF upright((area.x() - coverage.x()) * sx,
                                             (area.y() - coverage.y()) * sy, area.width() * sx,
                                             area.height() * sy);
                        base::RectF lying(base::PointF(), source.transform % 2 ? upright.size().transposed()
                                                                     : upright.size());
                        lying.moveCenter(upright.center());
                        base::AffineTransform turn;
                        turn.translate(upright.center().x(), upright.center().y());
                        turn.rotate(source.transform == 1 ? 90 : source.transform == 2 ? 180 : -90);
                        turn.translate(-upright.center().x(), -upright.center().y());
                        renderer.drawTextureTransformed(capture, lying, turn, 1);
                    }
                })
            && complete;
}

void BackdropFilter::draw(Renderer &renderer, const base::RectF &exactLens, int radius,
                          const base::Rect &clip, const GlassParams &glass, double scale,
                          const ui::Path &shape, const std::vector<BackdropSource> &sources,
                          std::vector<RoundedShape> &clips,
                          const std::function<void(const base::RectF &, float *)> &quadFor,
                          const std::function<void(const GlProgram &)> &applyRoundedClip,
                          uint64_t scope, uint64_t owner,
                          const std::vector<BackdropItem> &items)
{
    assert(!sources.empty());
    GpuProfile::Run profile(m_profile);
    const BackdropSource &target = sources.back();
    const base::Rect lens = exactLens.toEnclosingRect();
    const bool shaped = !shape.isEmpty();
    // A shaped surface draws over its whole outline, with the lens inside it:
    // a bubble's arrow lies outside its body whether it is glass, frosted or
    // flat.
    const base::Rect bounds = shaped
            ? lens.united(ui::toBase(shape.boundingRect()).scaled(scale).toEnclosingRect())
            : lens;
    if (bounds.isEmpty() || !bounds.intersects(clip))
        return;

    // Sample beyond the mask; the sigma floor keeps the one-tap case finite.
    const float sigma =
            (glass.enabled ? std::max(glass.blurSigma, 0.05f) : std::max(glass.plainSigma, 0.05f))
            * scale;
    const float quality = backdropQuality(glass, scale);
    const base::Rect output(sources.front().offset.toPoint(), sources.front().oriented());
    const base::Rect visibleBounds = bounds.intersected(clip).intersected(output);
    if (visibleBounds.isEmpty())
        return;
    // Sized for the widest rounding of a fractional origin, so a moving lens
    // keeps one set of scratch textures.
    base::Size captured = visibleBounds.size();
    if (scale != std::floor(scale)) {
        base::RectF exact = exactLens;
        if (bounds != lens)
            exact = exact.united(ui::toBase(shape.boundingRect()).scaled(scale));
        captured = captured.expandedTo(
                base::Size(int(std::ceil(exact.width())) + 1, int(std::ceil(exact.height())) + 1));
    }
    // What the glass reads beyond itself and no more: for glass the blur's reach and
    // the lens's bend (backdropReach, as damage tracking has them), never past
    // kBackdropBlurSupport; the shell's glass blurs at a sigma of a pixel or so and
    // needs a dozen pixels, where the whole support is ninety on every side, five
    // times the area to capture, reduce and blur for a menu bar. For the plain
    // blur, three sigmas.
    const float support = glass.enabled
            ? std::min(float(kBackdropBlurSupport), float(backdropReach(glass, scale).shown))
            : std::min(3 * glass.plainSigma, float(kBackdropBlurSupport));
    const int halo = base::ceilToInt(support * scale);

//------    const int halo = base::ceilToInt(backdropSupport(glass) * scale);
  
    // Moved inside the output rather than cut by its edge, so its size and
    // scratch textures stay the same near the edge.
    base::Rect coverage(visibleBounds.topLeft() - base::Point(halo, halo),
                   captured + base::Size(2 * halo, 2 * halo));
    coverage.moveLeft(std::clamp(coverage.left(), output.left(),
                                 std::max(output.left(), output.right() - coverage.width())));
    coverage.moveTop(std::clamp(coverage.top(), output.top(),
                                std::max(output.top(), output.bottom() - coverage.height())));
    coverage = coverage.intersected(output);
    std::optional<Color> opaque = glass.ignoresOpaqueBackdrop ? std::nullopt : opaqueBackdrop();
    if (opaque && glass.opaqueOverride)
        opaque = Color {glass.opaqueColor[0], glass.opaqueColor[1], glass.opaqueColor[2], 1};
    // Wide enough that the glass's sampling margin stays inside it.
    const base::Size reduced = opaque
            ? base::Size(kOpaqueSide, kOpaqueSide)
            : base::Size(std::max(1, int(std::ceil(coverage.width() * quality))),
                         std::max(1, int(std::ceil(coverage.height() * quality))));
    const base::Rect reducedBounds(base::Point(), reduced);

    GLint oldScissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, oldScissor);
    const bool wasScissored = glIsEnabled(GL_SCISSOR_TEST);
    base::Rect scissor = target.framebufferRect(
            clip.intersected(base::Rect(target.offset.toPoint(), target.oriented())));
    if (wasScissored)
        scissor = scissor.intersected(
                base::Rect(oldScissor[0], oldScissor[1], oldScissor[2], oldScissor[3]));
    // Outside a partial repaint the blur would only be scissored away.
    if (scissor.intersected(target.framebufferRect(bounds)).isEmpty())
        return;

    // An opaque backdrop keeps nothing, so what it hid is captured afresh once it goes.
    const User user = opaque ? User {} : User {scope, owner};
    if (opaque && scope && owner && m_kept.remove_if([&](const Kept &entry) {
            return entry.scope == scope && entry.owner == owner;
        }))
        m_mayHoldUnshown = true;
    Kept *kept = nullptr;
    if (user.scope && user.owner) {
        const auto found = std::find_if(m_kept.begin(), m_kept.end(), [&](const Kept &entry) {
            return entry.scope == scope && entry.owner == owner;
        });
        if (found == m_kept.end()) {
            m_kept.push_front({scope, owner});
            kept = &m_kept.front();
        } else if (!found->drawn) {
            kept = &*found;
        }
        if (kept) {
            kept->drawn = true;
            kept->used = m_frame;
        }
    }
    const bool reused = kept && kept->result && kept->coverage == coverage
            && kept->reduced == reduced && kept->sigma == sigma;
    const float maxScaledSigma = sigma
            * std::max(float(reduced.width()) / coverage.width(),
                       float(reduced.height()) / coverage.height());
    const int kernelReach =
            std::clamp(int(std::ceil(3.5f * maxScaledSigma)), 0, kGaussianMaxReach);
    // Rows top-down: past the kernel's taps, a texel each for linear sampling
    // and rounding out.
    base::Rect redo;
    if (reused && !kept->changed.isEmpty()) {
        const base::RectF changed(base::PointF(kept->changed.topLeft()) * scale,
                                  base::SizeF(kept->changed.size()) * scale);
        const double sx = double(reduced.width()) / coverage.width();
        const double sy = double(reduced.height()) / coverage.height();
        const int reach = kernelReach + 2;
        redo = base::Rect::fromEdges(int(std::floor((changed.left() - coverage.left()) * sx)) - reach,
                                     int(std::floor((changed.top() - coverage.top()) * sy)) - reach,
                                     int(std::ceil((changed.right() - coverage.left()) * sx)) + reach,
                                     int(std::ceil((changed.bottom() - coverage.top()) * sy)) + reach)
                       .intersected(reducedBounds);
    }
    const bool redoing = !redo.isEmpty();
    // Sized up to a step so a shrinking plain blur's textures last a whole
    // move; glass keeps exact sizes.
    const auto stepUp = [](int value) {
        return (value + kScratchStep - 1) / kScratchStep * kScratchStep;
    };
    Scratch *textures = nullptr;
    // A redo writes into the kept result, so it filters through textures of its size.
    if (redoing && !glass.enabled)
        textures = &scratch(user, base::Size(), kept->allocated, true);
    else if (!opaque && (!reused || redoing))
        textures = glass.enabled
                ? &scratch(user, coverage.size(), reduced)
                : &scratch(user, base::Size(), base::Size(stepUp(reduced.width()), stepUp(reduced.height())));
    const base::Size allocated = reused ? kept->allocated : textures ? textures->size : reduced;
    const base::Rect allocatedBounds(base::Point(), allocated);
    // Rows bottom-up.
    const base::Rect texels(0, allocated.height() - reduced.height(), reduced.width(),
                       reduced.height());
    const base::SizeF used(double(reduced.width()) / allocated.width(),
                      double(reduced.height()) / allocated.height());

    struct RestoreClips {
        std::vector<RoundedShape> &slot;
        std::vector<RoundedShape> saved;

        ~RestoreClips() { slot = std::move(saved); }
    } restoreClips {clips, std::exchange(clips, {})};

    std::unique_ptr<Texture> *opaqueSlot = nullptr;
    if (opaque) {
        const auto known = std::find_if(m_opaque.begin(), m_opaque.end(),
                                        [&](const auto &entry) { return entry.first == *opaque; });
        if (known != m_opaque.end()) {
            opaqueSlot = &known->second;
        } else {
            if (m_opaque.size() >= 8)
                m_opaque.erase(m_opaque.begin());
        const uint8_t texel[4] = {uint8_t(std::lround(std::clamp(opaque->r, 0.0f, 1.0f) * 255)),
                                  uint8_t(std::lround(std::clamp(opaque->g, 0.0f, 1.0f) * 255)),
                                  uint8_t(std::lround(std::clamp(opaque->b, 0.0f, 1.0f) * 255)), 255};
        std::vector<uint8_t> pixels(size_t(kOpaqueSide) * kOpaqueSide * 4);
        for (size_t i = 0; i < pixels.size(); i += 4)
            std::copy(texel, texel + 4, pixels.begin() + i);
            std::unique_ptr<Texture> made = renderer.createTexture(reduced, pixels.data());
            if (!made)
                return;
            opaqueSlot = &m_opaque.emplace_back(*opaque, std::move(made)).second;
        }
    }
    std::unique_ptr<Texture> &result = opaque ? *opaqueSlot : kept ? kept->result : textures->result;
    // A redo reads the captured texels the kernel reaches past what it writes,
    // across and down, the horizontal pass covering the rows the vertical reads.
    const base::Rect sampledTexels = redoing
            ? redo.adjusted(-kernelReach - 1, -kernelReach - 1, kernelReach + 1, kernelReach + 1)
                      .intersected(reducedBounds)
            : base::Rect();
    if (!opaque && (!reused || redoing)
        && !captureBackdrop(renderer, *textures, sources, coverage, reduced, allocatedBounds,
                            sampledTexels))
        return;
    profile.lap("capture");

    const auto drawQuad = [&](const GlProgram &program, Texture *input, const base::RectF &target,
                              bool inverted, const base::SizeF &share = {1, 1}) {
        const auto *texture = static_cast<GlTexture *>(input);
        float vertices[8];
        quadFor(target, vertices);
        const float u = float(share.width());
        const float v = float(share.height());
        const float coordinates[8] = {0, 0, u, 0, 0, v, u, v};
        const float flipped[8] = {0, 1, u, 1, 0, 1 - v, u, 1 - v};
        const GLuint position = GlProgram::kPositionAttribute;
        const GLuint coord = GlProgram::kTexCoordAttribute;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture->name());
        // The sampler never leaves unit 0; written once at program setup.
        glVertexAttribPointer(position, 2, GL_FLOAT, GL_FALSE, 0, vertices);
        glVertexAttribPointer(coord, 2, GL_FLOAT, GL_FALSE, 0, inverted ? flipped : coordinates);
        glEnableVertexAttribArray(position);
        glEnableVertexAttribArray(coord);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(position);
        glDisableVertexAttribArray(coord);
    };
    // Outside a `repaint` in texels, a result of the same size keeps what it holds.
    const auto filter = [&](Texture *input, std::unique_ptr<Texture> &result, bool horizontal,
                            const base::Rect &repaint = {}) {
        return renderer.renderToTexture(result, allocatedBounds, repaint, [&] {
            glUseProgram(m_blurProgram);
            glDisable(GL_BLEND);
            const float scaledSigma = sigma
                    * (horizontal ? float(reduced.width()) / coverage.width()
                                  : float(reduced.height()) / coverage.height());
            setGaussianKernelClamped(m_blurProgram, scaledSigma,
                                     horizontal ? 1.0f / allocated.width() : 0,
                                     horizontal ? 0 : 1.0f / allocated.height(),
                                     texels, allocated);
            drawQuad(m_blurProgram, input, reducedBounds, true, used);
        });
    };
    // The captured backdrop blurred by `texelSigma`, apart from the glass's own blur, at reduced size.
    const auto blurFrost = [&](Frost &frost, float texelSigma, bool fresh) -> Texture * {
        const int factor = std::max(2, int(std::ceil(texelSigma / 6)));
        const base::Size size(std::max(1, (reduced.width() + factor - 1) / factor),
                              std::max(1, (reduced.height() + factor - 1) / factor));
        if (!fresh && frost.result && frost.size == size && frost.sigma == texelSigma)
            return frost.result.get();
        frost.size = base::Size();
        const float prefilter = factor / 2.0f;
        const float rest = std::sqrt(std::max(0.0f, texelSigma * texelSigma - prefilter * prefilter)) / factor;
        const base::Size wide(size.width(), reduced.height());
        const auto pass = [&](Texture *input, const base::Size &inputSize, const base::Rect &inputTexels,
                              const base::SizeF &share, std::unique_ptr<Texture> &output,
                              const base::Size &outputSize, float passSigma, bool horizontal) {
            const base::Rect outputBounds(base::Point(), outputSize);
            return renderer.renderToTexture(output, outputBounds, {}, [&] {
                glUseProgram(m_blurProgram);
                glDisable(GL_BLEND);
                setGaussianKernel(m_blurProgram, passSigma, horizontal ? 1.0f / inputSize.width() : 0,
                                  horizontal ? 0 : 1.0f / inputSize.height());
                setGaussianClamp(m_blurProgram, inputTexels, inputSize);
                drawQuad(m_blurProgram, input, outputBounds, true, share);
            });
        };
        const base::Rect wideTexels(base::Point(), wide);
        const base::Rect texelsOfSize(base::Point(), size);
        // The capture when it was all just taken; else the blurred result,
        // whole after a redo, which only adds the glass's small blur.
        Texture *captured = textures && textures->source && !redoing ? textures->source.get() : result.get();
        if (!pass(captured, allocated, texels, used, frost.wide, wide, prefilter, true)
            || !pass(frost.wide.get(), wide, wideTexels, {1, 1}, frost.reduced, size, prefilter, false)
            || !pass(frost.reduced.get(), size, texelsOfSize, {1, 1}, frost.temp, size, rest, true)
            || !pass(frost.temp.get(), size, texelsOfSize, {1, 1}, frost.result, size, rest, false))
            return nullptr;
        frost.size = size;
        frost.sigma = texelSigma;
        return frost.result.get();
    };
    if (redoing) {
        // The vertical pass reads the horizontal one's rows the kernel reaches.
        const base::Rect rows =
                redo.adjusted(0, -kernelReach, 0, kernelReach).intersected(reducedBounds);
        kept->coverage = base::Rect();
        if (!filter(textures->source.get(), textures->temp, true, rows)
            || !filter(textures->temp.get(), result, false, redo))
            return;
        kept->coverage = coverage;
    } else if (!opaque && !reused) {
        if (kept)
            kept->coverage = base::Rect();
        if (!filter(textures->source.get(), textures->temp, true)
            || !filter(textures->temp.get(), result, false))
            return;
        if (kept) {
            kept->coverage = coverage;
            kept->reduced = reduced;
            kept->allocated = allocated;
            kept->sigma = sigma;
        }
    }
    if (kept)
        kept->changed = base::Rect();
    profile.lap("blur");

    Texture *frosted = nullptr;
    base::Size frostSize;
    const bool frostShown = glass.enabled && glass.auraSigma > 0.0f && glass.auraSpread > 0.0f && !items.empty()
            && !opaque;
    if (frostShown && glass.auraOpacity <= 0.001f) {
        // Unseen, it is not kept up either: made again once it shows.
        if (kept)
            kept->frost.size = base::Size();
    } else if (frostShown) {
        Frost &frost = kept ? kept->frost : textures->frost;
        const float texelSigma = glass.auraSigma * float(scale) * float(reduced.width()) / float(coverage.width());
        frosted = blurFrost(frost, texelSigma, !reused || redoing);
        frostSize = frost.size;
    }

    glEnable(GL_SCISSOR_TEST);
    glScissor(scissor.x(), scissor.y(), std::max(0, scissor.width()),
              std::max(0, scissor.height()));
    clips = restoreClips.saved;
    const GlProgram &program = glass.enabled ? m_glassProgram : m_blurMaskProgram;
    glUseProgram(program);
    const float u = float(used.width());
    const float v = float(used.height());
    setGaussianClamp(program, texels, allocated);
    if (!glass.enabled) {
        glUniform1i(program.uniform("uAuraCount"), 0);
        glUniform1f(program.uniform("uAuraSpread"), 0);
        glUniform4f(program.uniform("uFillTint"), glass.fillTint[0], glass.fillTint[1], glass.fillTint[2],
                    glass.fillTint[3]);
        glUniform1f(program.uniform("uFillMode"), float(glass.fillMode));
        glUniform4f(program.uniform("uFillColor"), glass.fillColor[0], glass.fillColor[1], glass.fillColor[2],
                    glass.fillColor[3]);
    } else {
        applyGlassMaterial(program, glass, coverage.size(), scale);
        glUniform2f(program.uniform("uBackdropSize"), reduced.width(), reduced.height());
        glUniform2f(program.uniform("uSampleLimit"), u, v);
    }
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (!items.empty()) {
        const base::Rect targetRect(target.offset.toPoint(), target.oriented());
        const float auraSpread = float(glass.auraSpread * scale);
        // The halo is the first effect given up when frames run long: the governor's
        // cap is below 1 only then, and the glass reads the same without it.
        if (auraSpread > 0.0f && !opaque && !effectsLite()) {
            float auraRects[24 * 4];
            float auraParams[24 * 2];
            float auraFades[24 * 4];
            float auraSides[24 * 2];
            int auraCount = 0;
            // Where any halo can reach: the pass draws no farther than that.
            base::RectF haloArea;
            for (const BackdropItem &item : items) {
                if (auraCount >= 24)
                    break;
                const float opacity =
                        std::clamp(item.opacity, 0.0f, 1.0f) * std::clamp(glass.auraOpacity, 0.0f, 1.0f);
                if (opacity <= 0.001f || item.rect.isEmpty())
                    continue;
                const base::RectF visible = item.clip.isEmpty() ? item.rect : item.rect.intersected(item.clip);
                if (visible.isEmpty())
                    continue;
                // The halo is the whole item's, its corners rounded as the item's
                // own are even where a list's edge fades it out, pixel by pixel in
                // the shader. A clipped item that does not fade keeps what shows.
                const bool fades = item.fadeTouches(auraSpread);
                const base::RectF &shape = item.fadeLength > 0 ? item.rect : visible;
                const double itemRadius =
                        std::clamp(item.radius, 0.0, std::min(shape.width(), shape.height()) * 0.5);
                auraRects[auraCount * 4] = float(shape.x() - bounds.x());
                auraRects[auraCount * 4 + 1] = float(shape.y() - bounds.y());
                auraRects[auraCount * 4 + 2] = float(shape.width());
                auraRects[auraCount * 4 + 3] = float(shape.height());
                auraParams[auraCount * 2] = float(itemRadius);
                auraParams[auraCount * 2 + 1] = opacity;
                auraFades[auraCount * 4] = fades ? float(item.fadeTop - bounds.y()) : 0.0f;
                auraFades[auraCount * 4 + 1] = fades ? float(item.fadeBottom - bounds.y()) : 0.0f;
                auraFades[auraCount * 4 + 2] = fades ? float(item.fadeLength) : 0.0f;
                auraFades[auraCount * 4 + 3] = fades ? float(item.fadeCorner) : 0.0f;
                auraSides[auraCount * 2] = fades ? float(item.fadeLeft - bounds.x()) : 0.0f;
                auraSides[auraCount * 2 + 1] = fades ? float(item.fadeRight - bounds.x()) : 0.0f;
                const base::RectF reach(shape.x() - auraSpread, shape.y() - auraSpread,
                                        shape.width() + 2 * auraSpread, shape.height() + 2 * auraSpread);
                haloArea = auraCount == 0 ? reach : haloArea.united(reach);
                ++auraCount;
            }
            if (glass.auraJoined && auraCount > 1) {
                float left = auraRects[0], top = auraRects[1];
                float right = left + auraRects[2], bottom = top + auraRects[3];
                float radius = auraParams[0], opacity = auraParams[1];
                for (int i = 1; i < auraCount; ++i) {
                    left = std::min(left, auraRects[i * 4]);
                    top = std::min(top, auraRects[i * 4 + 1]);
                    right = std::max(right, auraRects[i * 4] + auraRects[i * 4 + 2]);
                    bottom = std::max(bottom, auraRects[i * 4 + 1] + auraRects[i * 4 + 3]);
                    radius = std::max(radius, auraParams[i * 2]);
                    opacity = std::max(opacity, auraParams[i * 2 + 1]);
                }
                auraRects[0] = left;
                auraRects[1] = top;
                auraRects[2] = right - left;
                auraRects[3] = bottom - top;
                auraParams[0] = radius;
                auraParams[1] = opacity;
                // One aura over them all fades where any of them does: at the
                // lines of the list's edges, which its items share.
                bool anyFade = false;
                for (int i = 0; i < auraCount; ++i) {
                    if (auraFades[i * 4 + 2] <= 0.0f)
                        continue;
                    if (anyFade) {
                        auraFades[0] = std::min(auraFades[0], auraFades[i * 4]);
                        auraFades[1] = std::max(auraFades[1], auraFades[i * 4 + 1]);
                        auraFades[2] = std::max(auraFades[2], auraFades[i * 4 + 2]);
                        auraFades[3] = std::max(auraFades[3], auraFades[i * 4 + 3]);
                        auraSides[0] = std::min(auraSides[0], auraSides[i * 2]);
                        auraSides[1] = std::max(auraSides[1], auraSides[i * 2 + 1]);
                    } else {
                        anyFade = true;
                        auraFades[0] = auraFades[i * 4];
                        auraFades[1] = auraFades[i * 4 + 1];
                        auraFades[2] = auraFades[i * 4 + 2];
                        auraFades[3] = auraFades[i * 4 + 3];
                        auraSides[0] = auraSides[i * 2];
                        auraSides[1] = auraSides[i * 2 + 1];
                    }
                }
                if (!anyFade)
                    auraFades[2] = 0.0f;
                auraCount = 1;
            }
            base::Rect haloScissor = scissor.intersected(target.framebufferRect(
                    haloArea.toEnclosingRect().intersected(bounds).intersected(targetRect)));
            if (auraCount > 0 && !haloScissor.isEmpty()) {
                Texture *auraSource = frosted ? frosted : result.get();
                const float auraU = frosted ? 1 : u;
                const float auraV = frosted ? 1 : v;
                glUseProgram(m_blurMaskProgram);
                clips = restoreClips.saved;
                applyRoundedClip(m_blurMaskProgram);
                if (frosted)
                    setGaussianClamp(m_blurMaskProgram, base::Rect(base::Point(), frostSize), frostSize);
                else
                    setGaussianClamp(m_blurMaskProgram, texels, allocated);
                glUniform4f(m_blurMaskProgram.uniform("uSampleRect"),
                            float(bounds.x() - coverage.x()) / coverage.width() * auraU,
                            float(bounds.y() - coverage.y()) / coverage.height() * auraV,
                            float(bounds.width()) / coverage.width() * auraU,
                            float(bounds.height()) / coverage.height() * auraV);
                glUniform2f(m_blurMaskProgram.uniform("uSize"), float(bounds.width()), float(bounds.height()));
                glUniform1f(m_blurMaskProgram.uniform("uRadius"), 0);
                glUniform1f(m_blurMaskProgram.uniform("uOpacity"), std::clamp(glass.opacity, 0.0f, 1.0f));
                glUniform1f(m_blurMaskProgram.uniform("uHasShape"), 0);
                const float ta = std::clamp(glass.auraTint[3], 0.0f, 1.0f);
                glUniform4f(m_blurMaskProgram.uniform("uFillTint"), glass.auraTint[0] * ta,
                            glass.auraTint[1] * ta, glass.auraTint[2] * ta, ta);
                glUniform1f(m_blurMaskProgram.uniform("uFillMode"), 0);
                glUniform4f(m_blurMaskProgram.uniform("uFillColor"), 0, 0, 0, 0);
                glUniform4f(m_blurMaskProgram.uniform("uFade"), 0, 0, 0, 0);
                glUniform1i(m_blurMaskProgram.uniform("uAuraCount"), auraCount);
                glUniform1f(m_blurMaskProgram.uniform("uAuraSpread"), auraSpread);
                glUniform4fv(m_blurMaskProgram.uniform("uAuraRects"), auraCount, auraRects);
                glUniform2fv(m_blurMaskProgram.uniform("uAuraParams"), auraCount, auraParams);
                glUniform4fv(m_blurMaskProgram.uniform("uAuraFades"), auraCount, auraFades);
                glUniform2fv(m_blurMaskProgram.uniform("uAuraSides"), auraCount, auraSides);
                // The quad spans the whole surface so the texture maps as for the
                // items; the scissor keeps the pass to where a halo can be.
                glScissor(haloScissor.x(), haloScissor.y(), haloScissor.width(), haloScissor.height());
                drawQuad(m_blurMaskProgram, auraSource, bounds, false);
                glScissor(scissor.x(), scissor.y(), std::max(0, scissor.width()), std::max(0, scissor.height()));
                glUniform1i(m_blurMaskProgram.uniform("uAuraCount"), 0);
                glUseProgram(program);
            }
        }
        profile.lap("aura");
        glUniform1f(program.uniform("uHasShape"), 0);
        // Glass over the frost reads the frost it sits on, unless it is to
        // have only its own blur.
        Texture *itemFrost = glass.itemsReadAura ? frosted : nullptr;
        Texture *itemSource = itemFrost ? itemFrost : result.get();
        const float itemU = itemFrost ? 1 : u;
        const float itemV = itemFrost ? 1 : v;
        if (itemFrost) {
            setGaussianClamp(program, base::Rect(base::Point(), frostSize), frostSize);
            glUniform2f(program.uniform("uBackdropSize"), frostSize.width(), frostSize.height());
        }
        for (const BackdropItem &item : items) {
            const float opacity = std::clamp(glass.opacity * item.opacity, 0.0f, 1.0f);
            if (opacity <= 0.001f || item.rect.isEmpty())
                continue;
            base::Rect itemScissor = scissor;
            if (!item.clip.isEmpty()) {
                itemScissor = itemScissor.intersected(
                        target.framebufferRect(item.clip.toEnclosingRect().intersected(targetRect)));
            }
            if (itemScissor.intersected(target.framebufferRect(item.rect.toEnclosingRect())).isEmpty())
                continue;
            glScissor(itemScissor.x(), itemScissor.y(), std::max(0, itemScissor.width()),
                      std::max(0, itemScissor.height()));
            const double itemRadius =
                    std::clamp(item.radius, 0.0, std::min(item.rect.width(), item.rect.height()) * 0.5);
            clips = restoreClips.saved;
            if (glass.enabled) {
                clips.push_back({item.rect, itemRadius});
                applyGlassMaterial(program, item.glass && item.glass->enabled ? *item.glass : glass,
                                   coverage.size(), scale);
            }
            applyRoundedClip(program);
            if (item.circular)
                glUniform1f(program.uniform("uContinuousCorners"), 0.0f);
            glUniform4f(program.uniform("uSampleRect"),
                        float(item.rect.x() - coverage.x()) / coverage.width() * itemU,
                        float(item.rect.y() - coverage.y()) / coverage.height() * itemV,
                        float(item.rect.width()) / coverage.width() * itemU,
                        float(item.rect.height()) / coverage.height() * itemV);
            glUniform2f(program.uniform("uSize"), float(item.rect.width()), float(item.rect.height()));
            glUniform1f(program.uniform("uRadius"), float(itemRadius));
            glUniform1f(program.uniform("uOpacity"), opacity);
            glUniform4f(program.uniform("uFade"), float(item.fadeTop - item.rect.y()),
                        float(item.fadeBottom - item.rect.y()), item.fadeTouches(0) ? float(item.fadeLength) : 0.0f,
                        float(item.fadeCorner));
            glUniform2f(program.uniform("uFadeSides"), float(item.fadeLeft - item.rect.x()),
                        float(item.fadeRight - item.rect.x()));
            if (glass.enabled)
                glUniform4f(program.uniform("uLens"), 0, 0, float(item.rect.width()), float(item.rect.height()));
            drawQuad(program, itemSource, item.rect, false);
            if (item.circular)
                glUniform1f(program.uniform("uContinuousCorners"), continuousCorners() ? 1.0f : 0.0f);
        }
        // The programs keep their uniforms: whatever draws next fades nothing.
        glUniform4f(program.uniform("uFade"), 0, 0, 0, 0);
    } else {
        if (glass.enabled && !shaped) {
            clips.push_back(
                    {base::RectF(bounds),
                     double(std::clamp(radius, 0, std::min(bounds.width(), bounds.height()) / 2))});
        }
        applyRoundedClip(program);
        glUniform4f(program.uniform("uSampleRect"),
                    float(bounds.x() - coverage.x()) / coverage.width() * u,
                    float(bounds.y() - coverage.y()) / coverage.height() * v,
                    float(bounds.width()) / coverage.width() * u,
                    float(bounds.height()) / coverage.height() * v);
        glUniform2f(program.uniform("uSize"), bounds.width(), bounds.height());
        glUniform1f(program.uniform("uRadius"),
                    std::clamp(radius, 0, std::min(lens.width(), lens.height()) / 2));
        glUniform1f(program.uniform("uOpacity"), std::clamp(glass.opacity, 0.0f, 1.0f));
        glUniform4f(program.uniform("uFade"), 0, 0, 0, 0);
        if (glass.enabled) {
            glUniform4f(program.uniform("uLens"), lens.x() - bounds.x(), lens.y() - bounds.y(),
                        lens.width(), lens.height());
        }
        glUniform1f(program.uniform("uHasShape"), shaped ? 1 : 0);
        if (shaped) {
            const base::PointF origin = ui::toBase(shape.boundingRect()).topLeft();
            Texture *shapeMask =
                    mask(renderer, user, shape.translated(-origin.x(), -origin.y()),
                         {scale, origin * scale - base::PointF(bounds.topLeft()), bounds.size()});
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, shapeMask ? static_cast<GlTexture *>(shapeMask)->name() : 0);
            glUniform1i(program.uniform("uShape"), 1);
            glActiveTexture(GL_TEXTURE0);
        }
        drawQuad(program, result.get(), bounds, false);
        if (shaped) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, 0);
            glActiveTexture(GL_TEXTURE0);
        }
    }
    glDisable(GL_BLEND);
    profile.lap("glass");
    result->label = "glass";
    if (textures) {
        for (Texture *texture : {textures->capture.get(), textures->opaqueCapture.get(), textures->source.get(),
                                 textures->temp.get(), textures->result.get()}) {
            if (texture)
                texture->label = "glass";
        }
    }
    glScissor(oldScissor[0], oldScissor[1], oldScissor[2], oldScissor[3]);
    if (!wasScissored)
        glDisable(GL_SCISSOR_TEST);
}

} // namespace cutefish::render
