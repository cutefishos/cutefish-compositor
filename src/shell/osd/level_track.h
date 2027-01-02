// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_OSD_LEVEL_TRACK_H_
#define CUTEFISH_SHELL_OSD_LEVEL_TRACK_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "ui/view.h"

namespace cutefish::shell {

class LevelTrack : public ui::View
{
public:
    LevelTrack();
    ~LevelTrack() override;

    // From 0 to 1.
    void setPosition(double position);
    double position() const { return m_target; }
    // What is drawn now, during a glide.
    double drawnPosition() const { return m_drawn; }
    // An SVG file of the light variant, tinted light in dark mode.
    void setIcon(std::string file);
    const std::string &icon() const { return m_icon; }
    // Whether a change of position glides rather than snaps.
    void setAnimated(bool animated) { m_animated = animated; }
    void setSunken(bool sunken);
    // The colour mode it draws in, for a track on a surface that keeps one
    // of its own; unset, the appearance's.
    void setDark(std::optional<bool> dark);
    // The knob's own drawing, from none (0) to whole (1), for a knob that
    // something else draws meanwhile.
    void setKnobOpacity(double opacity);
    // The knob as drawn, in the track's coordinates.
    ui::RectF knobRect() const;
    double knobWidth() const;
    // The track itself as drawn: a slim capsule rail, or the line across it.
    ui::RectF trackRect() const;
    // The drawn position moved: a glide stepped, or a snap landed.
    std::function<void()> onPositionDrawn;
    // A thin line with a small knob centred on the fill's end, in place of
    // the capsule.
    void setLine(bool line);
    bool isLine() const { return m_line; }
    // The line's fill; unset, the capsule's.
    void setLineFill(ui::Color fill);
    // The line where it is not filled, its knob and the knob's shadow; an
    // unset one is the capsule's own.
    struct LineColors
    {
        std::optional<ui::Color> track;
        std::optional<ui::Color> knob;
        std::optional<ui::Color> knobShadow;

        bool operator==(const LineColors &) const = default;
    };
    void setLineColors(const LineColors &colors);
    // How far its knob is held, 0 to 1: the line's fill deepens a little.
    void setHeld(double held);
    // Where the fill ends at `position`, in the track's coordinates.
    double fillEnd(double position) const;

    static constexpr double kLineThickness = 4;
    static constexpr double kLineKnobWidth = 18;
    static constexpr double kLineKnobHeight = 12;
    // A capsule is a slim rail under a wide pill knob, as on macOS.
    static constexpr double kCapsuleTrackThickness = 6;
    static constexpr double kCapsuleKnobWidth = 30;

    // The icon's side and its distance from the cap's edge.
    static constexpr double kIconSize = 14;

protected:
    void paint(ui::Painter &painter) override;

private:
    class Glide;

    void paintLine(ui::Painter &painter);

    double m_target = 0;
    double m_drawn = 0;
    bool m_animated = false;
    bool m_sunken = false;
    std::optional<bool> m_dark;
    double m_knobOpacity = 1;
    bool m_line = false;
    std::optional<ui::Color> m_lineFill;
    LineColors m_lineColors;
    double m_held = 0;
    std::string m_icon;
    std::unique_ptr<Glide> m_glide;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_OSD_LEVEL_TRACK_H_
