// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cmath>

#include <gtest/gtest.h>

#include "shell/glass_presence.h"

using namespace cutefish;
using shell::GlassPresence;

namespace {

PresenceStyle style()
{
    PresenceStyle style;
    style.open = {24, 400};
    style.close = {30, 300};
    style.lens = 1;
    style.tint = 2;
    style.rimOpen = 2;
    style.rimClose = 1.5;
    style.swell = 0.02;
    style.rise = 2;
    return style;
}

render::GlassParams material()
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 6;
    glass.bevel = 14;
    glass.depth = 16;
    glass.displacement = 36;
    glass.saturation = 1.4f;
    glass.rim = 0.5f;
    glass.tintAlpha = 0.6f;
    return glass;
}

} // namespace

TEST(GlassPresence, TheSpringStartsStillNeverOvershootsAndEndsArrived)
{
    EXPECT_EQ(0, GlassPresence::spring(0, 24));
    EXPECT_EQ(0, GlassPresence::spring(-1, 24));
    double previous = 0;
    for (int step = 1; step <= 200; ++step) {
        const double value = GlassPresence::spring(step / 100.0, 24);
        EXPECT_GE(value, previous);
        EXPECT_LE(value, 1);
        previous = value;
    }
    // A stiffer spring is further along.
    EXPECT_GT(GlassPresence::spring(0.05, 30), GlassPresence::spring(0.05, 24));

    // Over its time it runs from none to whole, however slack it is.
    for (const PresenceSpring &spring : {PresenceSpring {24, 400}, PresenceSpring {1, 50}}) {
        EXPECT_EQ(0, GlassPresence::progress(spring, 0));
        EXPECT_EQ(1, GlassPresence::progress(spring, 1));
        double gone = 0;
        for (int step = 1; step <= 100; ++step) {
            const double next = GlassPresence::progress(spring, step / 100.0);
            EXPECT_GE(next, gone);
            EXPECT_LE(next, 1);
            gone = next;
        }
        EXPECT_NEAR(1, GlassPresence::progress(spring, 0.999), 0.01);
    }
}

TEST(GlassPresence, EveryChannelRunsFromNoneToWholeByItsOwnCurve)
{
    const PresenceStyle look = style();
    for (const bool opening : {true, false}) {
        const GlassPresence none {0, opening};
        EXPECT_EQ(0, none.blur());
        EXPECT_EQ(0, none.lens(look));
        EXPECT_EQ(0, none.tint(look));
        EXPECT_EQ(0, none.rim(look));
        EXPECT_EQ(0, none.glassOpacity());
        EXPECT_EQ(0, none.contentOpacity());
        const GlassPresence whole {1, opening};
        EXPECT_EQ(1, whole.blur());
        EXPECT_EQ(1, whole.lens(look));
        EXPECT_EQ(1, whole.tint(look));
        EXPECT_EQ(1, whole.rim(look));
        EXPECT_EQ(1, whole.glassOpacity());
        EXPECT_EQ(1, whole.contentOpacity());
        EXPECT_TRUE(whole.contentTransform(look).isIdentity());
    }
    const GlassPresence coming {0.5, true};
    EXPECT_DOUBLE_EQ(0.5, coming.lens(look));
    EXPECT_DOUBLE_EQ(0.25, coming.tint(look));
    EXPECT_DOUBLE_EQ(0.25, coming.rim(look));
    EXPECT_DOUBLE_EQ(0.5, coming.contentOpacity());
    const GlassPresence going {0.5, false};
    EXPECT_DOUBLE_EQ(std::pow(0.5, 1.5), going.rim(look));
    // Half way the content is half its swell larger and half its rise up.
    EXPECT_DOUBLE_EQ(1.01, coming.contentTransform(look).scale);
    EXPECT_DOUBLE_EQ(-1, coming.contentTransform(look).translation.y);
    EXPECT_EQ(0, coming.contentTransform(look).translation.x);

    // With every exponent at one and no swell or rise, all follow the spring in place.
    PresenceStyle even;
    EXPECT_DOUBLE_EQ(0.3, GlassPresence({0.3, true}).lens(even));
    EXPECT_DOUBLE_EQ(0.3, GlassPresence({0.3, true}).tint(even));
    EXPECT_DOUBLE_EQ(0.3, GlassPresence({0.3, false}).rim(even));
    EXPECT_TRUE(GlassPresence({0.3, true}).contentTransform(even).isIdentity());
}

TEST(GlassPresence, TheBlurSwitchesAtOnceEachWayAndTheGlassDropsOnlyAtTheEndOfGoing)
{
    for (int step = 1; step < 100; ++step) {
        const GlassPresence coming {step / 100.0, true};
        EXPECT_EQ(1, coming.blur()) << coming.value;
        EXPECT_EQ(1, coming.glassOpacity()) << coming.value;
        const GlassPresence going {step / 100.0, false};
        EXPECT_EQ(0, going.blur()) << going.value;
    }
    EXPECT_EQ(1, GlassPresence({0.05, false}).glassOpacity());
    EXPECT_LT(GlassPresence({0.02, false}).glassOpacity(), 1);
    EXPECT_GT(GlassPresence({0.02, false}).glassOpacity(), 0);
}

