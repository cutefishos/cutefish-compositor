// Copyright 2012 The Chromium Authors
// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/gfx/shadow_value.cc
//           chromium/src/ui/compositor_extra/{shadow,decoration_util}.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "decoration/shadow.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>
#include <vector>

#include "base/strings.h"
#include "base/transform.h"
#include "render/rounded_shape.h"
#include "render/shadow_worker.h"
#include "render/shape_mask.h"
#include "ui/bitmap.h"

namespace cutefish::decoration {

namespace {

struct Run {
    double begin = 0;
    double end = 0;
};

base::Size scaled(const base::Size &size, int factor)
{
    return {size.width() * factor, size.height() * factor};
}

Run longestStraightRun(const std::vector<std::vector<ui::PointF>> &polygons, bool vertical)
{
    const auto along = [vertical](const ui::PointF &p) {
        return vertical ? p.y : p.x;
    };
    const auto across = [vertical](const ui::PointF &p) {
        return vertical ? p.x : p.y;
    };
    std::vector<double> stops;
    std::vector<Run> slanted;
    std::vector<double> flat;
    for (const auto &polygon : polygons) {
        for (size_t i = 0; i < polygon.size(); ++i) {
            const ui::PointF a = polygon[i];
            const ui::PointF b = polygon[(i + 1) % polygon.size()];
            stops.push_back(along(a));
            if (base::fuzzyCompare(along(a) + 1, along(b) + 1))
                flat.push_back(along(a));
            else if (!base::fuzzyCompare(across(a) + 1, across(b) + 1))
                slanted.push_back({std::min(along(a), along(b)), std::max(along(a), along(b))});
        }
    }
    std::sort(stops.begin(), stops.end());
    Run best;
    Run current;
    bool open = false;
    for (size_t i = 0; i + 1 < stops.size(); ++i) {
        const Run interval {stops[i], stops[i + 1]};
        if (interval.end - interval.begin < 1e-9)
            continue;
        const bool straight = std::none_of(slanted.begin(), slanted.end(), [&](const Run &edge) {
            return edge.begin < interval.end - 1e-9 && edge.end > interval.begin + 1e-9;
        });
        const bool joined = open && std::none_of(flat.begin(), flat.end(), [&](double y) {
                                return std::abs(y - interval.begin) < 1e-9;
                            });
        if (!straight) {
            open = false;
            continue;
        }
        current = joined ? Run {current.begin, interval.end} : interval;
        open = true;
        if (current.end - current.begin > best.end - best.begin)
            best = current;
    }
    return best;
}

} // namespace

ShadowGeometry::ShadowGeometry(const base::Size &windowSize, int radius, const ShadowStyle &style,
                               int rasterScale, const Corners &corners,
                               const ui::Path &silhouette)
    : m_radius(std::min(radius, kMaxRadius))
    , m_scale(rasterScale)
    , m_corners(corners)
    , m_style(style)
    , m_silhouette(silhouette)
{
    // Integer raster scales 2..4 only, with a bounded physical footprint.
    if (windowSize.isEmpty() || windowSize.width() > (1 << 20) || windowSize.height() > (1 << 20)
        || rasterScale < 1 || rasterScale > 4 || m_radius < 0
        || m_radius > windowSize.width() / 2 || m_radius > windowSize.height())
        return;

    int support = 0;
    int offset = 0;
    for (const auto &layer : style) {
        if (!std::isfinite(layer.sigma) || layer.sigma < 0 || layer.sigma > 32
            || (layer.offset.x() < -32 || layer.offset.x() > 32)
            || (layer.offset.y() < -32 || layer.offset.y() > 32) || !std::isfinite(layer.opacity)
            || layer.opacity < 0 || layer.opacity > 1)
            return;
        // The discrete Gaussian is truncated at 3 sigma.
        const int reach = static_cast<int>(std::ceil(3 * layer.sigma));
        m_margins = base::Insets(std::max(m_margins.left(), reach - layer.offset.x()),
                                 std::max(m_margins.top(), reach - layer.offset.y()),
                                 std::max(m_margins.right(), reach + layer.offset.x()),
                                 std::max(m_margins.bottom(), reach + layer.offset.y()));
        support = std::max(support, reach);
        offset = std::max({offset, std::abs(layer.offset.x()), std::abs(layer.offset.y())});
    }

    m_windowSize = windowSize;
    if (!m_silhouette.isEmpty()) {
        // Rows within this far of anything that is not straight see it through the blur.
        const int reach = support + offset + 1;
        const auto polygons = m_silhouette.toSubpathPolygons();
        const auto stretch = [&](bool vertical, int extent) {
            const Run run = longestStraightRun(polygons, vertical);
            const int begin = int(std::ceil(run.begin)) + reach;
            const int end = int(std::floor(run.end)) - reach;
            return end - begin >= 2 ? std::pair {begin, end} : std::pair {extent, extent};
        };
        const auto [top, bottom] = stretch(true, windowSize.height());
        const auto [left, right] = stretch(false, windowSize.width());
        m_stretchBegin = base::Point(left, top);
        m_stretchEnd = base::Point(right, bottom);
        m_canonicalSize = windowSize
                - base::Size(right - left - (right > left), bottom - top - (bottom > top));
        const base::Size imageSize =
                m_canonicalSize + base::Size(m_margins.horizontal(), m_margins.vertical());
        m_rasterSize = scaled(imageSize, m_scale);
        const base::Size targetSize = paintBounds().size();
        const auto cuts = [](int margin, int begin, int end, int image, int target) {
            const int sample = end > begin ? 1 : 0;
            return std::pair {std::array {0, margin + begin, margin + begin + sample, image},
                              std::array {0, margin + begin, margin + end, target}};
        };
        const auto [sx, dx] =
                cuts(m_margins.left(), left, right, imageSize.width(), targetSize.width());
        const auto [sy, dy] =
                cuts(m_margins.top(), top, bottom, imageSize.height(), targetSize.height());
        for (int y = 0; y < 3; ++y) {
            for (int x = 0; x < 3; ++x) {
                m_sources[y * 3 + x] =
                        base::Rect(sx[x] * m_scale, sy[y] * m_scale, (sx[x + 1] - sx[x]) * m_scale,
                                   (sy[y + 1] - sy[y]) * m_scale);
                m_targets[y * 3 + x] =
                        base::Rect(dx[x], dy[y], dx[x + 1] - dx[x], dy[y + 1] - dy[y])
                                .translated(-m_margins.left(), -m_margins.top());
            }
        }
        return;
    }
    const int fixed = int(std::ceil(m_radius * 1.5)) + support + offset + 1;
    m_canonicalSize = base::Size(std::min(windowSize.width(), 2 * fixed + 1),
                                 std::min(windowSize.height(), 2 * fixed + 1));
    const int left = m_margins.left() + std::min(fixed, m_canonicalSize.width() / 2);
    const int top = m_margins.top() + std::min(fixed, m_canonicalSize.height() / 2);
    const int right = m_margins.right() + std::min(fixed, m_canonicalSize.width() / 2);
    const int bottom = m_margins.bottom() + std::min(fixed, m_canonicalSize.height() / 2);
    const base::Size imageSize =
            m_canonicalSize + base::Size(m_margins.horizontal(), m_margins.vertical());
    m_rasterSize = scaled(imageSize, m_scale);
    const base::Size targetSize = paintBounds().size();
    const int sx[] = {0, left, imageSize.width() - right, imageSize.width()};
    const int sy[] = {0, top, imageSize.height() - bottom, imageSize.height()};
    const int dx[] = {0, left, targetSize.width() - right, targetSize.width()};
    const int dy[] = {0, top, targetSize.height() - bottom, targetSize.height()};
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            m_sources[y * 3 + x] =
                    base::Rect(sx[x] * m_scale, sy[y] * m_scale, (sx[x + 1] - sx[x]) * m_scale,
                               (sy[y + 1] - sy[y]) * m_scale);
            m_targets[y * 3 + x] = base::Rect(dx[x], dy[y], dx[x + 1] - dx[x], dy[y + 1] - dy[y])
                                           .translated(-m_margins.left(), -m_margins.top());
        }
    }
}

