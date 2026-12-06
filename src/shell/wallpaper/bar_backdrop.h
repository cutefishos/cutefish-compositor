// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_WALLPAPER_BAR_BACKDROP_H_
#define CUTEFISH_SHELL_WALLPAPER_BAR_BACKDROP_H_

#include "ui/geometry.h"

namespace cutefish::ui {
class Bitmap;
}

namespace cutefish::shell {

class BarBackdrop
{
public:
    static constexpr int kBarHeight = 32;
    static constexpr int kGradientHeight = kBarHeight * 3;

    struct Sample {
        bool valid = false;
        double red = 0;
        double green = 0;
        double blue = 0;
        // Mean grey difference between neighbouring pixels of the strip.
        double detail = 0;
    };

    struct Style {
        bool useLightForeground = false;
        bool gradientVisible = false;
        ui::Color gradientColor;
        // The strip's mean color, opaque.
        ui::Color meanColor;

        bool operator==(const Style &) const = default;
    };

    // `screenImage` covers the screen in device pixels; `barHeight` is the
    // bar's height in the same pixels.
    static Sample sampleImage(const ui::Bitmap &screenImage, int barHeight);
    // The part of `screenImage` under the bar, reduced to what sampleImage()
    // judges: small enough to keep, and judged the same by sampleStrip().
    static ui::Bitmap strip(const ui::Bitmap &screenImage, int barHeight);
    static Sample sampleStrip(const ui::Bitmap &strip);
    static Sample sampleColor(const ui::Color &color);
    static Style styleForSample(const Sample &sample);
    // WCAG relative luminance of sRGB components 0..255, and whether white
    // keeps a contrast of 3:1 against it.
    static double relativeLuminance(double red, double green, double blue);
    static bool prefersWhite(double luminance);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_WALLPAPER_BAR_BACKDROP_H_
