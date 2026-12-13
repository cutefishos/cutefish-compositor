// Copyright 2012 The Chromium Authors
// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/gfx/shadow_value.cc
//           chromium/src/ui/compositor_extra/{shadow,decoration_util}.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_DECORATION_SHADOW_H_
#define CUTEFISH_DECORATION_SHADOW_H_

#include <array>
#include <memory>
#include <string>

#include <functional>
#include <memory>
#include <optional>

#include "base/geometry.h"
#include "render/cpu_shadow.h"
#include "decoration/raster.h"
#include "ui/path.h"

namespace cutefish::decoration {

struct ShadowLayer {
    float sigma = 0; // Gaussian standard deviation, logical px.
    base::Point offset; // Logical px, positive down/right.
    float opacity = 0;
};

using ShadowStyle = std::array<ShadowLayer, 3>;

class ShadowGeometry
{
public:
    // Larger corners cast this one, so the corner assets stay small.
    static constexpr int kMaxRadius = 72;

    // A non-empty `silhouette`, window-local, replaces the rounded rectangle.
    ShadowGeometry(const base::Size &windowSize, int radius, const ShadowStyle &style,
                   int rasterScale = 1, const Corners &corners = Corners::all(),
                   const ui::Path &silhouette = {});

    base::Rect paintBounds() const;

    const std::array<base::Rect, 9> &targets() const { return m_targets; }

    const std::array<base::Rect, 9> &sources() const { return m_sources; }

    base::Size rasterSize() const { return m_rasterSize; }

    base::Size canonicalSize() const { return m_canonicalSize; }

    base::Insets margins() const { return m_margins; }

    std::string key() const;
    // Null where it cannot draw one.
    std::unique_ptr<render::Texture> render(render::Renderer &renderer) const;
    // The same image for the CPU to make, or nothing for a silhouette the CPU
    // does not draw (a client's own path) or a style with no visible lobe.
    std::optional<render::CpuShadowJob> cpuJob() const;

private:
    base::Size m_windowSize;
    base::Size m_canonicalSize;
    base::Size m_rasterSize;
    int m_radius = 0;
    int m_scale = 1;
    Corners m_corners;
    ShadowStyle m_style;
    ui::Path m_silhouette;
    // Window-local.
    base::Point m_stretchBegin;
    base::Point m_stretchEnd;
    base::Insets m_margins;
    std::array<base::Rect, 9> m_targets;
    std::array<base::Rect, 9> m_sources;
};

// Who to call back when a shadow made by the CPU is ready: the frame that asked
// for it is drawn without, and `ready` repaints it. Left empty, the GPU draws
// the shadow in the frame, as it always did.
// `animated` asks for the same without a callback, from a caller whose next
// frame is coming anyway; paintStretchedShadow() then says it had to go
// without, so the caller can draw another size in its place.
struct ShadowWait {
    std::weak_ptr<void> owner;
    std::function<void()> ready;
    bool animated = false;
};

void paintShadow(render::Renderer &renderer, const ShadowGeometry &geometry,
                 const base::Point &position, float opacity = 1, const base::PointF &snap = {},
                 const ShadowWait &wait = {});

// `geometry` stretched over `window`, a window near its size: one texture
// stands in for many sizes in a frame of motion.
// False when `wait` asked for a shadow the CPU is still making and nothing was
// drawn; true otherwise, also where there was nothing to draw.
bool paintStretchedShadow(render::Renderer &renderer, const ShadowGeometry &geometry,
                          const base::Rect &window, float opacity = 1, const ShadowWait &wait = {});

} // namespace cutefish::decoration

#endif // CUTEFISH_DECORATION_SHADOW_H_
