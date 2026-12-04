// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "render/glass.h"
#include "render/output_render_context.h"
#include <algorithm>
#include <cmath>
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

// Glass samples per output pixel until its sigma passes Skia's kMaxLinearSigma;
// the plain blur is in logical pixels.
inline float backdropQuality(const GlassParams &glass, double scale)
{
    if (!glass.enabled)
        return kPlainBlurQuality / float(scale);
    const float sigma = std::max(glass.blurSigma, 0.05f) * scale;
    float quality = 1.0f;
    while (sigma * quality > kMaxGlassSigma)
        quality /= 2;
    return quality;
}

inline int backdropKernelReach(const GlassParams &glass, double scale)
{
    const float sigma =
            (glass.enabled ? std::max(glass.blurSigma, 0.05f) : std::max(glass.plainSigma, 0.05f))
            * float(scale);
    const float scaledSigma = sigma * backdropQuality(glass, scale);
    return std::clamp(int(std::ceil(3.5f * scaledSigma)), 0, kGaussianMaxReach);
}

// In logical pixels.
struct BackdropReach {
    int shown = 0;
    int read = 0;
};

inline BackdropReach backdropReach(const GlassParams &glass, double scale)
{
    const double texel = 1 / (backdropQuality(glass, scale) * scale);
    const int reach = std::min(kGaussianMaxReach, backdropKernelReach(glass, scale) + 1);
    const double bend = glass.enabled
            ? glass.displacement / 0.45 * (1 + std::clamp(glass.chroma, 0.0f, 1.0f))
            : 0;
    return {int(std::ceil((reach + 5) * texel + bend)),
            int(std::ceil((2 * reach + 4) * texel))};
}

// Map a non-empty rectangle already clipped to the logical viewport.
inline base::Rect physicalDamageRect(const base::Rect &rect, const OutputRenderContext &context,
                                     const base::Rect &content, double overhang)
{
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
    return local.translated(content.topLeft()).toEnclosingRect().intersected(content);
}

inline base::Rect physicalDamage(const base::Rect &damage, const OutputRenderContext &context,
                                 const base::Size &targetSize)
{
    const base::Rect target(base::Point(), targetSize);
    if (context.transform > 3 || context.scale <= 0)
        return target;
    const base::Rect clipped = damage.intersected(context.logicalViewport);
    if (clipped.isEmpty())
        return {};
    const base::Rect content = context.nativeContentRect.isEmpty() ? target : context.nativeContentRect;
    // Native-density draws can round one pixel past the enclosing far edge.
    const double overhang = context.scale == std::floor(context.scale) ? 0 : 1;
    return physicalDamageRect(clipped, context, content, overhang).intersected(target);
}

inline base::Rect physicalDamage(const base::Region &damage, const OutputRenderContext &context,
                                 const base::Size &targetSize)
{
    const base::Rect target(base::Point(), targetSize);
    const base::Rect content = context.nativeContentRect.isEmpty() ? target : context.nativeContentRect;
    if (context.transform > 3 || context.scale <= 0)
        return target;
    const double overhang = context.scale == std::floor(context.scale) ? 0 : 1;
    // Only the enclosing rectangle is consumed. Keep each mapped rectangle's
    // clipping and rounding, without constructing its full pixel-set union.
    base::Rect result;
    for (const base::Rect &rect : damage.intersected(context.logicalViewport))
        result = result.united(physicalDamageRect(rect, context, content, overhang));
    return result.intersected(target);
}

// None for flips.
inline std::optional<base::Rect> logicalRepaint(const base::Rect &repaint,
                                           const OutputRenderContext &context,
                                           const base::Size &targetSize)
{
    if (context.transform > 3 || context.scale <= 0)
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
    base::Rect repair(const base::Rect &damage, int age, const base::Rect &full) const
    {
        if (age <= 0 || size_t(age - 1) > m_history.size())
            return full;
        base::Rect result = damage;
        for (int i = 0; i < age - 1; ++i)
            result = result.united(m_history[i]);
        return result.intersected(full);
    }

    void presented(const base::Rect &damage)
    {
        m_history.push_front(damage);
        if (m_history.size() > 16)
            m_history.pop_back();
    }

    void reset() { m_history.clear(); }

private:
    std::deque<base::Rect> m_history;
};

} // namespace cutefish::render
