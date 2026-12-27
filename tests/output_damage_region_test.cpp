// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include "render/damage.h"
#include "render/egl_render_target.h"

using namespace cutefish;

TEST(OutputDamageRegion, FractionalRotationAndLetterboxPreserveSeparatedDamage)
{
    const base::Rect a(-99, 51, 2, 2), b(-43, 90, 2, 2);
    const base::Region logical {a, b};
    for (double scale : {1.0, 1.25, 1.5, 1.75, 2.0}) {
        for (uint32_t rotation = 0; rotation < 4; ++rotation) {
            base::Size content(int(std::ceil(80 * scale)), int(std::ceil(60 * scale)));
            if (rotation % 2)
                content = content.transposed();
            const auto size = content + base::Size(20, 20);
            render::OutputRenderContext context {"test", {-100, 50, 80, 60}, size, scale, rotation};
            context.nativeContentRect = base::Rect(base::Point(7, 9), content);
            const auto actual = render::physicalDamageRegion(logical, context, size);
            const auto first = render::physicalDamage(a, context, size);
            const auto second = render::physicalDamage(b, context, size);
            ASSERT_EQ(actual.rectCount(), 2u);
            EXPECT_EQ(actual, (base::Region {first, second}));
            EXPECT_TRUE(context.nativeContentRect.contains(actual.boundingRect()));
            EXPECT_LT(render::damagePixels(actual),
                      uint64_t(actual.boundingRect().width()) * actual.boundingRect().height());
            const auto clip = render::logicalRepaintRegion(actual, context, size);
            ASSERT_TRUE(clip);
            EXPECT_TRUE(clip->contains(a));
            EXPECT_TRUE(clip->contains(b));
            EXPECT_FALSE(clip->intersects(base::Rect(-75, 70, 2, 2)));
            // The inverse culling region must include everything that could
            // touch either physical rect after fractional outward rounding.
            for (int y = 50; y < 110; ++y)
                for (int x = -100; x < -20; ++x) {
                    const base::Rect pixel(x, y, 1, 1);
                    if (actual.intersects(render::physicalDamage(pixel, context, size)))
                        EXPECT_TRUE(clip->intersects(pixel));
                }
        }
    }
}

TEST(OutputDamageRegion, KnownTransformAndOnePixelOverhang)
{
    render::OutputRenderContext context {"test", {-100, 50, 80, 60}, {120, 120}, 1.25};
    context.nativeContentRect = {10, 20, 100, 75};
    const base::Region logical {base::Rect(-99, 51, 2, 2), base::Rect(-80, 70, 2, 2)};
    EXPECT_EQ(render::physicalDamageRegion(logical, context, {120, 120}),
              (base::Region {base::Rect(11, 21, 4, 4), base::Rect(35, 45, 4, 4)}));
    EXPECT_TRUE(render::physicalDamageRegion(base::Rect(500, 500, 1, 1), context, {120, 120}).isEmpty());
    context.transform = 4;
    EXPECT_EQ(render::physicalDamageRegion(logical, context, {120, 120}), base::Region({0, 0, 120, 120}));
    EXPECT_FALSE(render::logicalRepaintRegion(logical, context, {120, 120}));
}

