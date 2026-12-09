// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/shape_mask.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <vector>

#include "base/geometry.h"
#include "base/hash.h"
#include "base/strings.h"
#include "base/transform.h"
#include "ui/bitmap_painter.h"

namespace cutefish::render {

namespace {

base::AffineTransform deviceTransform(const ShapeRaster &raster)
{
    base::AffineTransform transform;
    transform.translate(raster.offset.x(), raster.offset.y());
    transform.scale(raster.scale, raster.scale);
    return transform;
}

ui::Bitmap transparentImage(const base::Size &size)
{
    return ui::Bitmap(size, ui::Bitmap::Format::Rgba8888Premultiplied);
}

constexpr ui::Color kWhite {255, 255, 255, 255};

} // namespace

ui::Color toUiColor(const Color &color)
{
    const auto channel = [](float value) {
        return uint8_t(base::roundToInt(std::clamp(value, 0.0f, 1.0f) * 255));
    };
    return {channel(color.r), channel(color.g), channel(color.b), channel(color.a)};
}

std::string shapeKey(const ui::Path &path)
{
    base::CryptographicHash hash(base::CryptographicHash::Algorithm::Sha1);
    for (const ui::Path::Element &element : path.elements()) {
        const double values[] = {double(element.type), element.x, element.y};
        hash.addData(values, sizeof(values));
    }
    hash.addData(path.fillRule() == ui::Path::FillRule::Winding ? "w" : "o");
    return base::strings::toHex(hash.result());
}

ShapeRaster ShapeRaster::covering(const base::RectF &logical, double scale, int margin)
{
    const base::Point first(int(std::floor(logical.left() * scale)) - margin,
                       int(std::floor(logical.top() * scale)) - margin);
    const base::Point last(int(std::ceil(logical.right() * scale)) + margin,
                      int(std::ceil(logical.bottom() * scale)) + margin);
    return {scale, -base::PointF(first), base::Size(last.x() - first.x(), last.y() - first.y())};
}

base::RectF ShapeRaster::target() const
{
    return base::RectF(-offset / scale, base::SizeF(size) / scale);
}

std::string ShapeRaster::key() const
{
    return std::format("{:.9g}:{}x{}:{:.9g},{:.9g}", scale, size.width(), size.height(), offset.x(),
                       offset.y());
}

ui::Bitmap rasterizeShape(const ui::Path &path, const ShapeRaster &raster)
{
    ui::Bitmap image = transparentImage(raster.size);
    ui::BitmapPainter painter(image);
    painter.setAntialiasing(true);
    painter.setTransform(deviceTransform(raster));
    painter.fillPath(path, kWhite);
    return image;
}

namespace {

constexpr double kFar = std::numeric_limits<double>::infinity();

// The lower envelope of the parabolas (q - p)^2 + f[p] (Felzenszwalb and
// Huttenlocher), keeping which p is nearest for each q.
void distanceAlong(const std::vector<double> &f, std::vector<double> &d, std::vector<int> &nearest,
                   std::vector<int> &v, std::vector<double> &z)
{
    const int n = int(f.size());
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (f[q] == kFar)
            continue;
        double s = 0;
        while (k >= 0) {
            const int p = v[k];
            s = ((f[q] + double(q) * q) - (f[p] + double(p) * p)) / (2.0 * (q - p));
            if (s > z[k])
                break;
            --k;
        }
        ++k;
        v[k] = q;
        z[k] = k == 0 ? -kFar : s;
        z[k + 1] = kFar;
    }
    if (k < 0) {
        std::fill(d.begin(), d.end(), kFar);
        std::fill(nearest.begin(), nearest.end(), -1);
        return;
    }
    int j = 0;
    for (int q = 0; q < n; ++q) {
        while (z[j + 1] < q)
            ++j;
        const int p = v[j];
        d[q] = double(q - p) * (q - p) + f[p];
        nearest[q] = p;
    }
}

} // namespace

