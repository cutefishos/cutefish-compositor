// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_SHELL_SHELL_GLASS_H_
#define CUTEFISH_SHELL_SHELL_GLASS_H_

#include "render/glass_material.h"

namespace cutefish::shell {

// Where a piece of the shell's glass sits; a new look is a new role here.
enum class GlassRole {
    // The dock, under its own Dock/GlassTint: a steeper lip, fainter edge
    // lines and a faint wash of white or black.
    Dock,
    // Panels hung from the menu bar: a soft blur under the appearance's tint,
    // the lens without edge lines.
    Panel,
    // The Control Center's modules and the key popups: dark in any appearance.
    Module,
    // A held slider's knob: only a lens.
    Knob,
};

// The role's glass for `shape` in the current appearance, rounded as it
// crosses the wire; `tint` is the dock's.
render::GlassParams shellGlass(GlassRole role, const render::GlassShape &shape,
                               double tint = render::kDefaultGlassTint);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_SHELL_GLASS_H_
