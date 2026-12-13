// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <span>

#include "ui/bitmap.h"

namespace cutefish::xwayland {

// The image of a _NET_WM_ICON value that best fills `pixels` square: the
// smallest at least that large, else the largest. Null when it holds none.
ui::Bitmap netWmIcon(std::span<const uint32_t> words, int pixels);

} // namespace cutefish::xwayland
