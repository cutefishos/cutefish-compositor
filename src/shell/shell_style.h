// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_SHELL_STYLE_H_
#define CUTEFISH_SHELL_SHELL_STYLE_H_

#include <cstdint>

#include "core/look.h"
#include "render/glass.h"

namespace cutefish::shell {

enum class ShellComponent {
    DockTooltip,
    MenubarPanel,
    ControlCenter,
    Osd,
};

// The active look's styles; the shell sets them from its theme.
const ShellStyle &shellStyle();
void setShellStyle(const ShellStyle &style);
// Counts the styles set, for caches of what a style decides.
uint64_t shellStyleGeneration();

// The look's material over a component's built-in glass, where it sets a
// value; under Reduce Transparency the built-in glass stays.
render::GlassParams componentGlass(ShellComponent component, const render::GlassParams &builtIn, bool dark);
// A separate Control Center module's glass: the look's module material over
// the Control Center's own.
render::GlassParams moduleGlass(const render::GlassParams &builtIn, bool dark);
// The media module's: the look's media material over that.
render::GlassParams mediaGlass(const render::GlassParams &builtIn, bool dark);
render::GlassRim glassRim(RimStyle style);
double componentRadius(ShellComponent component, double builtIn);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_SHELL_STYLE_H_
