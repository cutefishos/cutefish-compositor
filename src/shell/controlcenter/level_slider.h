// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_LEVEL_SLIDER_H_
#define CUTEFISH_SHELL_CONTROLCENTER_LEVEL_SLIDER_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/timer.h"
#include "render/glass.h"
#include "shell/controlcenter/panel_style.h"
#include "ui/view.h"

namespace cutefish::ui {
class Animation;
class Label;
}

namespace cutefish::shell {

class DetailChevron;
class HoverFade;
class LevelTrack;
class SvgIcon;

// Draws a slider's glass (LevelSlider::glassItems()) over its window's
// content: the track, the knob resting on it and, while held under a look
// that lifts it, the lens the knob grows into. A slider with no host above
// it keeps its painted knob.
class SliderGlassHost
{
public:
    virtual ~SliderGlassHost() = default;

    // A slider under it was laid out, lifted, settled or moved.
    virtual void sliderGlassChanged() = 0;
};

using KnobGlassHost = SliderGlassHost;

class LevelSlider : public ui::View
{
public:
    static constexpr double kHeight = 22;
    // Held, a knob the look lifts into a lens grows by this much; a line's
    // small knob by a little more.
    static constexpr double kLiftedScale = 1.5;
    static constexpr double kLineLiftedScale = 1.6;

    LevelSlider();
    ~LevelSlider() override;

    void setRange(double from, double to, double stepSize);
    void setValue(double value);
    double visualValue() const { return m_visualValue; }
    double position() const;
    void setIcon(std::string file);
    const std::string &icon() const;
    // A thin line, as on the Control Center's separate modules, in place of
    // the capsule: its icons are its owner's, at its ends.
    void setLine(bool line);
    bool isLine() const;
    // Where the fill ends at `position`, in the slider's coordinates.
    double fillEnd(double position) const;
    // A value set from outside glides to its place rather than snaps.
    void setGlides(bool glides) { m_glides = glides; }
    // The knob's own showing, from none (0) to whole (1), for a slider that
    // shows it only under the pointer.
    void setKnobOpacity(double opacity);
    double knobOpacity() const { return m_knobOpacity; }
    bool isPressed() const { return m_pressed; }
    // Lets go of a press whose release will never come, as when its window
    // goes under the pointer.
    void cancelPress();
    // From the solid knob (0) to the lens it lifts into while held (1).
    double lift() const { return m_lift; }
    // The lifted knob's lens, in window coordinates; none at rest.
    std::optional<render::BackdropItem> knobGlass() const;
    // All of this slider's glass in window coordinates: its track, the knob
    // resting on it (fading as the knob lifts) and the lifted lens.
    std::vector<render::BackdropItem> glassItems() const;
    // `side` is the lifted knob's smaller side.
    static render::GlassParams knobGlassParams(double side = kHeight * kLiftedScale);
    // Every lifted knob's lens under `root`.
    static std::vector<render::BackdropItem> knobGlass(const ui::View *root);
    // Every slider's glass under `root`.
    static std::vector<render::BackdropItem> glass(const ui::View *root);
    // Lets go of every held slider under `root`.
    static void cancelPresses(ui::View *root);

    void wheel(const ui::ScrollEvent &event);

    std::function<void(double value)> onMoved;
    std::function<void()> onPressedChanged;

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerMove(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    bool scroll(const ui::ScrollEvent &event) override;

private:
    void setFromFraction(double fraction);
    void dragTo(double x);
    void setVisualValue(double value);
    void setLifted(bool lifted, bool animated = true);
    void setLift(double lift);
    void setPressed(bool pressed);
    void updateKnob();
    SliderGlassHost *sliderGlassHost() const;
    void notifyGlassHost() const;

    LevelTrack *m_track;
    double m_from = 0;
    double m_to = 1;
    double m_stepSize = 0;
    double m_value = 0;
    double m_visualValue = 0;
    bool m_pressed = false;
    bool m_settling = false;
    bool m_gliding = false;
    bool m_glides = false;
    double m_knobOpacity = 1;
    base::Timer m_settle;
    std::unique_ptr<ui::Animation> m_liftAnimation;
    double m_lift = 0;
    double m_liftFrom = 0;
    double m_liftTarget = 0;
};

class TileSlider : public ui::View
{
public:
    // As a separate module: one cell high, its title over a line between
    // two icons.
    static constexpr double kModuleHeight = panel::kModuleCell;
    static constexpr double kModulePadding = 16;
    // The large icon and the chevron end this far in from the module's end.
    static constexpr double kModuleTrailing = 12;
    // The line's centre, from the module's top.
    static constexpr double kLineCentre = 42;
    static constexpr double kSmallIcon = 12;
    static constexpr double kLargeIcon = 18;

    explicit TileSlider(std::string title);
    ~TileSlider() override;

    // A separate module's presentation: under the pointer the line shows its
    // knob and, where the module opens a detail page, a chevron by the title.
    void setModule(bool module);
    bool isModule() const { return m_module; }
    // `small` is the icon at the line's low end, `large` at its high end.
    void setIcons(std::string small, std::string large);
    SvgIcon *smallIcon() const { return m_small; }
    SvgIcon *largeIcon() const { return m_large; }
    ui::Label *titleLabel() const { return m_title; }
    // A module's title over its line between its icons, in a module `width`
    // wide; the title stops `titleEnd` short of its end.
    static void layoutModule(double width, double scale, double titleEnd, ui::Label *title, SvgIcon *small,
                             SvgIcon *large, LevelSlider *slider);

    LevelSlider *slider() const { return m_slider; }
    void setTitle(std::string title);
    void setHasDetail(bool detail);
    bool hasDetail() const { return m_hasDetail; }
    DetailChevron *chevron() const { return m_chevron; }
    double heightForWidth(double width) const override;
    ui::SizeF sizeHint() const override;
    // A title over a slider as the tile has them, `width` wide in all, with
    // `trailing` kept free at the title's end; and how tall that is.
    static void layoutTitled(ui::Label *title, LevelSlider *slider, double width, double scale, double trailing = 0);
    static double titledHeight(const ui::Label *title, double scale);

    std::function<void()> onDetail;

    bool acceptsPointer() const override { return m_hasDetail || m_module; }

protected:
    void layout() override;
    void paint(ui::Painter &painter) override;
    void hoverChanged() override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    bool scroll(const ui::ScrollEvent &event) override;

private:
    void layoutAsModule();
    void updateKnob();

    ui::Label *m_title;
    DetailChevron *m_chevron;
    LevelSlider *m_slider;
    SvgIcon *m_small;
    SvgIcon *m_large;
    std::unique_ptr<HoverFade> m_knob;
    bool m_module = false;
    bool m_hasDetail = false;
    bool m_detailPressed = false;
};

double snapToDevice(double value, double scale);
double alignedLabelTop(const ui::Label *label, double textBaseline, double scale);
double alignedLabelHeight(const ui::Label *label, double textBaseline, double scale);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_LEVEL_SLIDER_H_