base::Rect ShadowGeometry::paintBounds() const
{
    return m_windowSize.isEmpty() ? base::Rect() : base::Rect(m_windowSize).marginsAdded(m_margins);
}

std::string ShadowGeometry::key() const
{
    std::string result = std::format(
            "shadow-v5:{}:{}:{}:{}:{}:{}{}{}{}", m_canonicalSize.width(), m_canonicalSize.height(),
            m_radius, m_scale, render::continuousCorners() ? 1 : 0, m_corners.topLeft ? 1 : 0,
            m_corners.topRight ? 1 : 0, m_corners.bottomLeft ? 1 : 0, m_corners.bottomRight ? 1 : 0);
    for (const auto &layer : m_style) {
        result += std::format(":{}:{}:{}:{}", base::strings::number(double(layer.sigma), 'g', 9),
                              layer.offset.x(), layer.offset.y(),
                              base::strings::number(double(layer.opacity), 'g', 9));
    }
    if (!m_silhouette.isEmpty()) {
        result += std::format(":{}:{},{}:{},{}", render::shapeKey(m_silhouette), m_stretchBegin.x(),
                              m_stretchBegin.y(), m_stretchEnd.x(), m_stretchEnd.y());
    }
    return result;
}

std::unique_ptr<render::Texture> ShadowGeometry::render(render::Renderer &renderer) const
{
    if (m_rasterSize.isEmpty())
        return nullptr;
    std::vector<render::ShadowLobe> lobes;
    for (const auto &layer : m_style) {
        if (layer.opacity > 0)
            lobes.push_back({layer.sigma * m_scale,
                             base::Point(layer.offset.x() * m_scale, layer.offset.y() * m_scale),
                             layer.opacity});
    }
    if (lobes.empty())
        return nullptr;

    const base::Rect box(base::Point(m_margins.left() * m_scale, m_margins.top() * m_scale),
                         scaled(m_canonicalSize, m_scale));
    ui::Bitmap mask;
    if (!m_silhouette.isEmpty()) {
        const ui::Bitmap full = render::rasterizeShape(
                m_silhouette, {double(m_scale), base::PointF(), scaled(m_windowSize, m_scale)});
        mask = ui::Bitmap(box.width(), box.height(), ui::Bitmap::Format::Rgba8888Premultiplied);
        const auto source = [&](int canonical, int begin, int end) {
            return canonical < (begin + 1) * m_scale || end <= begin
                    ? canonical
                    : canonical + (end - begin - 1) * m_scale;
        };
        for (int y = 0; y < box.height(); ++y) {
            const uint8_t *line =
                    full.constScanLine(source(y, m_stretchBegin.y(), m_stretchEnd.y()));
            uint8_t *target = mask.scanLine(y);
            for (int x = 0; x < box.width(); ++x)
                target[x * 4 + 3] = line[source(x, m_stretchBegin.x(), m_stretchEnd.x()) * 4 + 3];
        }
    }

    return renderer.renderShadow(m_rasterSize, lobes, [&] {
        const render::Color black {0, 0, 0, 1};
        if (!mask.isNull()) {
            const auto texture =
                    renderer.createTexture(mask.size(), mask.constBits(), int(mask.stride()),
                                           render::PixelFormat::Rgba8888);
            if (texture)
                renderer.drawTexture(texture.get(), box, 1);
            return;
        }
        renderer.pushRoundedClip({base::RectF(box), double(m_radius * m_scale)});
        renderer.fillRect(box, black);
        renderer.popRoundedClip();
        const base::RectF bounds(box);
        const base::SizeF quarter = bounds.size() / 2;
        if (!m_corners.topLeft)
            renderer.fillRectF(base::RectF(bounds.origin(), quarter), black);
        if (!m_corners.topRight)
            renderer.fillRectF(base::RectF(base::PointF(bounds.center().x(), bounds.top()), quarter),
                               black);
        if (!m_corners.bottomLeft)
            renderer.fillRectF(base::RectF(base::PointF(bounds.left(), bounds.center().y()), quarter),
                               black);
        if (!m_corners.bottomRight)
            renderer.fillRectF(base::RectF(bounds.center(), quarter), black);
    });
}

