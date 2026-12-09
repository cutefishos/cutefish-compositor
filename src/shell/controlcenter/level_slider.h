// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_LEVEL_SLIDER_H_
#define CUTEFISH_SHELL_CONTROLCENTER_LEVEL_SLIDER_H_

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "base/timer.h"
#include "render/glass.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/tiles.h"
#include "ui/view.h"

namespace cutefish::ui {
class Label;
}

namespace cutefish::shell {

class DetailChevron;
class LevelSlider;
class SvgIcon;

// Draws the lenses held knobs lift into (LevelSlider::knobGlass()) over its
// window's content; a slider with no host above it keeps its plain knob.
class KnobGlassHost
{
public:
    virtual ~KnobGlassHost() = default;

    // A knob under it lifted, settled or moved.
    virtual void knobGlassChanged() = 0;
};

// A thin line, as on the Control Center's modules, whose knob shows only
// when asked (setKnobOpacity()).
class LevelSlider : public ui::View
{
public:
    static constexpr double kHeight = 22;
    static constexpr double kLineThickness = 4;
    static constexpr double kKnobWidth = 18;
    static constexpr double kKnobHeight = 12;
    // Held, the knob swells by this much as it lifts into a lens.
    static constexpr double kLiftedScale = 1.6;

    LevelSlider();

    void setRange(double from, double to, double stepSize);
    void setValue(double value);
    double visualValue() const { return m_visualValue; }
    double position() const;
    // The knob, from hidden (0) to shown (1).
    void setKnobOpacity(double opacity);
    double knobOpacity() const { return m_knobOpacity; }
    bool isPressed() const { return m_pressed; }
    // Lets go of a press whose release will never come, as when its window
    // hides under the pointer; `animated` lets the knob settle back.
    void cancelPress(bool animated = true);
    // From the white knob (0) to the lens it lifts into while held (1).
    double lift() const { return m_lift.value(); }
    // The lifted knob's lens, in window coordinates; none at rest.
    std::optional<render::BackdropItem> knobGlass() const;
    static render::GlassParams knobGlassParams();
    // Every lifted knob's lens under `root`.
    static std::vector<render::BackdropItem> knobGlass(const ui::View *root);
    // Lets go of every held slider under `root`, as its window goes.
    static void cancelPresses(ui::View *root);

    void wheel(const ui::ScrollEvent &event);

    std::function<void(double value)> onMoved;
    std::function<void()> onPressedChanged;

    bool acceptsPointer() const override { return true; }

protected:
    void paint(ui::Painter &painter) override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerMove(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    bool scroll(const ui::ScrollEvent &event) override;

private:
    void setFromFraction(double fraction);
    void dragTo(double x);
    void setVisualValue(double value);
    ui::RectF knobRect(double lift) const;
    KnobGlassHost *knobGlassHost() const;
    void knobGlassChanged() const;

    double m_from = 0;
    double m_to = 1;
    double m_stepSize = 0;
    double m_value = 0;
    double m_visualValue = 0;
    double m_knobOpacity = 0;
    bool m_pressed = false;
    bool m_settling = false;
    base::Timer m_settle;
    HoverFade m_lift;
};

// A slider module: its title over a line between two icons. Under the
// pointer the line shows its knob and, when the tile opens a detail page, a
// chevron by the title; a click anywhere off the line opens it.
class TileSlider : public ui::View
{
public:
    static constexpr double kHeight = panel::kModuleCell;
    static constexpr double kPadding = 16;
    // The large icon and the chevron end this far in from the tile's end.
    static constexpr double kTrailingPadding = 12;
    // The line's centre, from the tile's top.
    static constexpr double kLineCentre = 42;
    static constexpr double kSmallIcon = 12;
    static constexpr double kLargeIcon = 18;

    explicit TileSlider(std::string title);

    // A slider module's title over its line between its icons, in a module
    // `width` wide; the title stops `titleEnd` short of its end.
    static void layoutModule(double width, double scale, double titleEnd, ui::Label *title, SvgIcon *small,
                             SvgIcon *large, LevelSlider *slider);

    LevelSlider *slider() const { return m_slider; }
    void setTitle(std::string title);
    // `small` is the icon at the low end, `large` at the high end.
    void setIcons(std::string small, std::string large);
    void setHasDetail(bool detail);
    bool hasDetail() const { return m_hasDetail; }
    DetailChevron *chevron() const { return m_chevron; }
    double heightForWidth(double width) const override;
    ui::SizeF sizeHint() const override;

    std::function<void()> onDetail;

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override;
    bool scroll(const ui::ScrollEvent &event) override;
    void hoverChanged() override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;

private:
    void updateKnob();

    ui::Label *m_title;
    SvgIcon *m_small;
    SvgIcon *m_large;
    LevelSlider *m_slider;
    DetailChevron *m_chevron;
    HoverFade m_knob;
    bool m_hasDetail = false;
    bool m_pressed = false;
};

double snapToDevice(double value, double scale);
double alignedLabelTop(const ui::Label *label, double textBaseline, double scale);
double alignedLabelHeight(const ui::Label *label, double textBaseline, double scale);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_LEVEL_SLIDER_H_
