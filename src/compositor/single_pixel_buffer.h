// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include <array>
#include <cstdint>
#include <limits>

#include "compositor/buffer.h"

namespace cutefish::compositor {

// A wl_buffer made from immutable, already premultiplied RGBA components.
// The normal 8-bit texture path can represent these without a shared-memory
// pool, imported texture or additional renderer feature.
class SinglePixelBuffer final : public Buffer
{
public:
    SinglePixelBuffer(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
        : m_pixels {channel(r), channel(g), channel(b), channel(a)}
        , m_format(a == kMax ? render::PixelFormat::Rgbx8888 : render::PixelFormat::Rgba8888)
    {
    }

    base::Size size() const override { return {1, 1}; }
    render::PixelFormat format() const override { return m_format; }
    const uint8_t *pixels() const override { return m_pixels.data(); }
    int stride() const override { return 4; }
    bool retainsClientStorage() const override { return false; }

private:
    static constexpr uint32_t kMax = std::numeric_limits<uint32_t>::max();

    // Round the normalized uint32 value to the existing texture's precision.
    // Widen first to avoid overflow at the top of the range.
    static constexpr uint8_t channel(uint32_t value)
    {
        return uint8_t((uint64_t(value) * 255 + kMax / 2) / kMax);
    }

    const std::array<uint8_t, 4> m_pixels;
    const render::PixelFormat m_format;
};

} // namespace cutefish::compositor