std::optional<render::CpuShadowJob> ShadowGeometry::cpuJob() const
{
    if (m_rasterSize.isEmpty() || !m_silhouette.isEmpty())
        return std::nullopt;
    render::CpuShadowJob job;
    job.size = m_rasterSize;
    for (const auto &layer : m_style) {
        if (layer.opacity > 0)
            job.lobes.push_back({layer.sigma * m_scale,
                                 base::Point(layer.offset.x() * m_scale, layer.offset.y() * m_scale),
                                 layer.opacity});
    }
    if (job.lobes.empty())
        return std::nullopt;
    job.box = base::Rect(base::Point(m_margins.left() * m_scale, m_margins.top() * m_scale),
                         scaled(m_canonicalSize, m_scale));
    job.radius = double(m_radius * m_scale);
    job.continuous = render::continuousCorners();
    job.roundTopLeft = m_corners.topLeft;
    job.roundTopRight = m_corners.topRight;
    job.roundBottomLeft = m_corners.bottomLeft;
    job.roundBottomRight = m_corners.bottomRight;
    return job;
}

namespace {

render::Texture *shadowTexture(render::Renderer &renderer, const ShadowGeometry &geometry,
                               const ShadowWait *wait = nullptr, bool *pending = nullptr)
{
    const std::string key = geometry.key();
    if (const auto *found = renderer.findCachedTextureSet(key))
        return found->front().get();
    // A shadow at rest is made by the CPU while the frame goes without it; a
    // frame of motion needs it now, and the GPU makes it.
    if (wait && (wait->ready || wait->animated) && render::ShadowWorker::enabled()) {
        if (const auto job = geometry.cpuJob()) {
            auto &worker = render::ShadowWorker::instance();
            if (const auto bitmap = worker.find(key)) {
                render::Renderer::TextureSet set;
                set.push_back(render::labelled(
                        renderer.createTexture(bitmap->size(), bitmap->constBits(),
                                               int(bitmap->stride()), render::PixelFormat::Rgba8888),
                        "shadow"));
                return renderer.storeCachedTextureSet(key, std::move(set)).front().get();
            }
            if (worker.request(key, *job)) {
                if (wait->ready)
                    worker.whenReady(key, wait->owner, wait->ready);
                if (pending)
                    *pending = true;
                return nullptr;
            }
        }
    }
    const auto &textures = renderer.cachedTextureSet(geometry.key(), [&] {
        render::Renderer::TextureSet set;
        set.push_back(render::labelled(geometry.render(renderer), "shadow"));
        return set;
    });
    return textures.front().get();
}

// Both corners on physical pixels: the renderer widens a target to every pixel
// it touches.
base::RectF placeSlice(const render::Renderer &renderer, const base::PointF &start,
                       const base::PointF &end)
{
    const base::PointF first = renderer.pixelAligned(start);
    const base::PointF last = renderer.pixelAligned(end);
    return base::RectF::fromEdges(first.x(), first.y(), last.x(), last.y());
}

// In texture coordinates of `size`.
base::AffineTransform sliceMapping(const base::RectF &source, const base::SizeF &size)
{
    return base::AffineTransform(source.width() / size.width(), 0, 0, source.height() / size.height(),
                      source.x() / size.width(), source.y() / size.height());
}

// Whether opaque windows drawn after this one cover all of `rect`: no pixel of
// a shadow piece there would show.
bool hiddenBy(const render::Renderer &renderer, const base::RectF &rect)
{
    if (renderer.occluders.empty() || renderer.capturing)
        return false;
    const base::Rect enclosing = rect.toEnclosingRect();
    base::Region visible(renderer.paintClip ? enclosing.intersected(*renderer.paintClip) : enclosing);
    for (const base::Rect &cover : renderer.occluders)
        visible -= base::Region(cover);
    return visible.isEmpty();
}

} // namespace

