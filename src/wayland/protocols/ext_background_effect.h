// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_WAYLAND_EXT_BACKGROUND_EFFECT_H_
#define CUTEFISH_WAYLAND_EXT_BACKGROUND_EFFECT_H_

struct wl_display;
struct wl_global;

namespace cutefish::wayland {

// ext_background_effect_manager_v1: blur behind a surface region.
wl_global *createBackgroundEffectGlobal(wl_display *display);

} // namespace cutefish::wayland

#endif
