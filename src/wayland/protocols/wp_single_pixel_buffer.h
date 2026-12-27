// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include <wayland-server-core.h>

namespace cutefish::wayland {

wl_global *createSinglePixelBufferManagerGlobal(wl_display *display);

} // namespace cutefish::wayland