void paintShadow(render::Renderer &renderer, const ShadowGeometry &geometry,
                 const base::Point &position, float opacity, const base::PointF &snap,
                 const ShadowWait &wait)
{
    if (geometry.paintBounds().isEmpty() || opacity <= 0)
        return;
    render::Texture *image = shadowTexture(renderer, geometry, &wait);
    if (!image)
        return;
    // Moved by `snap` with its surface, so the edge pixel never gets part of
    // the darkest row.
    const base::Size window = geometry.paintBounds().marginsRemoved(geometry.margins()).size();
    const base::RectF body = renderer.pixelsInside(
            base::RectF(base::PointF(position), base::SizeF(window)).translated(snap));
    const auto place = [](int value, int extent, double begin, double end) {
        return value * 2 <= extent ? begin + value : end + (value - extent);
    };
    std::vector<render::Renderer::MappedRect> slices;
    for (size_t i = 0; i < 9; ++i) {
        const base::Rect source = geometry.sources()[i];
        const base::Rect target = geometry.targets()[i];
        if (i == 4 || source.isEmpty() || target.isEmpty())
            continue;
        const base::PointF start(place(target.left(), window.width(), body.left(), body.right()),
                                 place(target.top(), window.height(), body.top(), body.bottom()));
        const base::PointF end(
                place(target.x() + target.width(), window.width(), body.left(), body.right()),
                place(target.y() + target.height(), window.height(), body.top(), body.bottom()));
        const base::RectF placed = placeSlice(renderer, start, end);
        if (placed.isEmpty() || !renderer.drawsInto(placed.toEnclosingRect())
            || hiddenBy(renderer, placed))
            continue;
        // Filtering across a cut reads what one image would.
        slices.push_back({placed, sliceMapping(base::RectF(source), base::SizeF(image->size()))});
    }
    renderer.drawTextureMappedRects(image, slices, opacity);
}

