// Copyright 2012 The Chromium Authors
// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/compositor_extra/shadow_unittest.cc
//           chromium/src/ui/gfx/shadow_value_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

#include <gtest/gtest.h>

#include "decoration/decoration_theme.h"
#include "decoration/shadow.h"
#include "fake_renderer.h"
#include "ui/path.h"
#include "wm/shadow_types.h"

using namespace cutefish;
using namespace cutefish::decoration;

namespace {

base::Size times(const base::Size &size, int factor)
{
    return base::Size(size.width() * factor, size.height() * factor);
}

TEST(ShadowTest, OffsetMarginsAndUnits)
{
    const ShadowStyle style {{{2, {1, 2}, 0.4f}, {1, {-2, -3}, 0.2f}}};
    ShadowGeometry geometry({300, 200}, 11, style);
    EXPECT_EQ(geometry.margins(), base::Insets(5, 6, 7, 8));
    EXPECT_EQ(geometry.paintBounds(), base::Rect(-5, -6, 312, 214));
    ShadowGeometry scaled({300, 200}, 11, style, 2);
    EXPECT_EQ(scaled.paintBounds(), geometry.paintBounds());
    EXPECT_EQ(scaled.rasterSize(), times(geometry.rasterSize(), 2));
    EXPECT_NE(scaled.key(), geometry.key());
    ShadowGeometry scale4({300, 200}, 11, style, 4);
    EXPECT_EQ(scale4.paintBounds(), geometry.paintBounds());
    EXPECT_EQ(scale4.rasterSize(), times(geometry.rasterSize(), 4));
    EXPECT_NE(scale4.key(), scaled.key());
    EXPECT_TRUE(ShadowGeometry({0, 2}, 0, style).paintBounds().isEmpty());
    EXPECT_TRUE(ShadowGeometry({2, 2}, 0, style, 0).paintBounds().isEmpty());
    const ShadowGeometry largest({1000, 1000}, ShadowGeometry::kMaxRadius, style);
    const ShadowGeometry larger({1000, 1000}, ShadowGeometry::kMaxRadius + 40, style);
    EXPECT_FALSE(larger.paintBounds().isEmpty());
    EXPECT_EQ(larger.key(), largest.key());
    EXPECT_EQ(larger.rasterSize(), largest.rasterSize());
}

TEST(ShadowTest, TinyAndLargeSlicesAreBoundedAndDoNotOverlap)
{
    Metrics metrics;
    const ShadowGeometry largest(base::Size(1 << 16, 1 << 16), metrics.cornerRadius,
                                 metrics.shadow(true));
    for (const base::Size size : {base::Size(1, 1), base::Size(2, 2), base::Size(3, 40), base::Size(40, 3),
                                  base::Size(21, 31), base::Size(100, 400), base::Size(100000, 100000)}) {
        ShadowGeometry geometry(size, WindowVisualStyle::radiusFor(size), metrics.shadow(true));
        int64_t area = 0;
        for (size_t i = 0; i < 9; ++i) {
            const auto rect = geometry.targets()[i];
            EXPECT_GE(rect.width(), 0);
            EXPECT_GE(rect.height(), 0);
            area += int64_t(rect.width()) * rect.height();
            for (size_t j = 0; j < i; ++j)
                EXPECT_TRUE(rect.intersected(geometry.targets()[j]).isEmpty());
        }
        EXPECT_EQ(area, int64_t(geometry.paintBounds().width()) * geometry.paintBounds().height());
        EXPECT_LE(geometry.rasterSize().width(), largest.rasterSize().width());
        EXPECT_LE(geometry.rasterSize().height(), largest.rasterSize().height());
    }
}

ui::Path arrowedPopup(const base::Size &size)
{
    const double body = size.height() - 9;
    ui::Path path;
    path.addRoundedRect(ui::RectF {0, 0, double(size.width()), body}, 10, 10);
    ui::Path arrow;
    arrow.moveTo(size.width() / 2.0 - 10, body - 1);
    arrow.lineTo(size.width() / 2.0 + 10, body - 1);
    arrow.lineTo(size.width() / 2.0, size.height());
    arrow.close();
    return path.united(arrow);
}

TEST(ShadowTest, SilhouetteStretchesOnlyItsStraightRuns)
{
    Metrics metrics;
    const base::Size size(160, 700);
    const auto style = metrics.shadowFor(wm::ShadowElevation::MenuOrTooltip);
    for (int scale : {1, 2}) {
        ShadowGeometry geometry(size, 0, style, scale, Corners::all(), arrowedPopup(size));
        ASSERT_FALSE(geometry.paintBounds().isEmpty());
        EXPECT_LT(geometry.canonicalSize().height(), 200);
        EXPECT_EQ(geometry.canonicalSize().width(), size.width());
        EXPECT_EQ(geometry.sources()[4].height(), scale);
        int64_t area = 0;
        for (size_t i = 0; i < 9; ++i)
            area += int64_t(geometry.targets()[i].width()) * geometry.targets()[i].height();
        EXPECT_EQ(area, int64_t(geometry.paintBounds().width()) * geometry.paintBounds().height());
    }
}

TEST(ShadowTest, LobesReachTheRendererInImagePixels)
{
    const ShadowStyle style {{{2.5f, {1, 3}, 0.4f}, {1, {0, 0}, 0}, {4, {-2, 0}, 0.1f}}};
    testsupport::FakeRenderer renderer;
    const auto texture = ShadowGeometry({300, 200}, 11, style, 2).render(renderer);
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->size(), ShadowGeometry({300, 200}, 11, style, 2).rasterSize());
    ASSERT_EQ(renderer.lastShadowLobes.size(), 2u);
    EXPECT_FLOAT_EQ(renderer.lastShadowLobes[0].sigma, 5);
    EXPECT_EQ(renderer.lastShadowLobes[0].offset, base::Point(2, 6));
    EXPECT_FLOAT_EQ(renderer.lastShadowLobes[0].opacity, 0.4f);
    EXPECT_FLOAT_EQ(renderer.lastShadowLobes[1].sigma, 8);
    EXPECT_EQ(renderer.lastShadowLobes[1].offset, base::Point(-4, 0));
    const ShadowStyle invisible {{{2, {}, 0}}};
    EXPECT_FALSE(ShadowGeometry({300, 200}, 11, invisible).render(renderer));
}