TEST(OutputDamageRegion, ActualFrameDamageIsSeparateFromAgeRepair)
{
    const base::Size size(100, 100);
    const base::Rect full(base::Point(), size);
    const base::Region a {base::Rect(1, 1, 2, 2), base::Rect(20, 20, 3, 3)};
    const base::Region b(base::Rect(40, 40, 4, 4));
    const base::Region c(base::Rect(70, 70, 5, 5));
    render::OutputRenderContext context {"test", full, size, 1};
    render::BufferDamageHistory history;
    EXPECT_EQ(history.repairRegion(a, 0, full), base::Region(full));
    EXPECT_EQ(history.repairRegion(a, 2, full), base::Region(full));
    history.presented(a);
    history.presented(b);
    const auto plan = render::outputDamagePlan(history, c, {}, context, size, 3, true, false);
    EXPECT_EQ(plan.damage, c);
    EXPECT_EQ(plan.repaint, a + b + c);
    EXPECT_FALSE(plan.repaint.contains(base::Point(10, 10)));
    EXPECT_EQ(render::damagePixels(plan.repaint), uint64_t(4 + 9 + 16 + 25));

    history.presented(plan.damage); // Repair must not seed future frame damage.
    EXPECT_EQ(history.repairRegion({}, 2, full), c);
    history.reset();
    EXPECT_EQ(history.repairRegion(c, 2, full), base::Region(full));

    const auto invalid = render::outputDamagePlan(history, c, {}, context, size, 1, false, false);
    EXPECT_EQ(invalid.damage, base::Region(full));
    EXPECT_EQ(invalid.repaint, base::Region(full));
}

TEST(OutputDamageRegion, ComplexDamageAndBackdropClosureUseExplicitConservativeFallback)
{
    const base::Size size(100, 100);
    const base::Rect full(base::Point(), size);
    render::OutputRenderContext context {"test", full, size, 1};
    render::BufferDamageHistory history;
    const base::Region logical {base::Rect(5, 5, 2, 2), base::Rect(60, 60, 2, 2)};
    // A kept backdrop may paint even with no sample reads: choose the
    // single scissor up front. Preserve the established conservative
    // current-frame damage, not the sample closure or old-buffer repair.
    const auto kept = render::outputDamagePlan(history, logical, {}, context, size, 1, true, true);
    EXPECT_EQ(kept.damage, base::Region(logical.boundingRect()));
    EXPECT_EQ(kept.repaint, base::Region(logical.boundingRect()));

    // A conservative bounding scissor can touch other sample regions;
    // expand transitively before declaring it to EGL.
    const std::vector<base::Rect> samples {{40, 40, 35, 35}, {70, 70, 20, 20}};
    const auto backdrop = render::outputDamagePlan(history, logical, samples, context, size, 1, true, true);
    EXPECT_EQ(backdrop.damage, base::Region(logical.boundingRect()));
    EXPECT_EQ(backdrop.repaint, base::Region({5, 5, 85, 85}));

    std::vector<base::Rect> many;
    for (size_t i = 0; i < render::kMaxOutputDamageRects + 1; ++i)
        many.emplace_back(int(i) * 10, 50, 1, 1);
    const auto complex = base::Region::fromRects(many);
    EXPECT_GT(complex.rectCount(), render::kMaxOutputDamageRects);
    const auto bounded = render::outputDamagePlan(history, complex, {}, context, size, 1, true, false);
    EXPECT_EQ(bounded.damage, base::Region(complex.boundingRect()));
    EXPECT_EQ(bounded.repaint, base::Region(complex.boundingRect()));

    // Age repair can be more complex than the current frame.
    history.presented(base::Region::fromRects(std::span(many).first(8)));
    const auto repair = render::outputDamagePlan(history, base::Region(many.back()), {},
                                                 context, size, 2, true, false);
    EXPECT_EQ(repair.damage, base::Region(many.back()));
    EXPECT_EQ(repair.repaint, base::Region(complex.boundingRect()));
}

TEST(OutputDamageRegion, EglRectanglesUseBottomLeftAndExplicitEmpty)
{
    const base::Region damage {base::Rect(2, 3, 4, 5), base::Rect(15, 20, 2, 3)};
    EXPECT_EQ(render::eglDamageRects(damage, 40), (std::vector<EGLint>{2, 32, 4, 5, 15, 17, 2, 3}));
    // EGL n_rects == 0 means the whole surface rather than an empty region.
    EXPECT_EQ(render::eglDamageRects({}, 40), (std::vector<EGLint>{0, 0, 0, 0}));
}
