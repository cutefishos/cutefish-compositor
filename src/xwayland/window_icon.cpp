// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "xwayland/window_icon.h"

#include <algorithm>
#include <optional>

namespace cutefish::xwayland {

namespace {

constexpr uint32_t kMaxSide = 1024;

struct Image {
    size_t offset;
    int width;
    int height;
};

uint32_t premultiplied(uint32_t argb)
{
    const uint32_t alpha = argb >> 24;
    const auto channel = [alpha](uint32_t value) {
        return (value * alpha + 127) / 255;
    };
    return alpha << 24 | channel((argb >> 16) & 0xff) << 16 | channel((argb >> 8) & 0xff) << 8
            | channel(argb & 0xff);
}

} // namespace

ui::Bitmap netWmIcon(std::span<const uint32_t> words, int pixels)
{
    std::optional<Image> best;
    size_t at = 0;
    while (words.size() - at >= 2) {
        const uint32_t width = words[at];
        const uint32_t height = words[at + 1];
        if (!width || !height || width > kMaxSide || height > kMaxSide)
            break;
        const size_t area = size_t(width) * height;
        if (words.size() - at - 2 < area)
            break;
        const Image image {at + 2, int(width), int(height)};
        const int side = std::min(image.width, image.height);
        if (!best) {
            best = image;
        } else {
            const int bestSide = std::min(best->width, best->height);
            if (bestSide < pixels ? side > bestSide : side >= pixels && side < bestSide)
                best = image;
        }
        at += 2 + area;
    }
    if (!best)
        return {};

    ui::Bitmap bitmap(best->width, best->height, ui::Bitmap::Format::Argb32Premultiplied);
    if (bitmap.isNull())
        return {};
    const uint32_t *source = words.data() + best->offset;
    for (int y = 0; y < best->height; ++y) {
        for (int x = 0; x < best->width; ++x)
            bitmap.setPixel(x, y, premultiplied(*source++));
    }
    return bitmap;
}

} // namespace cutefish::xwayland
