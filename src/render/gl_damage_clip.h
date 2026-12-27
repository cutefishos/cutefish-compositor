// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <GLES3/gl3.h>
#include "base/region.h"

namespace cutefish::render {

// The output pass keeps its enclosing scissor enabled for GL state restore.
// GLES has one scissor: execute a primitive over each disjoint, canonical
// physical rect without traversing the scene again. Restoring the enclosing
// box is necessary for any nested pass to save/restore the same GL state.
template <typename Draw>
void paintDamageRects(const base::Region &damage, int height, Draw &&draw)
{
    for (const auto &rect : damage) {
        glScissor(rect.x(), height - rect.bottom(), rect.width(), rect.height());
        draw();
    }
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
