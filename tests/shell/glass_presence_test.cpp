// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include "render/glass_material.h"
#include "shell/glass_presence.h"

using namespace cutefish;
using shell::GlassPresence;

namespace {

struct Parts {
    double frost;
    double lens;
    double tint;
    double blur;
    double rim;
    double glass;
    double content;
};

Parts partsOf(const GlassPresence &presence)
{
    return {presence.frost(), presence.lens(),         presence.tint(), presence.blur(),
            presence.rim(),   presence.glassOpacity(), presence.contentOpacity()};
}

} // namespace

TEST(GlassPresence, EveryPartRunsFromNoneToWholeWithoutTurningBack)
{
    for (const bool opening : {true, false}) {
        Parts previous = partsOf({0, opening});
        EXPECT_EQ(0, previous.frost);
        EXPECT_EQ(0, previous.lens);
        EXPECT_EQ(0, previous.tint);
        EXPECT_EQ(0, previous.blur);
        EXPECT_EQ(0, previous.rim);
        EXPECT_EQ(0, previous.glass);
        EXPECT_EQ(0, previous.content);
        EXPECT_DOUBLE_EQ(1 + GlassPresence::kSwell, GlassPresence({0, opening}).scale());
        double previousScale = GlassPresence({0, opening}).scale();
        for (int step = 1; step <= 100; ++step) {
            const GlassPresence presence {step / 100.0, opening};
            const Parts parts = partsOf(presence);
            EXPECT_GE(parts.frost, previous.frost) << presence.value;
            EXPECT_GE(parts.lens, previous.lens) << presence.value;
            EXPECT_GE(parts.tint, previous.tint) << presence.value;
            EXPECT_GE(parts.blur, previous.blur) << presence.value;
            EXPECT_GE(parts.rim, previous.rim) << presence.value;
            EXPECT_GE(parts.glass, previous.glass) << presence.value;
            EXPECT_GE(parts.content, previous.content) << presence.value;
            EXPECT_LE(presence.scale(), previousScale) << presence.value;
            previous = parts;
            previousScale = presence.scale();
        }
        EXPECT_EQ(1, previous.frost);
        EXPECT_EQ(1, previous.lens);
        EXPECT_EQ(1, previous.tint);
        EXPECT_EQ(1, previous.blur);
        EXPECT_EQ(1, previous.rim);
        EXPECT_EQ(1, previous.glass);
        EXPECT_EQ(1, previous.content);
        EXPECT_EQ(1, previousScale);
    }
    // The spring starts still, passes half within a few dozen milliseconds and
    // never overshoots.
    EXPECT_EQ(0, GlassPresence::spring(0, GlassPresence::kOpenStiffness));
    EXPECT_GT(GlassPresence::spring(0.07, GlassPresence::kOpenStiffness), 0.5);
    EXPECT_LT(GlassPresence::spring(0.05, GlassPresence::kOpenStiffness), 0.5);
    EXPECT_LE(GlassPresence::spring(10, GlassPresence::kOpenStiffness), 1);
    EXPECT_GT(GlassPresence::spring(std::chrono::duration<double>(GlassPresence::kClose).count(),
                                    GlassPresence::kCloseStiffness),
              0.99);
    // A negative swell comes in smaller.
    EXPECT_LT(GlassPresence({0.5, true}).scale(-0.04), 1);
}

TEST(GlassPresence, TheBlurComesFirstAndGoesFirstAndTheRimOutlastsTheFill)
{
    bool blurAhead = false;
    bool lensAhead = false;
    for (int step = 1; step < 100; ++step) {
        const GlassPresence coming {step / 100.0, true};
        EXPECT_GE(coming.blur(), coming.lens()) << coming.value;
        EXPECT_LE(coming.rim(), coming.lens()) << coming.value;
        blurAhead = blurAhead || coming.blur() > coming.lens();

        const GlassPresence going {step / 100.0, false};
        EXPECT_LE(going.blur(), going.lens()) << going.value;
        EXPECT_EQ(going.blur(), going.frost()) << going.value;
        EXPECT_GE(going.rim(), going.tint()) << going.value;
        lensAhead = lensAhead || going.lens() > going.blur();
    }
    EXPECT_TRUE(blurAhead);
    EXPECT_TRUE(lensAhead);
}

TEST(GlassPresence, PresentsAMaterialWholeAsItIsAndAtNoneAsNothing)
{
    const render::GlassParams material = render::glassMaterial({140, 64}, render::GlassStyle::Regular, true);
    render::BackdropItem item;
    item.rect = base::RectF(0, 0, 140, 64);
    item.radius = 32;
    item.opacity = 0.8f;

    const render::BackdropItem whole = shell::presentItem(item, material, {1, true});
    ASSERT_TRUE(whole.glass);
    EXPECT_EQ(material, *whole.glass);
    EXPECT_EQ(0.8f, whole.opacity);
    EXPECT_EQ(item.rect, whole.rect);

    const render::BackdropItem none = shell::presentItem(item, material, {0, true});
    ASSERT_TRUE(none.glass);
    EXPECT_EQ(0, none.opacity);
    EXPECT_EQ(0, none.glass->displacement);
    EXPECT_EQ(0, none.glass->depth);
    EXPECT_EQ(0, none.glass->tintAlpha);
    EXPECT_EQ(0, none.glass->rim);
    EXPECT_EQ(1, none.glass->saturation);
    // At none the lip is a pixel, never zero, which would mean the corner radius.
    EXPECT_EQ(1, none.glass->bevel);
    // Going, the tint stays after the blur has gone, and the lip narrows faster
    // than its bend weakens: a line of glass, like a drop, rather than a flat one.
    const GlassPresence going {0.6, false};
    ASSERT_EQ(0, going.blur());
    const render::GlassParams fading = *shell::presentItem(item, material, going).glass;
    EXPECT_FLOAT_EQ(material.tintAlpha * float(going.tint()), fading.tintAlpha);
    EXPECT_GT(fading.tintAlpha, 0);
    EXPECT_GT(fading.displacement / fading.bevel, material.displacement / material.bevel);
    EXPECT_LT(fading.bevel, material.bevel);
    // Whole until the very end, when the lip has all but gone.
    EXPECT_EQ(1, going.glassOpacity());
    EXPECT_EQ(1, GlassPresence({0.05, false}).glassOpacity());
    EXPECT_LT(GlassPresence({0.02, false}).glassOpacity(), 1);
    // Its blur is the surface's.
    EXPECT_EQ(material.blurSigma, none.glass->blurSigma);

    render::GlassParams surface = material;
    surface.auraSpread = 64;
    surface.auraOpacity = 1;
    EXPECT_EQ(surface, shell::presentSurface(surface, {1, true}));
    const render::GlassParams gone = shell::presentSurface(surface, {0, true});
    EXPECT_EQ(0, gone.blurSigma);
    EXPECT_EQ(0, gone.auraOpacity);
    // A surface with no frost keeps what it has.
    surface.auraSpread = 0;
    EXPECT_EQ(1, shell::presentSurface(surface, {0, true}).auraOpacity);
}