void encodeShapeDistance(ui::Bitmap &image)
{
    const int width = image.size().width();
    const int height = image.size().height();
    if (width <= 0 || height <= 0)
        return;
    const auto alpha = [&](int x, int y) { return int(image.scanLine(y)[x * 4 + 3]); };

    // The pixels the outline passes through, and how far their centres lie
    // from it: from their coverage where it is partial, half a pixel where a
    // full pixel meets an empty one.
    std::vector<double> offset(size_t(width) * height, kFar);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int a = alpha(x, y);
            if (a > 0 && a < 255) {
                offset[size_t(y) * width + x] = 0.5 - a / 255.0;
                continue;
            }
            // Only a full pixel against an empty one: beside a partial pixel
            // the outline runs through that one instead. Past the image is
            // empty, as a shape cropped to it ends there.
            const auto differs = [&](int nx, int ny) {
                const int b = nx < 0 || ny < 0 || nx >= width || ny >= height ? 0 : alpha(nx, ny);
                return (a == 0 && b == 255) || (a == 255 && b == 0);
            };
            if (differs(x - 1, y) || differs(x + 1, y) || differs(x, y - 1) || differs(x, y + 1))
                offset[size_t(y) * width + x] = a == 0 ? 0.5 : -0.5;
        }
    }

    // Where on the outline each of them lies: back from its centre along the
    // coverage's gradient by its distance.
    std::vector<base::PointF> onOutline(size_t(width) * height);
    const auto coverageAt = [&](int x, int y) {
        return alpha(std::clamp(x, 0, width - 1), std::clamp(y, 0, height - 1)) / 255.0;
    };
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const double edge = offset[size_t(y) * width + x];
            if (edge == kFar)
                continue;
            // Outward: towards less coverage.
            double nx = coverageAt(x - 1, y) - coverageAt(x + 1, y);
            double ny = coverageAt(x, y - 1) - coverageAt(x, y + 1);
            const double length = std::hypot(nx, ny);
            nx = length > 0 ? nx / length : 0;
            ny = length > 0 ? ny / length : 0;
            onOutline[size_t(y) * width + x] = {x + 0.5 - nx * edge, y + 0.5 - ny * edge};
        }
    }

    // The nearest of them to every pixel: down the columns, then along the
    // rows.
    const int longest = std::max(width, height);
    std::vector<double> f, d, z(longest + 1);
    std::vector<int> nearest, v(longest);
    std::vector<double> columnDistance(size_t(width) * height);
    std::vector<int> columnNearest(size_t(width) * height);
    f.resize(height);
    d.resize(height);
    nearest.resize(height);
    for (int x = 0; x < width; ++x) {
        for (int y = 0; y < height; ++y)
            f[y] = offset[size_t(y) * width + x] == kFar ? kFar : 0;
        distanceAlong(f, d, nearest, v, z);
        for (int y = 0; y < height; ++y) {
            columnDistance[size_t(y) * width + x] = d[y];
            columnNearest[size_t(y) * width + x] = nearest[y];
        }
    }
    f.resize(width);
    d.resize(width);
    nearest.resize(width);
    std::vector<double> field(size_t(width) * height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x)
            f[x] = columnDistance[size_t(y) * width + x];
        distanceAlong(f, d, nearest, v, z);
        const uint8_t *line = image.scanLine(y);
        for (int x = 0; x < width; ++x) {
            const bool inside = line[x * 4 + 3] >= 128;
            double distance = inside ? -512.0 : 512.0;
            if (nearest[x] >= 0) {
                // The outline point of the nearest of them, or of one beside
                // it, whichever is closest.
                const int sx = nearest[x];
                const int sy = columnNearest[size_t(y) * width + sx];
                const base::PointF centre(x + 0.5, y + 0.5);
                double reach = kFar;
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int cx = sx + dx;
                        const int cy = sy + dy;
                        if (cx < 0 || cy < 0 || cx >= width || cy >= height
                            || offset[size_t(cy) * width + cx] == kFar)
                            continue;
                        const base::PointF point = onOutline[size_t(cy) * width + cx];
                        reach = std::min(reach, std::hypot(centre.x() - point.x(), centre.y() - point.y()));
                    }
                }
                distance = inside ? -reach : reach;
            }
            field[size_t(y) * width + x] = distance;
        }
    }

    // Smoothed, as the glass bends light by its slope and the nearest-point
    // error would show as grain.
    const auto smooth = [&](int count, auto index) {
        std::vector<double> line(count);
        for (int i = 0; i < count; ++i)
            line[i] = field[index(i)];
        for (int i = 0; i < count; ++i) {
            const auto at = [&](int j) { return line[std::clamp(j, 0, count - 1)]; };
            field[index(i)] = (at(i - 2) + 4 * at(i - 1) + 6 * at(i) + 4 * at(i + 1) + at(i + 2)) / 16;
        }
    };
    for (int y = 0; y < height; ++y)
        smooth(width, [&](int i) { return size_t(y) * width + i; });
    for (int x = 0; x < width; ++x)
        smooth(height, [&](int i) { return size_t(i) * width + x; });

    for (int y = 0; y < height; ++y) {
        uint8_t *line = image.scanLine(y);
        for (int x = 0; x < width; ++x) {
            const double distance = field[size_t(y) * width + x];
            const int encoded = int(std::clamp(std::lround(kShapeDistanceZero + distance * kShapeDistanceScale),
                                               long(0), long(65535)));
            line[x * 4 + 0] = uint8_t(encoded >> 8);
            line[x * 4 + 1] = uint8_t(encoded & 0xff);
            line[x * 4 + 2] = uint8_t(encoded >> 8);
        }
    }
}

double shapeDistanceAt(const ui::Bitmap &image, int x, int y)
{
    const uint8_t *pixel = image.bits() + size_t(y) * image.stride() + size_t(x) * 4;
    return ((pixel[0] << 8 | pixel[1]) - kShapeDistanceZero) / kShapeDistanceScale;
}

ui::Bitmap rasterizeShapeOutline(const ui::Path &path, const ShapeRaster &raster, double widthPx,
                                 const Color &outline, const Color &highlight)
{
    const base::AffineTransform transform = deviceTransform(raster);
    // Stroked in physical pixels, so the hairline stays one pixel at any scale.
    const ui::Path physical = path.transformed(transform);
    const ui::Path band = physical.stroked(2 * widthPx, ui::LineCap::Square, ui::LineJoin::Round);

    using Mode = ui::BitmapPainter::CompositionMode;
    const auto ring = [&](const Color &color, Mode cut) {
        ui::Bitmap image = transparentImage(raster.size);
        if (color.a <= 0)
            return image;
        ui::BitmapPainter painter(image);
        painter.setAntialiasing(true);
        painter.fillPath(band, toUiColor(color));
        painter.setCompositionMode(cut);
        painter.fillPath(physical, kWhite);
        return image;
    };

    ui::Bitmap image = ring(outline, Mode::DestinationOut);
    const ui::Bitmap inner = ring(highlight, Mode::DestinationIn);
    ui::BitmapPainter painter(image);
    painter.drawBitmap(base::PointF(), inner);
    return image;
}

} // namespace cutefish::render
