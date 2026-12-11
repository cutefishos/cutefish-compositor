// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

struct wl_display;
struct wl_global;

namespace cutefish::compositor {
class Compositor;
}

namespace cutefish::wayland {

wl_global *createColorManagerGlobal(wl_display *display, compositor::Compositor *compositor);

} // namespace cutefish::wayland
