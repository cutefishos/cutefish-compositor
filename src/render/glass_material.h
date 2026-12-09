// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_RENDER_GLASS_MATERIAL_H_
#define CUTEFISH_RENDER_GLASS_MATERIAL_H_

#include "render/glass.h"

namespace cutefish::render {

// The size of the glass in logical pixels: larger glass is made thicker,
// with a wider lip that bends light further and a little more frost.
struct GlassShape {
    double width = 0;
    double height = 0;
};

enum class GlassStyle {
    // Frosted and tinted, for glass that carries text or controls; under
    // Reduce Transparency (opaqueBackdrop()) a frosted solid.
    Regular,
    // Only the lens and its rim, unblurred and untinted in any appearance.
    Clear,
};

inline constexpr double kDefaultGlassTint = 0.5;

// A value at `tint` that is `clear`, `middle` and `tinted` at 0, 0.5 and 1,
// changing along the tint as the material does.
double glassTintBlend(double tint, double clear, double middle, double tinted);

// `tint` runs from 0 (clear) through 0.5 to 1 (filled in); Clear ignores it.
GlassParams glassMaterial(const GlassShape &shape, GlassStyle style, bool darkMode,
                          double tint = kDefaultGlassTint);

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_GLASS_MATERIAL_H_
