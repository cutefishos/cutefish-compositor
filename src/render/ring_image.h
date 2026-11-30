// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "render/renderer.h"
#include "ui/bitmap.h"

namespace cutefish::render {

// The window outline as an image, for the CPU to make once and the GPU to
// draw as eight pieces of one texture instead of two shaded rings: a square
// `size` pixels across holding the window's outer corners, with `radius`
// the corner radius of the shape inside the outline, `widthPx` the ring's
// width, all in physical pixels. The outer ring [outline] lies outside the
// inner shape and the inner ring [highlight] inside it, exactly as
// paintWindowOutline() draws them with drawRoundedOutline(), whose coverage
// (shaders/rounded_clip.glsl roundedCoverage) this follows. Premultiplied
// RGBA8888. Touches no GL: safe on any thread.
ui::Bitmap renderRingImage(int size, double radius, int widthPx, bool continuous,
                           const Color &outline, const Color &highlight);

// CUTEFISH_RING=gpu, or CUTEFISH_HYBRID=off, keeps the shaded rings.
bool ringImagesEnabled();

// The corner reach of a ring of that radius and width: the size of one
// corner piece, in pixels, and so half of the image less one.
int ringCornerSize(double radius, int widthPx);

} // namespace cutefish::render
