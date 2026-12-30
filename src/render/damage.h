// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "render/glass.h"
#include "render/output_render_context.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>
#include "base/region.h"

namespace cutefish::render {

inline constexpr int kBackdropBlurSupport = 90;

// The farthest texel blur_fragment_shader reaches: fifteen linear taps of two.
inline constexpr int kGaussianMaxReach = 30;
// Skia's kMaxLinearSigma, in texels of the glass capture.
inline constexpr float kMaxGlassSigma = 4;
inline constexpr float kPlainBlurQuality = 0.33f;

// How far the glass's lens may bend what it shows, in logical pixels.
inline double lensBend(const GlassParams &glass)
{
    return glass.enabled ? glass.displacement / 0.45 * (1 + std::clamp(glass.chroma, 0.0f, 1.0f)) : 0;
}

// How far past its lens BackdropFilter captures for `glass`, in logical
// pixels: three sigmas of a plain blur, kBackdropBlurSupport at its full size.
inline float backdropSupport(const GlassParams &glass)
{
    if (!glass.enabled)
        return std::min(3 * glass.plainSigma, float(kBackdropBlurSupport));
    if (glass.sampleReach > 0)
        return std::min(glass.sampleReach, float(kBackdropBlurSupport));
    return float(kBackdropBlurSupport);
}

// The area policy applies only when the ordinary glass would sample at full
// device density. Use the nominal unclipped lens (not its captured halo, shape
// union, viewport crop, or rounded allocation): paint and damage can agree
// on it even for an offscreen or fractional-positioned window.
inline constexpr double kAdaptiveGlassPixels = 1'000'000;

inline bool halvesLargeGlass(const GlassParams &glass, double scale, const base::SizeF &nominalPixels)
{
    if (!adaptiveGlassQuality() || !glass.enabled || scale <= 0
        || nominalPixels.width() <= 0 || nominalPixels.height() <= 0)
        return false;
    const double area = nominalPixels.width() * nominalPixels.height();
    const float sigma = std::max(glass.blurSigma, 0.05f) * scale;
    return std::isfinite(area) && area > kAdaptiveGlassPixels && sigma <= kMaxGlassSigma;
}

// Glass samples per output pixel until its sigma passes Skia's kMaxLinearSigma;
// the plain blur is in logical pixels. No nominal lens means the old policy.
inline float backdropQuality(const GlassParams &glass, double scale,
                             const base::SizeF &nominalPixels = {})
{
    if (!glass.enabled)
        return kPlainBlurQuality / float(scale);
    const float sigma = std::max(glass.blurSigma, 0.05f) * scale;
    float quality = 1.0f;
    while (sigma * quality > kMaxGlassSigma)
        quality /= 2;
    return halvesLargeGlass(glass, scale, nominalPixels) ? 0.5f : quality;
}

inline int backdropKernelReachAtQuality(const GlassParams &glass, double scale, float quality)
{
    const float sigma =
            (glass.enabled ? std::max(glass.blurSigma, 0.05f) : std::max(glass.plainSigma, 0.05f))
            * float(scale);
    const float scaledSigma = sigma * quality;
    return std::clamp(int(std::ceil(3.5f * scaledSigma)), 0, kGaussianMaxReach);
}

inline int backdropKernelReach(const GlassParams &glass, double scale)
{
    return backdropKernelReachAtQuality(glass, scale, backdropQuality(glass, scale));
}

// The farthest a reflecting rim reads across its glass, in logical pixels:
// glass_fragment_shader's cap on `across`.
inline constexpr int kRimReflectionReach = 160;

// In logical pixels.
struct BackdropReach {
    int shown = 0;
    int read = 0;
};

inline BackdropReach backdropReach(const GlassParams &glass, double scale,
                                   const base::SizeF &nominalPixels = {})
{
    const float quality = backdropQuality(glass, scale, nominalPixels);
    const double texel = 1 / (quality * scale);
    // A newly half-resolution capture rounds each axis up. Even a one-pixel
    // clipped axis can have actual density 1; the redo kernel uses the larger
    // of the two axes. Bound that kernel at density 1, while the logical
    // texel footprint is still bounded by the chosen half-density quality.
    // This may read/repaint extra pixels, never fewer, also if paint has to
    // use the old density (e.g. a rotated source).
    const float kernelQuality = halvesLargeGlass(glass, scale, nominalPixels) ? 1.0f : quality;
    const int reach = std::min(kGaussianMaxReach,
                               backdropKernelReachAtQuality(glass, scale, kernelQuality) + 1);
    const double bend = lensBend(glass);
    // A change shows on the edge across the glass from it.
    const bool reflects = glass.enabled && glass.rim > 0 && glass.rimStyle == GlassRim::Reflection;
    const double across = reflects ? kRimReflectionReach : 0;
    return {int(std::ceil((reach + 5) * texel + std::max(bend, across))),
            int(std::ceil((2 * reach + 4) * texel))};
}

// The items' own bends and the aura's blur reach as far.
inline BackdropReach backdropReach(const GlassParams &glass, const std::vector<BackdropItem> &items,
                                   double scale, const base::SizeF &nominalPixels = {})
{
    BackdropReach reach = backdropReach(glass, scale, nominalPixels);
    if (!glass.enabled)
        return reach;
    for (const BackdropItem &item : items) {
        if (!item.glass)
            continue;
        GlassParams own = glass;
        own.displacement = item.glass->displacement;
        own.chroma = item.glass->chroma;
        reach.shown = std::max(reach.shown, backdropReach(own, scale, nominalPixels).shown);
    }
    if (glass.auraSpread > 0 && glass.auraSigma > 0)
        reach.shown = std::max(reach.shown, int(std::ceil(3 * glass.auraSigma)) + 1);
    return reach;
}

inline base::Region physicalDamageRegion(const base::Region &damage, const OutputRenderContext &context,
                                        const base::Size &targetSize)
{
    const base::Rect target(base::Point(), targetSize);
    const base::Rect content = context.nativeContentRect.isEmpty() ? target : context.nativeContentRect;
    if (context.transform > 3 || !std::isfinite(context.scale) || context.scale <= 0)
        return target;
    // drawTextureMapped rounds a native-density texture's origin and size
    // apart, which can reach one pixel past the enclosing rect on the far side.
    const double overhang = context.scale == std::floor(context.scale) ? 0 : 1;
    std::vector<base::Rect> mapped;
    mapped.reserve(damage.rectCount());
    for (const base::Rect &rect : damage.intersected(context.logicalViewport)) {
        base::RectF local(rect.translated(-context.logicalViewport.topLeft()));
        local = base::RectF(local.topLeft() * context.scale,
                       local.size() * context.scale + base::SizeF(overhang, overhang));
        const double w = content.width(), h = content.height();
        switch (context.transform) {
        case 1:
            local = base::RectF(local.y(), h - local.x() - local.width(), local.height(), local.width());
            break;
        case 2:
            local = base::RectF(w - local.x() - local.width(), h - local.y() - local.height(),
                           local.width(), local.height());
            break;
        case 3:
            local = base::RectF(w - local.y() - local.height(), local.x(), local.height(),
                           local.width());
            break;
        }
        // Enclose after transforming; adjacent fractional edges must never lose pixels.
        mapped.push_back(local.translated(content.topLeft()).toEnclosingRect().intersected(content));
    }
    return base::Region::fromRects(mapped).intersected(target);
}

// Keep the rectangular API for callers with a single-scissor paint pass.
inline base::Rect physicalDamage(const base::Region &damage, const OutputRenderContext &context,
                                 const base::Size &targetSize)
{
    return physicalDamageRegion(damage, context, targetSize).boundingRect();
}

// Limit scissor fan-out per draw and the size of the buffer-age journal.
// Bounding is a conservative fallback chosen *before* the repaint/blur
// closure and before any EGL damage declaration or framebuffer writes.
inline constexpr size_t kMaxOutputDamageRects = 8;

inline base::Region boundedOutputDamage(base::Region damage)
{
    if (damage.rectCount() > kMaxOutputDamageRects)
        return damage.boundingRect();
    return damage;
}

inline uint64_t damagePixels(const base::Region &damage)
{
    uint64_t area = 0;
    for (const base::Rect &rect : damage)
        area += uint64_t(rect.width()) * rect.height();
    return area;
}

// None for flips.
inline std::optional<base::Rect> logicalRepaint(const base::Rect &repaint,
                                           const OutputRenderContext &context,
                                           const base::Size &targetSize)
{
    if (context.transform > 3 || !std::isfinite(context.scale) || context.scale <= 0)
        return std::nullopt;
    const base::Rect content = context.nativeContentRect.isEmpty() ? base::Rect(base::Point(), targetSize)
                                                              : context.nativeContentRect;
    base::RectF local(repaint.translated(-content.topLeft()));
    const double w = content.width(), h = content.height();
    switch (context.transform) {
    case 1:
        local = base::RectF(h - local.y() - local.height(), local.x(), local.height(), local.width());
        break;
    case 2:
        local = base::RectF(w - local.x() - local.width(), h - local.y() - local.height(),
                       local.width(), local.height());
        break;
    case 3:
        local = base::RectF(local.y(), w - local.x() - local.width(), local.height(), local.width());
        break;
    }
    local = base::RectF(local.topLeft() / context.scale, local.size() / context.scale);
    // A pixel more on every side covers the overhang and the rounding out.
    return local.toEnclosingRect()
            .adjusted(-1, -1, 1, 1)
            .translated(context.logicalViewport.topLeft());
}

inline std::optional<base::Region> logicalRepaintRegion(const base::Region &repaint,
                                                       const OutputRenderContext &context,
                                                       const base::Size &targetSize)
{
    if (context.transform > 3 || !std::isfinite(context.scale) || context.scale <= 0)
        return std::nullopt;
    std::vector<base::Rect> mapped;
    mapped.reserve(repaint.rectCount());
    for (const base::Rect &rect : repaint) {
        const auto logical = logicalRepaint(rect, context, targetSize);
        if (logical)
            mapped.push_back(*logical);
    }
    return base::Region::fromRects(mapped);
}

// A blur reads all of `samples`, and outside the repaint the target holds a
// finished frame, so a repaint reaching a region takes in all of it.
inline base::Rect coverSamples(base::Rect repaint, const std::vector<base::Rect> &samples)
{
    for (bool grown = true; grown && !repaint.isEmpty();) {
        grown = false;
        for (const base::Rect &sampled : samples) {
            if (repaint.intersects(sampled) && !repaint.contains(sampled)) {
                repaint = repaint.united(sampled);
                grown = true;
            }
        }
    }
    return repaint;
}

inline base::Rect coverSamples(const base::Rect &repaint, const std::vector<base::Rect> &samples,
                          const OutputRenderContext &context, const base::Size &targetSize)
{
    std::vector<base::Rect> physical;
    for (const base::Rect &sampled : samples)
        physical.push_back(physicalDamage(sampled, context, targetSize));
    return coverSamples(repaint, physical);
}

class BufferDamageHistory
{
public:
    base::Region repairRegion(const base::Region &damage, int age, const base::Rect &full) const
    {
        if (age <= 0 || size_t(age - 1) > m_history.size())
            return full;
        base::Region result = damage;
        for (int i = 0; i < age - 1; ++i)
            result += m_history[i];
        return result.intersected(full);
    }

