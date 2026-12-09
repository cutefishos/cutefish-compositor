// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <cmath>

#include <gtest/gtest.h>

#include "render/shape_mask.h"
#include "ui/path.h"

using namespace cutefish;

TEST(ShapeDistance, ACirclesDistancesAreItsRadiusLessTheReachFromItsCentre)
{
    ui::Path circle;
    circle.addEllipse({12, 12, 40, 40});
    render::ShapeRaster raster;
    raster.size = {64, 64};
    ui::Bitmap image = render::rasterizeShape(circle, raster);
    const ui::Bitmap coverage = image;
    render::encodeShapeDistance(image);

    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            const double exact = std::hypot(x + 0.5 - 32, y + 0.5 - 32) - 20;
            // Exact to a third of a pixel about the outline, where the glass
            // bends light and draws its rim; roughly so far outside, and at
            // the very middle, whose point the smoothing rounds.
            EXPECT_NEAR(exact, render::shapeDistanceAt(image, x, y), exact > -12 && exact < 6 ? 0.35 : 0.8)
                    << x << "," << y;
            // The coverage is left as it was.
            EXPECT_EQ(coverage.bits()[y * coverage.stride() + x * 4 + 3], image.bits()[y * image.stride() + x * 4 + 3]);
        }
    }
}

TEST(ShapeDistance, AnArrowedBubblesTipIsInsideIt)
{
    // A body with a notch below it: the distance follows the notch too.
    ui::Path bubble;
    bubble.addRoundedRect({4, 4, 56, 30}, 10, 10);
    bubble.moveTo(24, 34);
    bubble.lineTo(32, 44);
    bubble.lineTo(40, 34);
    bubble.close();
    render::ShapeRaster raster;
    raster.size = {64, 48};
    ui::Bitmap image = render::rasterizeShape(bubble, raster);
    render::encodeShapeDistance(image);
    EXPECT_LT(render::shapeDistanceAt(image, 32, 38), 0);
    EXPECT_GT(render::shapeDistanceAt(image, 20, 38), 0);
    EXPECT_NEAR(-15, render::shapeDistanceAt(image, 32, 19), 0.6);
}