TEST(GlassPresence, PresentsASurfaceWholeAsItIsAndPartWayThinner)
{
    const PresenceStyle look = style();
    const render::GlassParams glass = material();
    EXPECT_EQ(glass, shell::presentSurface(glass, 16, look, {1, true}));
    EXPECT_EQ(glass, shell::presentSurface(glass, 16, look, {1, false}));

    const render::GlassParams none = shell::presentSurface(glass, 16, look, {0, true});
    EXPECT_EQ(0, none.blurSigma);
    EXPECT_EQ(0, none.opacity);
    EXPECT_EQ(0, none.depth);
    EXPECT_EQ(0, none.displacement);
    EXPECT_EQ(0, none.tintAlpha);
    EXPECT_EQ(0, none.rim);
    EXPECT_EQ(1, none.saturation);
    // The lip stops at a pixel: no width would mean the corner's.
    EXPECT_EQ(1, none.bevel);

    const GlassPresence going {0.6, false};
    const render::GlassParams fading = shell::presentSurface(glass, 16, look, going);
    EXPECT_EQ(0, fading.blurSigma);
    EXPECT_EQ(1, fading.opacity);
    EXPECT_FLOAT_EQ(14 * 0.6f, fading.bevel);
    EXPECT_FLOAT_EQ(16 * 0.6f, fading.depth);
    EXPECT_FLOAT_EQ(0.6f * 0.36f, fading.tintAlpha);
    EXPECT_FLOAT_EQ(1 + 0.4f * 0.36f, fading.saturation);
    EXPECT_FLOAT_EQ(0.5f * float(std::pow(0.6, 1.5)), fading.rim);
    // The lip narrows faster than its bend weakens.
    EXPECT_GT(fading.displacement / fading.bevel, glass.displacement / glass.bevel);

    const render::GlassParams rising = shell::presentSurface(glass, 16, look, {0.6, true});
    EXPECT_EQ(glass.blurSigma, rising.blurSigma);
    EXPECT_FLOAT_EQ(0.5f * 0.36f, rising.rim);

    // A lip with no width of its own narrows from the corner's.
    render::GlassParams cornered = glass;
    cornered.bevel = 0;
    EXPECT_FLOAT_EQ(8, shell::presentSurface(cornered, 16, look, {0.5, true}).bevel);
    EXPECT_EQ(0, shell::presentSurface(cornered, 16, look, {1, true}).bevel);
}

TEST(GlassPresence, PresentsAPieceInItsOwnMaterialOverABackdropThatSwitches)
{
    const PresenceStyle look = style();
    const render::GlassParams glass = material();
    render::BackdropItem piece;
    piece.rect = base::RectF(10, 20, 140, 64);
    piece.radius = 32;
    piece.opacity = 0.5f;

    // Whole, it only puts the material on.
    render::BackdropItem whole = piece;
    whole.glass = glass;
    EXPECT_EQ(whole, shell::presentItem(piece, glass, look, {1, true}));

    // Part way its glass is the surface's at the same share, but for the
    // blur, which is the backdrop's.
    const GlassPresence going {0.6, false};
    const render::BackdropItem fading = shell::presentItem(piece, glass, look, going);
    render::GlassParams expected = shell::presentSurface(glass, 32, look, going);
    expected.blurSigma = glass.blurSigma;
    EXPECT_EQ(expected, *fading.glass);
    EXPECT_EQ(piece.rect, fading.rect);
    EXPECT_EQ(0.5f, fading.opacity);
    // The last of it fades with the piece, not with its glass.
    const render::BackdropItem last = shell::presentItem(piece, glass, look, {0.02, false});
    EXPECT_FLOAT_EQ(0.25f, last.opacity);
    EXPECT_EQ(1, last.glass->opacity);
    // A lip with no width of its own narrows from the piece's corner.
    render::GlassParams cornered = glass;
    cornered.bevel = 0;
    EXPECT_FLOAT_EQ(16, shell::presentItem(piece, cornered, look, {0.5, true}).glass->bevel);

    // The backdrop's blur and frost switch together, at once each way.
    render::GlassParams backdrop = glass;
    backdrop.auraSpread = 100;
    backdrop.auraOpacity = 0.8f;
    EXPECT_EQ(backdrop, shell::presentBackdrop(backdrop, {1, true}));
    EXPECT_EQ(backdrop, shell::presentBackdrop(backdrop, {0.1, true}));
    const render::GlassParams gone = shell::presentBackdrop(backdrop, {0.9, false});
    EXPECT_EQ(0, gone.blurSigma);
    EXPECT_EQ(0, gone.auraOpacity);
    EXPECT_EQ(glass.tintAlpha, gone.tintAlpha);
    EXPECT_EQ(0, shell::presentBackdrop(backdrop, {0, true}).auraOpacity);
}
