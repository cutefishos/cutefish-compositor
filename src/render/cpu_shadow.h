// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <vector>

#include "base/geometry.h"
#include "render/renderer.h"
#include "ui/bitmap.h"

namespace cutefish::render {

// A rounded box and the Gaussian lobes it casts, in the pixels of the image,
// for the CPU to draw while the GPU does something else.
struct CpuShadowJob {
    base::Size size;
    std::vector<ShadowLobe> lobes;
    base::Rect box; // The caster inside the image.
    double radius = 0;
    bool continuous = false; // The session's corner style when the job was made.
    bool roundTopLeft = true;
    bool roundTopRight = true;
    bool roundBottomLeft = true;
    bool roundBottomRight = true;
};

// What Renderer::renderShadow() draws for the same arguments: black lobes,
// each a separable Gaussian cut at three sigma, source-over one another, with
// the caster's own coverage cut back out. Premultiplied RGBA8888, so only the
// alpha carries anything. Touches no GL and no scene: safe on any thread.
ui::Bitmap renderCpuShadow(const CpuShadowJob &job);

} // namespace cutefish::render
