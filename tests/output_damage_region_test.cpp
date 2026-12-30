// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include "render/damage.h"
#include "render/egl_render_target.h"

using namespace cutefish;

TEST(OutputDamageRegion, FractionalRotationAndLetterboxPreserveSeparatedDamage)
{
    const base::Rect a(-99, 51, 2, 2), b(-80, 70, 2, 2);
    const base::Region logical {a, b};
    const base::Size target(180, 180);
    struct Case {
        double scale;
        uint32_t rotation;
        base::Size content;
        base::Rect first, second;
    };
    // Whole-pixel and fractional mappings, including the texture-alignment
    // overhang and a viewport which is not at the framebuffer origin.
    const Case cases[] {
        {1, 0, {80, 60}, {11, 21, 2, 2}, {30, 40, 2, 2}},
        {1.25, 0, {100, 75}, {11, 21, 4, 4}, {35, 45, 4, 4}},
        {1.25, 1, {75, 100}, {11, 115, 4, 4}, {35, 91, 4, 4}},
        {1.25, 2, {100, 75}, {105, 90, 4, 4}, {81, 66, 4, 4}},
        {1.25, 3, {75, 100}, {80, 21, 4, 4}, {56, 45, 4, 4}},
        {1.5, 1, {90, 120}, {11, 134, 5, 5}, {40, 106, 4, 4}},
        {1.75, 3, {105, 140}, {108, 21, 6, 6}, {75, 55, 5, 5}},
        {2, 2, {160, 120}, {164, 134, 4, 4}, {126, 96, 4, 4}},
    };
    render::OutputRenderContext context {"test", {-100, 50, 80, 60}, target};
    for (const auto &test : cases) {
        SCOPED_TRACE(test.rotation);
        SCOPED_TRACE(test.scale);
        context.scale = test.scale;
        context.transform = test.rotation;
        context.nativeContentRect = base::Rect(base::Point(10, 20), test.content);
        const auto actual = render::physicalDamageRegion(logical, context, target);
        EXPECT_EQ(actual, (base::Region {test.first, test.second}));
        const auto clip = render::logicalRepaintRegion(actual, context, target);
        ASSERT_TRUE(clip);
        EXPECT_TRUE(clip->contains(a.adjusted(-1, -1, 1, 1)));
        EXPECT_TRUE(clip->contains(b.adjusted(-1, -1, 1, 1)));
        EXPECT_FALSE(clip->intersects(base::Rect(-90, 60, 2, 2)));
        EXPECT_TRUE(render::physicalDamageRegion(base::Rect(500, 500, 1, 1), context, target).isEmpty());
    }
    context.transform = 4;
    EXPECT_EQ(render::physicalDamageRegion(logical, context, target), base::Region(base::Rect(target)));
    EXPECT_FALSE(render::logicalRepaintRegion(logical, context, target));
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

TEST(OutputDamageRegion, ComplexDamageAndBackdropRepairPreserveCoverage)
{
    const int extent = std::max(100, int(render::kMaxOutputDamageRects + 1) * 4);
    const base::Size size(extent, extent);
    const base::Rect full(base::Point(), size);
    render::OutputRenderContext context {"test", full, size, 1};
    render::BufferDamageHistory history;
    const base::Region logical {base::Rect(5, 5, 2, 2), base::Rect(60, 60, 2, 2)};
    const auto kept = render::outputDamagePlan(history, logical, {}, context, size, 1, true, true);
    ASSERT_EQ(kept.repaint.rectCount(), 1u);
    EXPECT_EQ(kept.damage, kept.repaint);
    for (const auto &rect : logical)
        EXPECT_TRUE(kept.damage.contains(rect));

    // A bounding scissor can reach successive backdrop samples. Their repair
    // must not become new current-frame damage.
    const std::vector<base::Rect> samples {{40, 40, 35, 35}, {70, 70, 20, 20}};
    const auto backdrop = render::outputDamagePlan(history, logical, samples, context, size, 1, true, true);
    EXPECT_EQ(backdrop.damage, kept.damage);
    EXPECT_EQ(backdrop.repaint.rectCount(), 1u);
    for (const auto &rect : samples)
        EXPECT_TRUE(backdrop.repaint.contains(rect));

    std::vector<base::Rect> many;
    for (size_t i = 0; i <= render::kMaxOutputDamageRects; ++i)
        many.emplace_back(int(i) * 4, 50, 1, 1);
    const auto bounded = render::outputDamagePlan(history, base::Region::fromRects(many), {},
                                                  context, size, 1, true, false);
    EXPECT_LE(bounded.damage.rectCount(), render::kMaxOutputDamageRects);
    EXPECT_LE(bounded.repaint.rectCount(), render::kMaxOutputDamageRects);
    for (const auto &rect : many) {
        EXPECT_TRUE(bounded.damage.contains(rect));
        EXPECT_TRUE(bounded.repaint.contains(rect));
    }

    // Bounded age repair must not expand the current swap's damage.
    history.presented(base::Region::fromRects(std::span(many).first(many.size() - 1)));
    const auto repair = render::outputDamagePlan(history, base::Region(many.back()), {},
                                                 context, size, 2, true, false);
    EXPECT_EQ(repair.damage, base::Region(many.back()));
    EXPECT_LE(repair.repaint.rectCount(), render::kMaxOutputDamageRects);
    for (const auto &rect : many)
        EXPECT_TRUE(repair.repaint.contains(rect));
}

TEST(OutputDamageRegion, EglRectanglesUseBottomLeftAndExplicitEmpty)
{
    const base::Region damage {base::Rect(2, 3, 4, 5), base::Rect(15, 20, 2, 3)};
    EXPECT_EQ(render::eglDamageRects(damage, 40), (std::vector<EGLint>{2, 32, 4, 5, 15, 17, 2, 3}));
    // EGL n_rects == 0 means the whole surface rather than an empty region.
    EXPECT_EQ(render::eglDamageRects({}, 40), (std::vector<EGLint>{0, 0, 0, 0}));
}
