// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/genie.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace cutefish::scene {

namespace {

// Where the funnel has fully formed and where the slide begins, in the effect's progress.
constexpr double kFunnelEnd = 0.445;
constexpr double kSlideStart = 0.34;
// Bounds the mesh (and keeps its vertices within 16-bit indices).
constexpr int kMaxCells = 128;

double easeInOutSine(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    return -(std::cos(M_PI * t) - 1) / 2;
}

// The geometry runs in a frame where the dock is below: the window travels
// towards +y.
enum class Side { Bottom, Top, Left, Right };

// The screen edge nearest the icon's centre.
Side dockSide(const base::RectF &icon, const base::RectF &screen)
{
    const base::PointF c = icon.center();
    const double left = std::abs(c.x() - screen.left());
    const double top = std::abs(c.y() - screen.top());
    const double right = std::abs(screen.right() - c.x());
    const double bottom = std::abs(screen.bottom() - c.y());
    const double nearest = std::min({left, top, right, bottom});
    if (left == nearest)
        return Side::Left;
    if (top == nearest)
        return Side::Top;
    if (right == nearest)
        return Side::Right;
    return Side::Bottom;
}

base::PointF toCanonical(const base::PointF &p, Side side)
{
    switch (side) {
    case Side::Bottom:
        return p;
    case Side::Top:
        return {p.x(), -p.y()};
    case Side::Right:
        return {p.y(), p.x()};
    case Side::Left:
        return {p.y(), -p.x()};
    }
    return p;
}

base::PointF fromCanonical(const base::PointF &p, Side side)
{
    switch (side) {
    case Side::Bottom:
        return p;
    case Side::Top:
        return {p.x(), -p.y()};
    case Side::Right:
        return {p.y(), p.x()};
    case Side::Left:
        return {-p.y(), p.x()};
    }
    return p;
}

base::RectF normalized(const base::PointF &a, const base::PointF &b)
{
    return base::RectF(std::min(a.x(), b.x()), std::min(a.y(), b.y()), std::abs(a.x() - b.x()),
                       std::abs(a.y() - b.y()));
}

base::RectF toCanonical(const base::RectF &rect, Side side)
{
    return normalized(toCanonical(rect.topLeft(), side), toCanonical(rect.bottomRight(), side));
}

base::RectF fromCanonical(const base::RectF &rect, Side side)
{
    return normalized(fromCanonical(rect.topLeft(), side), fromCanonical(rect.bottomRight(), side));
}

struct Model {
    Side side;
    base::RectF frame;
    base::RectF drawn;
    base::RectF icon;
    // How far the window rises: its overlap with the icon's near edge.
    double bump;
    double bumpMs;
    double lengthMs;
};

Model modelFor(const GenieSetup &setup)
{
    Model m;
    m.side = dockSide(setup.icon, setup.screen);
    m.frame = toCanonical(setup.frame, m.side);
    m.drawn = toCanonical(setup.drawn, m.side);
    m.icon = toCanonical(setup.icon, m.side);
    // Clear of the dock too, so it never crosses the dock on its way over it.
    const auto bumpPast = [&](const base::RectF &dock) {
        double clearOf = m.icon.top();
        if (!dock.isEmpty())
            clearOf = std::min(clearOf, toCanonical(dock, m.side).top());
        return std::max(0.0, m.frame.bottom() - clearOf);
    };
    m.bump = setup.bump ? std::max(0.0, *setup.bump) : bumpPast(setup.dock);
    m.lengthMs = genieDuration(setup);
    // The window rises while the funnel forms.
    m.bumpMs = m.bump != 0 ? kFunnelEnd * m.lengthMs : 0;
    return m;
}

} // namespace

double genieRise(const GenieSetup &setup)
{
    GenieSetup unset = setup;
    unset.bump.reset();
    return modelFor(unset).bump;
}

base::RectF genieEnvelope(const GenieSetup &setup, double rise)
{
    const Model m = modelFor(setup);
    // The shadow's parts aim beyond the icon's edges, by less than its own size.
    const double margin = 2 + std::max({0.0, m.frame.left() - m.drawn.left(), m.drawn.right() - m.frame.right(),
                                        m.frame.top() - m.drawn.top(), m.drawn.bottom() - m.frame.bottom()});
    const double left = std::min(m.drawn.left(), m.icon.left()) - margin;
    const double right = std::max(m.drawn.right(), m.icon.right()) + margin;
    const double top = m.drawn.top() - std::max(rise, 0.0) - margin;
    const double bottom = std::max(m.drawn.bottom(), m.icon.bottom()) + margin;
    return fromCanonical(base::RectF(left, top, right - left, bottom - top), m.side);
}

double genieDuration(const GenieSetup &setup)
{
    return std::max(setup.durationMs, 1.0);
}

