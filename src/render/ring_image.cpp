// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/ring_image.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "render/renderer_choice.h"

namespace cutefish::render {

namespace {

struct Vec {
    double x = 0;
    double y = 0;
};

struct Shape {
    double x = 0, y = 0, w = 0, h = 0; // bounds
    double radius = 0;
    bool continuous = false;
};

// cornerExtent() of the shader.
Vec cornerExtent(const Shape &s, double radius, Vec half)
{
    const double k = s.continuous ? 1.5 : 1.0;
    return {std::clamp(radius * k, 0.0, half.x), std::clamp(radius * k, 0.0, half.y)};
}

// roundedDistance() of the shader.
double roundedDistance(const Shape &s, Vec p)
{
    const Vec half {s.w * 0.5, s.h * 0.5};
    const Vec r = cornerExtent(s, s.radius, half);
    const Vec edge {std::abs(p.x - s.x - half.x) - half.x, std::abs(p.y - s.y - half.y) - half.y};
    const Vec d {edge.x + r.x, edge.y + r.y};
    if (std::min(r.x, r.y) <= 0.0 || std::min(d.x, d.y) <= 0.0)
        return std::max(edge.x, edge.y);
    const Vec q {d.x / r.x, d.y / r.y};
    if (!s.continuous) {
        const double l = std::hypot(q.x, q.y);
        return (l - 1.0) * l / std::hypot(q.x / r.x, q.y / r.y);
    }
    const double l = std::cbrt(q.x * q.x * q.x + q.y * q.y * q.y);
    return (l - 1.0) * l * l / std::hypot(q.x * q.x / r.x, q.y * q.y / r.y);
}

// tangentCoverage() of the shader.
double tangentCoverage(const Shape &s, Vec p, double inset, double pixelSize)
{
    const Vec half {s.w * 0.5, s.h * 0.5};
    const Vec r = cornerExtent(s, s.radius, half);
    const Vec edge {std::abs(p.x - s.x - half.x) - half.x, std::abs(p.y - s.y - half.y) - half.y};
    const Vec corner {edge.x + r.x, edge.y + r.y};
    Vec normal = edge.x > edge.y ? Vec {1.0, 0.0} : Vec {0.0, 1.0};
    if (std::min(r.x, r.y) > 0.0 && std::min(corner.x, corner.y) > 0.0) {
        const Vec q {corner.x / r.x, corner.y / r.y};
        Vec n = s.continuous ? Vec {q.x * q.x / r.x, q.y * q.y / r.y} : Vec {q.x / r.x, q.y / r.y};
        const double length = std::hypot(n.x, n.y);
        normal = length > 0 ? Vec {n.x / length, n.y / length} : normal;
    }
    const double t = -roundedDistance(s, p) - inset;
    const Vec extent {std::abs(normal.x) * (0.5 * pixelSize), std::abs(normal.y) * (0.5 * pixelSize)};
    const double a = std::max(extent.x, extent.y);
    const double b = std::min(extent.x, extent.y);
    if (b < 0.001)
        return std::clamp(0.5 + t / (2.0 * a), 0.0, 1.0);
    const double u = std::abs(t);
    if (u >= a + b)
        return t > 0.0 ? 1.0 : 0.0;
    if (u <= a - b)
        return 0.5 + t / (2.0 * a);
    const double tail = (a + b - u) * (a + b - u) / (8.0 * a * b);
    return t > 0.0 ? 1.0 - tail : tail;
}

// roundedCoverage() of the shader.
double roundedCoverage(const Shape &s, Vec p, double inset)
{
    const double distance = roundedDistance(s, p) + inset;
    if (distance < -1.0)
        return 1.0;
    if (distance > 1.0)
        return 0.0;
    const Vec half {s.w * 0.5, s.h * 0.5};
    const Vec r = cornerExtent(s, s.radius, half);
    const Vec corner {std::abs(p.x - s.x - half.x) - half.x + r.x,
                      std::abs(p.y - s.y - half.y) - half.y + r.y};
    if (std::min(r.x, r.y) <= 0.0 || std::min(corner.x, corner.y) < -0.5)
        return tangentCoverage(s, p, inset, 1.0);
    return 0.25
            * (tangentCoverage(s, {p.x - 0.25, p.y - 0.25}, inset, 0.5)
               + tangentCoverage(s, {p.x + 0.25, p.y - 0.25}, inset, 0.5)
               + tangentCoverage(s, {p.x - 0.25, p.y + 0.25}, inset, 0.5)
               + tangentCoverage(s, {p.x + 0.25, p.y + 0.25}, inset, 0.5));
}

// windowCoverage() with a ring: inside the shape, less inside it by the width.
double ringCoverage(const Shape &s, Vec p, double width)
{
    return std::clamp(roundedCoverage(s, p, 0.0) - roundedCoverage(s, p, width), 0.0, 1.0);
}

} // namespace

bool ringImagesEnabled()
{
    static const bool on = [] {
        if (!hybridEnabled() || safeMode())
            return false;
        const char *choice = std::getenv("CUTEFISH_RING");
        return !(choice && std::strcmp(choice, "gpu") == 0);
    }();
    return on;
}

int ringCornerSize(double radius, int widthPx)
{
    // The cubic corners reach furthest, 1.5 radii; one more pixel for the
    // straight run the edge pieces are cut from.
    // The edge pieces are 2 * width deep and must not overlap the corners.
    return std::max(int(std::ceil(1.5 * (radius + widthPx))) + 1, 2 * widthPx + 1);
}

ui::Bitmap renderRingImage(int size, double radius, int widthPx, bool continuous,
                           const Color &outline, const Color &highlight)
{
    if (size <= 0 || size > 512 || widthPx <= 0)
        return {};
    ui::Bitmap image(size, size, ui::Bitmap::Format::Rgba8888Premultiplied);
    if (image.isNull())
        return {};
    const double width = widthPx;
    const Shape outer {0, 0, double(size), double(size), radius + width, continuous};
    const Shape inner {width, width, size - 2 * width, size - 2 * width, radius, continuous};
    for (int y = 0; y < size; ++y) {
        uint8_t *line = image.scanLine(y);
        for (int x = 0; x < size; ++x) {
            const Vec p {x + 0.5, y + 0.5};
            // The outline first, the highlight over it, as the two draws blend.
            const double o = ringCoverage(outer, p, width) * outline.a;
            const double h = highlight.a > 0 ? ringCoverage(inner, p, width) * highlight.a : 0.0;
            const double alpha = h + o * (1 - h);
            const double r = highlight.r * h + outline.r * o * (1 - h);
            const double g = highlight.g * h + outline.g * o * (1 - h);
            const double b = highlight.b * h + outline.b * o * (1 - h);
            const auto byte = [](double v) { return uint8_t(std::clamp(v, 0.0, 1.0) * 255.0 + 0.5); };
            line[x * 4 + 0] = byte(r);
            line[x * 4 + 1] = byte(g);
            line[x * 4 + 2] = byte(b);
            line[x * 4 + 3] = byte(alpha);
        }
    }
    return image;
}

} // namespace cutefish::render