class SliceRenderer : public testsupport::FakeRenderer
{
public:
    void drawTextureMappedRects(render::Texture *texture, std::span<const MappedRect> rects,
                                float alpha) override
    {
        ++batches;
        mapped.assign(rects.begin(), rects.end());
        render::Renderer::drawTextureMappedRects(texture, rects, alpha);
    }

    int batches = 0;
    std::vector<MappedRect> mapped;
};

base::RectF alignedSlice(const render::Renderer &renderer, const base::PointF &start,
                         const base::PointF &end)
{
    const auto a = renderer.pixelAligned(start), b = renderer.pixelAligned(end);
    return base::RectF::fromEdges(a.x(), a.y(), b.x(), b.y());
}

base::AffineTransform expectedMapping(const base::RectF &source, const base::SizeF &image)
{
    return base::AffineTransform(source.width() / image.width(), 0, 0,
                                 source.height() / image.height(), source.x() / image.width(),
                                 source.y() / image.height());
}

// Reference the unbatched per-cell placement, including empty/clip rejection
// and all source subrects, independently of the temporary storage.
std::vector<render::Renderer::MappedRect> ordinarySlices(const render::Renderer &renderer,
                                                        const ShadowGeometry &geometry,
                                                        const base::Point &position,
                                                        const base::PointF &snap)
{
    const base::Size window = geometry.paintBounds().marginsRemoved(geometry.margins()).size();
    const base::RectF body = renderer.pixelsInside(
            base::RectF(base::PointF(position), base::SizeF(window)).translated(snap));
    const auto place = [](int value, int extent, double begin, double end) {
        return value * 2 <= extent ? begin + value : end + (value - extent);
    };
    std::vector<render::Renderer::MappedRect> result;
    for (size_t i = 0; i < 9; ++i) {
        const auto source = geometry.sources()[i], target = geometry.targets()[i];
        if (i == 4 || source.isEmpty() || target.isEmpty())
            continue;
        const base::PointF start(place(target.left(), window.width(), body.left(), body.right()),
                                 place(target.top(), window.height(), body.top(), body.bottom()));
        const base::PointF end(place(target.x() + target.width(), window.width(), body.left(), body.right()),
                               place(target.y() + target.height(), window.height(), body.top(), body.bottom()));
        const auto placed = alignedSlice(renderer, start, end);
        if (!placed.isEmpty() && renderer.drawsInto(placed.toEnclosingRect()))
            result.push_back({placed, expectedMapping(base::RectF(source), base::SizeF(geometry.rasterSize()))});
    }
    return result;
}

