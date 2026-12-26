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
#include "core/color_description.h"

namespace cutefish::render {

struct OutputRenderContext {
    std::string outputId;
    base::Rect logicalViewport;
    base::Size nativeTargetSize;
    double scale = 1;
    uint32_t transform = 0;
    uint64_t frame = 0;
    base::Rect nativeContentRect;
    core::ColorDescription colorDescription = core::ColorDescription::srgb();
};

} // namespace cutefish::render
