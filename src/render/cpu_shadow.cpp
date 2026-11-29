// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/cpu_shadow.h"

#include <algorithm>
#include <cmath>

namespace cutefish::render {

namespace {

// The caster's coverage, one float a pixel. Square corners are the box's own.
std::vector<float> coverageOf(const CpuShadowJob &job)
{
    const int width = job.size.width();
    const int height = job.size.height();
    std::vector<float> mask(size_t(width) * height, 0.0f);
    const double halfW = job.box.width() / 2.0;
    const double halfH = job.box.height() / 2.0;
    const double centerX = job.box.x() + halfW;
    const double centerY = job.box.y() + halfH;
    // The continuous style is a global flag; the distance reads it, so the job
    // is only exact while the session's style has not changed since it began.
    const double rx = std::min(job.continuous ? job.radius * 1.5 : job.radius, halfW);
    const double ry = std::min(job.continuous ? job.radius * 1.5 : job.radius, halfH);
    for (int y = std::max(job.box.y(), 0); y < std::min(job.box.y() + job.box.height(), height); ++y) {
        for (int x = std::max(job.box.x(), 0); x < std::min(job.box.x() + job.box.width(), width); ++x) {
            const double dx = x + 0.5 - centerX;
            const double dy = y + 0.5 - centerY;
            const bool left = dx < 0;
            const bool top = dy < 0;
            const bool rounded = top ? (left ? job.roundTopLeft : job.roundTopRight)
                                     : (left ? job.roundBottomLeft : job.roundBottomRight);
            const double ex = std::abs(dx) - halfW;
            const double ey = std::abs(dy) - halfH;
            double distance = std::max(ex, ey);
            if (rounded && rx > 0 && ry > 0 && ex + rx > 0 && ey + ry > 0) {
                const double qx = (ex + rx) / rx;
                const double qy = (ey + ry) / ry;
                if (!job.continuous) {
                    const double l = std::hypot(qx, qy);
                    distance = (l - 1) * l / std::hypot(qx / rx, qy / ry);
                } else {
                    const double l = std::cbrt(qx * qx * qx + qy * qy * qy);
                    distance = (l - 1) * l * l / std::hypot(qx * qx / rx, qy * qy / ry);
                }
            }
            mask[size_t(y) * width + x] = float(std::clamp(0.5 - distance, 0.0, 1.0));
        }
    }
    return mask;
}

std::vector<float> kernelFor(float sigma)
{
    const int reach = int(std::ceil(3 * sigma));
    std::vector<float> kernel(size_t(2 * reach + 1));
    float sum = 0;
    for (int i = -reach; i <= reach; ++i) {
        kernel[size_t(i + reach)] = std::exp(-float(i * i) / (2 * sigma * sigma));
        sum += kernel[size_t(i + reach)];
    }
    for (float &weight : kernel)
        weight /= sum;
    return kernel;
}

// `source` convolved along one axis, nothing beyond the image.
std::vector<float> convolve(const std::vector<float> &source, int width, int height,
                            const std::vector<float> &kernel, bool horizontal)
{
    const int reach = int(kernel.size() / 2);
    std::vector<float> result(source.size(), 0.0f);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float sum = 0;
            for (int k = -reach; k <= reach; ++k) {
                const int sx = horizontal ? x + k : x;
                const int sy = horizontal ? y : y + k;
                if (sx < 0 || sx >= width || sy < 0 || sy >= height)
                    continue;
                sum += source[size_t(sy) * width + sx] * kernel[size_t(k + reach)];
            }
            result[size_t(y) * width + x] = sum;
        }
    }
    return result;
}

} // namespace

ui::Bitmap renderCpuShadow(const CpuShadowJob &job)
{
    const int width = job.size.width();
    const int height = job.size.height();
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || job.lobes.empty())
        return {};
    const std::vector<float> mask = coverageOf(job);

    std::vector<float> alpha(mask.size(), 0.0f);
    for (const ShadowLobe &lobe : job.lobes) {
        std::vector<float> blurred;
        if (lobe.sigma > 0.01f) {
            const std::vector<float> kernel = kernelFor(lobe.sigma);
            blurred = convolve(convolve(mask, width, height, kernel, true), width, height, kernel, false);
        } else {
            blurred = mask;
        }
        // The lobe lands `offset` away; source-over what is already there.
        for (int y = 0; y < height; ++y) {
            const int sy = y - lobe.offset.y();
            if (sy < 0 || sy >= height)
                continue;
            for (int x = 0; x < width; ++x) {
                const int sx = x - lobe.offset.x();
                if (sx < 0 || sx >= width)
                    continue;
                const float source = blurred[size_t(sy) * width + sx] * lobe.opacity;
                float &destination = alpha[size_t(y) * width + x];
                destination = source + destination * (1 - source);
            }
        }
    }

    ui::Bitmap image(width, height, ui::Bitmap::Format::Rgba8888Premultiplied);
    if (image.isNull())
        return {};
    for (int y = 0; y < height; ++y) {
        uint8_t *line = image.scanLine(y);
        for (int x = 0; x < width; ++x) {
            // The outer style: nothing of the shadow shows where the caster is.
            const float value = alpha[size_t(y) * width + x] * (1 - mask[size_t(y) * width + x]);
            line[x * 4 + 0] = 0;
            line[x * 4 + 1] = 0;
            line[x * 4 + 2] = 0;
            line[x * 4 + 3] = uint8_t(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    return image;
}

} // namespace cutefish::render