std::vector<render::Renderer::MappedRect> stretchedSlices(const render::Renderer &renderer,
                                                         const ShadowGeometry &geometry,
                                                         const base::Rect &window)
{
    const base::Rect from = geometry.paintBounds().marginsRemoved(geometry.margins());
    const auto map = [](int value, int original, int target) {
        if (value <= 0)
            return value;
        if (value >= original)
            return value - original + target;
        return int(std::lround(double(value) * target / original));
    };
    const auto split = [](int begin, int end, int extent) {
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
    std::vector<render::Renderer::MappedRect> result;
    for (size_t i = 0; i < 9; ++i) {
        const auto source = geometry.sources()[i], target = geometry.targets()[i];
        if (i == 4 || source.isEmpty() || target.isEmpty())
            continue;
        const double sx = double(source.width()) / target.width();
        const double sy = double(source.height()) / target.height();
        for (const auto &[top, bottom] : split(target.top(), target.y() + target.height(), from.height())) {
            for (const auto &[left, right] : split(target.left(), target.x() + target.width(), from.width())) {
                const base::Point first(map(left, from.width(), window.width()),
                                        map(top, from.height(), window.height()));
                const base::Point last(map(right, from.width(), window.width()),
                                       map(bottom, from.height(), window.height()));
                const auto placed = alignedSlice(renderer, base::PointF(first + window.origin()),
                                                 base::PointF(last + window.origin()));
                if (placed.isEmpty() || !renderer.drawsInto(placed.toEnclosingRect()))
                    continue;
                const auto piece = base::RectF(source.x() + (left - target.x()) * sx,
                                               source.y() + (top - target.y()) * sy,
                                               (right - left) * sx, (bottom - top) * sy);
                result.push_back({placed, expectedMapping(piece, base::SizeF(geometry.rasterSize()))});
            }
        }
    }
    return result;
}

TEST(ShadowTest, SingleSliceBatchRetainsFractionalPlacementMappingAndAlpha)
{
    const Metrics metrics;
    const ShadowGeometry geometry({700, 500}, 11, metrics.shadow(true), 2);
    ASSERT_FALSE(geometry.paintBounds().isEmpty());
    SliceRenderer renderer;
    renderer.setRasterScale(1.25);
    const base::Point position(43, 57);
    const base::PointF snap(0.3, -0.2);
    const base::Rect window(position, base::Size(500, 350));
    constexpr float alpha = 0.37f;
    for (bool stretched : {false, true}) {
        for (bool clipped : {false, true}) {
            renderer.paintClip = clipped ? std::optional(base::Rect(-100, -100, 200, 900))
                                         : std::nullopt;
            const auto expected = stretched ? stretchedSlices(renderer, geometry, window)
                                             : ordinarySlices(renderer, geometry, position, snap);
            if (stretched && !clipped)
                ASSERT_GT(expected.size(), 16u);
            renderer.calls.clear();
            const int before = renderer.batches;
            if (stretched)
                paintStretchedShadow(renderer, geometry, window, alpha);
            else
                paintShadow(renderer, geometry, position, alpha, snap);
            EXPECT_EQ(renderer.batches, before + 1);
            ASSERT_EQ(renderer.mapped.size(), expected.size());
            ASSERT_EQ(renderer.calls.size(), expected.size());
            for (size_t i = 0; i < expected.size(); ++i) {
                EXPECT_EQ(renderer.mapped[i].target, expected[i].target) << i;
                EXPECT_EQ(renderer.mapped[i].mapping, expected[i].mapping) << i;
                EXPECT_EQ(renderer.calls[i].rect, expected[i].target.toEnclosingRect()) << i;
                EXPECT_EQ(renderer.calls[i].mapping, expected[i].mapping) << i;
                EXPECT_EQ(renderer.calls[i].alpha, alpha);
            }
        }
    }
    EXPECT_EQ(renderer.textureCacheMisses(), 1u);
}

TEST(ShadowTest, MovesAndOrdinaryResizesReuseAndSmallVariantsRetire)
{
    Metrics metrics;
    testsupport::FakeRenderer renderer;
    for (int i = 0; i < 100; ++i) {
        ShadowGeometry geometry({500 + i, 400 + i}, 11, metrics.shadow(true));
        paintShadow(renderer, geometry, {i, i});
        renderer.calls.clear();
    }
    EXPECT_EQ(renderer.textureCacheMisses(), 1u);
    EXPECT_EQ(renderer.renderedShadows, 1);
    paintShadow(renderer, ShadowGeometry({500, 400}, 11, metrics.shadow(false)), {});
    EXPECT_EQ(renderer.textureCacheMisses(), 2u);
    const ShadowStyle small {{{1, {}, 0.2f}, {0, {}, 0.1f}}};
    for (int width = 1; width <= 40; ++width) {
        paintShadow(renderer, ShadowGeometry({width, 10}, std::min(width / 2, 10), small), {});
        renderer.calls.clear();
        EXPECT_LE(renderer.textureCacheSize(), render::Renderer::textureCacheLimit);
    }
    EXPECT_EQ(renderer.textureCacheSize(), render::Renderer::textureCacheLimit);
    renderer.clearTextureCache();
    EXPECT_EQ(renderer.textureCacheSize(), 0u);
    testsupport::FakeRenderer replacement;
    paintShadow(replacement, ShadowGeometry({500, 400}, 11, metrics.shadow(true)), {});
    EXPECT_EQ(replacement.renderedShadows, 1);
    EXPECT_EQ(replacement.kinds(), std::vector<std::string>(8, "texture"));
}

} // namespace
