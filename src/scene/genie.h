// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SCENE_GENIE_H_
#define CUTEFISH_SCENE_GENIE_H_

#include <optional>
#include <vector>

#include "base/geometry.h"

namespace cutefish::scene {

// The genie minimize effect: a funnel forms between the window and its dock slot,
// the window slides down it and ends as the dock's thumbnail of the window.
struct GenieSetup {
    // The window's frame, which the effect's geometry is measured against.
    base::RectF frame;
    // What is drawn: the frame and its shadow (the texture's extent).
    base::RectF drawn;
    // The dock icon (slot) the window goes into.
    base::RectF icon;
    // The output the icon is on; its edge nearest the icon is the dock's edge.
    base::RectF screen;
    // Where the dock's panel is going: a window over it rises clear of it as the funnel forms.
    base::RectF dock;
    // The rise, when the caller decides it; otherwise from the dock and icon.
    std::optional<double> bump;
    // The effect's length.
    double durationMs = 490;
    // The largest grid cell, in logical pixels; at most 128 cells a side.
    double gridResolution = 30;
    bool restore = false;
};

// The whole effect's length.
double genieDuration(const GenieSetup &setup);

// How long the bump (the rise, as the funnel forms) takes; 0 without one.
double genieRiseMs(const GenieSetup &setup);

// How far the window must rise to clear the dock and icon (0 when clear).
double genieRise(const GenieSetup &setup);

// Everything the effect can draw into at any time, rising at most `rise`.
base::RectF genieEnvelope(const GenieSetup &setup, double rise);

struct GenieFrame {
    int columns = 0;
    int rows = 0;
    // (columns + 1) * (rows + 1) points, row by row: point (c, r) is where the
    // point at (c / columns, r / rows) of `drawn` is drawn.
    std::vector<base::PointF> points;
    // When set, the window shows only inside it.
    std::optional<base::RectF> clip;
};

GenieFrame genieFrame(const GenieSetup &setup, double elapsedMs);
// Fills `frame` in place, reusing its storage.
void genieFrame(const GenieSetup &setup, double elapsedMs, GenieFrame &frame);

// A window overlapping the dock is drawn under it except while it pours into or out of the icon.
bool genieOverDock(const GenieSetup &setup, double elapsedMs);

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_GENIE_H_