bool paintStretchedShadow(render::Renderer &renderer, const ShadowGeometry &geometry,
                          const base::Rect &window, float opacity, const ShadowWait &wait)
{
    const base::Rect from = geometry.paintBounds().marginsRemoved(geometry.margins());
    if (from.isEmpty() || window.isEmpty() || opacity <= 0)
        return true;
    bool pending = false;
    render::Texture *image = shadowTexture(renderer, geometry, &wait, &pending);
    if (!image)
        return !pending;
    // The margins keep their size and only the span under the window scales,
    // so the shadow still meets the window's edges.
    const auto map = [](int value, int from, int to) {
        if (value <= 0)
            return value;
        if (value >= from)
            return value - from + to;
        return int(std::lround(double(value) * to / from));
    };
    // [begin, end) cut where the window's edges cross it.
    const auto pieces = [](int begin, int end, int extent) {
        std::vector<std::pair<int, int>> result;
        int start = begin;
        for (int cut : {0, extent}) {
            if (cut > start && cut < end) {
                result.push_back({start, cut});
                start = cut;
            }
        }
        result.push_back({start, end});
        return result;
    };
    std::vector<render::Renderer::MappedRect> slices;
    for (size_t i = 0; i < 9; ++i) {
        const base::Rect source = geometry.sources()[i];
        const base::Rect target = geometry.targets()[i];
        if (i == 4 || source.isEmpty() || target.isEmpty())
            continue;
        const double sx = double(source.width()) / target.width();
        const double sy = double(source.height()) / target.height();
        for (const auto &[top, bottom] :
             pieces(target.top(), target.y() + target.height(), from.height())) {
            for (const auto &[left, right] :
                 pieces(target.left(), target.x() + target.width(), from.width())) {
                const base::Point start(map(left, from.width(), window.width()),
                                        map(top, from.height(), window.height()));
                const base::Point end(map(right, from.width(), window.width()),
                                      map(bottom, from.height(), window.height()));
                const base::RectF placed =
                        placeSlice(renderer, base::PointF(start + window.origin()),
                                   base::PointF(end + window.origin()));
                if (placed.isEmpty() || !renderer.drawsInto(placed.toEnclosingRect())
                    || hiddenBy(renderer, placed))
                    continue;
                const base::RectF piece(source.x() + (left - target.x()) * sx,
                                        source.y() + (top - target.y()) * sy, (right - left) * sx,
                                        (bottom - top) * sy);
                slices.push_back({placed, sliceMapping(piece, base::SizeF(image->size()))});
            }
        }
    }
    renderer.drawTextureMappedRects(image, slices, opacity);
    return true;
}

} // namespace cutefish::decoration