    base::Rect repair(const base::Rect &damage, int age, const base::Rect &full) const
    {
        return repairRegion(damage, age, full).boundingRect();
    }

    void presented(const base::Region &damage)
    {
        m_history.push_front(damage);
        if (m_history.size() > 16)
            m_history.pop_back();
    }

    void reset() { m_history.clear(); }

private:
    std::deque<base::Region> m_history;
};

struct OutputDamagePlan {
    base::Region damage; // Pixels changed since the previous image, sent to swap/history.
    base::Region repaint; // Includes old-buffer repair; actual pixels written this frame.
};

// BackdropFilter still captures and composites under a single scissor.
// Choose that conservative path up front even for a retained backdrop with
// no current sample reads. The actual content and EGL repair then agree.
inline OutputDamagePlan outputDamagePlan(const BufferDamageHistory &history,
                                         const base::Region &logicalDamage,
                                         const std::vector<base::Rect> &samples,
                                         const OutputRenderContext &context,
                                         const base::Size &size, int age, bool valid,
                                         bool singleScissor)
{
    const base::Rect full(base::Point(), size);
    OutputDamagePlan plan;
    plan.damage = valid ? boundedOutputDamage(physicalDamageRegion(boundedOutputDamage(logicalDamage),
                                                                     context, size))
                        : base::Region(full);
    const bool rectangular = singleScissor || !samples.empty();
    // Match the established single-scissor damage contract for effects
    // whose final writes are not independently tracked. Still do not put
    // older buffer repair or the expanded sample closure into swap history.
    if (rectangular)
        plan.damage = plan.damage.boundingRect();
    plan.repaint = boundedOutputDamage(history.repairRegion(plan.damage, valid ? age : 0, full));
    if (rectangular)
        plan.repaint = coverSamples(plan.repaint.boundingRect(), samples, context, size);
    return plan;
}

} // namespace cutefish::render
