// Copyright 2016 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/display/root_window_transformers.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#pragma once

#include <cstdint>

#include <string>
#include "base/geometry.h"

namespace cutefish::render {

struct OutputRenderContext {
    std::string outputId;
    base::Rect logicalViewport;
    base::Size nativeTargetSize;
    double scale = 1;
    uint32_t transform = 0;
    uint64_t frame = 0;
    base::Rect nativeContentRect;
    // The single system-cursor node supplied by this output's exact native
    // cursor plan. Zero includes it in ordinary GPU composition.
    uint64_t nativeCursorNode = 0;
    // Identifies a GPU paint attempt independently of the logical frame
    // token, which must survive a rejected hardware-plane selection.
    uint64_t captureAttempt = 0;
};

} // namespace cutefish::render