double genieRiseMs(const GenieSetup &setup)
{
    return modelFor(setup).bumpMs;
}

bool genieOverDock(const GenieSetup &setup, double elapsedMs)
{
    const Model m = modelFor(setup);
    if (m.bump == 0)
        return true;
    // A restore is a minimize played backwards.
    const double t = setup.restore ? m.lengthMs - elapsedMs : elapsedMs;
    return setup.restore ? t > m.bumpMs : t >= m.bumpMs;
}

GenieFrame genieFrame(const GenieSetup &setup, double elapsedMs)
{
    GenieFrame frame;
    genieFrame(setup, elapsedMs, frame);
    return frame;
}

void genieFrame(const GenieSetup &setup, double elapsedMs, GenieFrame &frame)
{
    frame.points.clear();
    frame.clip.reset();
    frame.columns = frame.rows = 0;
    const Model m = modelFor(setup);
    if (setup.drawn.isEmpty() || setup.frame.isEmpty())
        return;

    // A restore is a minimize played backwards.
    const double t = setup.restore ? m.lengthMs - elapsedMs : elapsedMs;
    const double g = std::clamp(t / m.lengthMs, 0.0, 1.0);
    const double funnel = easeInOutSine(g / kFunnelEnd);
    const double slide = easeInOutSine((g - kSlideStart) / (1 - kSlideStart));
    // A risen window is whole, under the dock, until it has risen.
    const bool clip = t >= m.bumpMs;

    const double resolution = std::max(setup.gridResolution, 1.0);
    frame.columns = std::clamp(int(std::ceil(setup.drawn.width() / resolution)), 1, kMaxCells);
    frame.rows = std::clamp(int(std::ceil(setup.drawn.height() / resolution)), 1, kMaxCells);

    // The canonical coordinates are each one screen axis: along the path the
    // rows for a top or bottom dock, the columns for a side dock.
    const bool vertical = m.side == Side::Bottom || m.side == Side::Top;
    const int alongCount = (vertical ? frame.rows : frame.columns) + 1;
    const int acrossCount = (vertical ? frame.columns : frame.rows) + 1;
    // The funnel runs from the frame's far edge to the icon's near edge. The frame slides into
    // it, and is squeezed once its near edge has reached the icon's far edge.
    const double risen = m.frame.top() - m.bump * funnel;
    const double distance = std::max(m.icon.top() - risen, 1.0);
    const double top = risen + slide * distance;
    const double restingBottom = risen + m.frame.height();
    const double lowest = std::max(restingBottom, m.icon.bottom());
    const double squeezedBottom = lowest + slide * (m.icon.bottom() - lowest);
    const double bottom = std::max(top, std::min(restingBottom + slide * distance, squeezedBottom));
    struct Along {
        double scale;
        double y;
    };
    struct Across {
        double x;
        double target;
    };
    std::array<Along, kMaxCells + 1> alongs;
    std::array<Across, kMaxCells + 1> acrosses;
    for (int i = 0; i < alongCount; ++i) {
        const double f = double(i) / (alongCount - 1);
        // The canonical along-coordinate of this row (or column).
        const base::PointF screen(setup.drawn.x() + setup.drawn.width() * f, setup.drawn.y() + setup.drawn.height() * f);
        const double along = toCanonical(screen, m.side).y() - m.frame.top();
        const double y = top + (bottom - top) * along / m.frame.height();
        alongs[size_t(i)] = {funnel * easeInOutSine((y - risen) / distance), y};
    }
    for (int i = 0; i < acrossCount; ++i) {
        const double f = double(i) / (acrossCount - 1);
        const base::PointF screen(setup.drawn.x() + setup.drawn.width() * f, setup.drawn.y() + setup.drawn.height() * f);
        const double x = toCanonical(screen, m.side).x();
        acrosses[size_t(i)] = {x, m.icon.left() + m.icon.width() * (x - m.frame.left()) / m.frame.width()};
    }

    frame.points.reserve(size_t(frame.columns + 1) * size_t(frame.rows + 1));
    for (int r = 0; r <= frame.rows; ++r) {
        for (int c = 0; c <= frame.columns; ++c) {
            const Along &a = alongs[size_t(vertical ? r : c)];
            const Across &b = acrosses[size_t(vertical ? c : r)];
            frame.points.push_back(fromCanonical({b.x + a.scale * (b.target - b.x), a.y}, m.side));
        }
    }

    if (clip) {
        // Up to the icon's far edge.
        const double left = std::min(m.drawn.left(), m.icon.left());
        const double right = std::max(m.drawn.right(), m.icon.right());
        const double top = m.drawn.top() - m.bump;
        frame.clip = fromCanonical(base::RectF(left, top, right - left, m.icon.bottom() - top), m.side);
    }
}

} // namespace cutefish::scene
