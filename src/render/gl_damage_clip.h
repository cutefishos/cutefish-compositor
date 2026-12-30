// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <GLES3/gl3.h>
#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include "base/region.h"

namespace cutefish::render {

// The position shaders pass the already transformed vertices through to
// gl_Position with w=1. Bound the submitted geometry in the actual native
// viewport, including pixel alignment, rotation and a rasterization fringe.
// Unknown positions cannot prove that a scissor would be wasted.
inline std::optional<base::Rect> primitiveBounds(std::span<const float> vertices,
                                                 const base::Rect &viewport)
{
    if (vertices.empty() || vertices.size() % 2 || viewport.isEmpty())
        return std::nullopt;
    double left = 1, right = -1, bottom = 1, top = -1;
    for (size_t i = 0; i < vertices.size(); i += 2) {
        if (!std::isfinite(vertices[i]) || !std::isfinite(vertices[i + 1]))
            return std::nullopt;
        double x = std::clamp(double(vertices[i]), -1.0, 1.0);
        double y = std::clamp(double(vertices[i + 1]), -1.0, 1.0);
        left = std::min(left, x);
        right = std::max(right, x);
        bottom = std::min(bottom, y);
        top = std::max(top, y);
    }
    const int l = std::max(0, int(std::floor((left + 1) * viewport.width() / 2)) - 1);
    const int r = int(std::min(double(viewport.width()), std::ceil((right + 1) * viewport.width() / 2) + 1));
    const int t = std::max(0, int(std::floor((1 - top) * viewport.height() / 2)) - 1);
    const int b = int(std::min(double(viewport.height()), std::ceil((1 - bottom) * viewport.height() / 2) + 1));
    return base::Rect(viewport.x() + l, viewport.y() + t, r - l, b - t);
}

// The output pass keeps its enclosing scissor enabled for GL state restore.
// GLES has one scissor: execute a primitive over each disjoint, canonical
// physical rect without traversing the scene again. Restoring the enclosing
// box is necessary for any nested pass to save/restore the same GL state.
template <typename Draw>
void paintDamageRects(const base::Region &damage, int height, Draw &&draw,
                      const std::optional<base::Rect> &primitive = std::nullopt)
{
    bool painted = false;
    for (const auto &rect : damage) {
        if (primitive && !primitive->intersects(rect))
            continue;
        painted = true;
        glScissor(rect.x(), height - rect.bottom(), rect.width(), rect.height());
        draw();
    }
    if (!painted)
        return;
    const auto bounds = damage.boundingRect();
    glScissor(bounds.x(), height - bounds.bottom(), bounds.width(), bounds.height());
}

// A final effect can restrict the output bounds further (e.g. each glass
// item's clip). In that case intersect and restore that *actual* scissor,
// rather than widening it to our output bounds. Capture/filter passes use
// their own framebuffer and do not call this.
template <typename Draw>
void paintDamageRectsWithinScissor(const base::Region &damage, int height, Draw &&draw)
{
    GLint saved[4];
    glGetIntegerv(GL_SCISSOR_BOX, saved);
    const base::Rect clip(saved[0], saved[1], saved[2], saved[3]);
    for (const auto &rect : damage) {
        const auto clipped = clip.intersected({rect.x(), height - rect.bottom(), rect.width(), rect.height()});
        if (clipped.isEmpty())
            continue;
        glScissor(clipped.x(), clipped.y(), clipped.width(), clipped.height());
        draw();
    }
    glScissor(saved[0], saved[1], saved[2], saved[3]);
}

} // namespace cutefish::render
