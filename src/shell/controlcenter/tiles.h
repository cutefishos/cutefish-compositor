// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_TILES_H_
#define CUTEFISH_SHELL_CONTROLCENTER_TILES_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "shell/controlcenter/control_center_services.h"
#include "shell/controlcenter/panel_style.h"
#include "ui/icon.h"
#include "ui/view.h"

namespace cutefish::ui {
class Animation;
class ImageView;
class Label;
class Window;
} // namespace cutefish::ui

namespace cutefish::shell {

class SvgIcon : public ui::View
{
public:
    void setFile(std::string file);
    void setTint(std::optional<ui::Color> tint);

protected:
    void paint(ui::Painter &painter) override;

private:
    std::string m_file;
    std::optional<ui::Color> m_tint;
};

// A value that fades between 0 and 1 over panel::kHoverFade, for a module's
// hover affordances.
class HoverFade
{
public:
    HoverFade(ui::View *owner, std::function<void(double value)> apply);
    ~HoverFade();

    void setShown(bool shown);
    // There at once, without the fade.
    void jumpTo(bool shown);
    double value() const { return m_value; }

private:
    void set(double value);

    ui::View *m_owner;
    std::function<void(double)> m_apply;
    std::unique_ptr<ui::Animation> m_animation;
    ui::Window *m_animationWindow = nullptr;
    double m_value = 0;
    double m_from = 0;
    double m_target = 0;
};

// The chevron a module shows at its trailing edge under the pointer when a
// click on it opens a detail page.
class DetailChevron : public ui::View
{
public:
    static constexpr double kSize = 14;

    DetailChevron();

    void setShown(bool shown) { m_fade.setShown(shown); }
    double shown() const { return m_fade.value(); }

protected:
    void layout() override;

private:
    SvgIcon *m_icon;
    HoverFade m_fade;
};

// A toggle module: a pill with a disc, its title and status, or a circle
// that is all disc.
class CardItem : public ui::View
{
public:
    enum class Shape {
        Pill,
        Circle,
    };

    static constexpr double kHeight = panel::kModuleCell;
    // The disc keeps one gap to the pill's edges.
    static constexpr double kPlateGap = 13;
    static constexpr double kPlateSize = kHeight - 2 * kPlateGap;
    static constexpr double kIconSize = 18;
    static constexpr double kCircleIconSize = 24;
    // From the disc to the title, and from the chevron's box to the end.
    static constexpr double kTextGap = 7;
    static constexpr double kChevronInset = 8;

    CardItem();
    ~CardItem() override;

    void setShape(Shape shape);
    Shape shape() const { return m_shape; }
    void setArtwork(std::string name);
    void setGlyph(std::string name);
    void setChecked(bool checked);
    bool isChecked() const { return m_checked; }
    void setTitle(std::string title);
    const std::string &title() const;
    void setStatus(std::string status);
    void setHasDetail(bool detail);
    bool hasDetail() const { return m_hasDetail; }
    // In the card's coordinates; a circle is all plate. A pill with a detail
    // opens it from the rest, and shows a chevron under the pointer.
    ui::RectF plateRect() const;
    DetailChevron *chevron() const { return m_chevron; }

    std::function<void()> onClicked;
    std::function<void()> onDetail;

    ui::SizeF sizeHint() const override { return {0, kHeight}; }
    bool acceptsPointer() const override { return true; }

protected:
    void layout() override;
    void paint(ui::Painter &painter) override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    void hoverChanged() override;

private:
    void updateIcon();
    bool onPlate(const ui::PointF &point) const;

    Shape m_shape = Shape::Pill;
    std::string m_artwork;
    bool m_checked = false;
    bool m_pressed = false;
    bool m_hasDetail = false;
    bool m_platePressed = false;
    SvgIcon *m_svg;
    ui::Icon *m_glyph;
    ui::Label *m_title;
    ui::Label *m_status;
    DetailChevron *m_chevron;
};

class IconButton : public ui::View
{
public:
    IconButton();

    void setFile(std::string file);
    void setTint(std::optional<ui::Color> tint);
    void setSurfaceColor(ui::Color color);
    // A filled button shows its disc at rest, not only under the pointer.
    void setFilled(bool filled);
    // Zero is three quarters of the button.
    void setIconSize(double size);

    std::function<void()> onClicked;

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override;
    void paint(ui::Painter &painter) override;
    void hoverChanged() override;
    void enabledChanged() override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerMove(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;

private:
    SvgIcon *m_icon;
    ui::Color m_surface;
    double m_iconSize = 0;
    bool m_filled = false;
    bool m_pressed = false;
    bool m_inside = false;
};

// Now Playing, a square of two by two cells.
class MediaTile : public ui::View
{
public:
    static constexpr double kHeight = 2 * panel::kModuleCell + panel::kModuleGap;
    static constexpr double kArtSize = 44;

    MediaTile();

    void setState(const MediaState &state);
    IconButton *previousButton() const { return m_previous; }
    IconButton *playButton() const { return m_play; }
    IconButton *nextButton() const { return m_next; }

    std::function<void()> onPrevious;
    std::function<void()> onPlay;
    std::function<void()> onPause;
    std::function<void()> onNext;

    ui::SizeF sizeHint() const override { return {0, kHeight}; }

protected:
    void layout() override;
    void paint(ui::Painter &painter) override;

private:
    void updateArtwork();

    MediaState m_state;
    SvgIcon *m_cover;
    ui::ImageView *m_art;
    ui::Label *m_title;
    ui::Label *m_artist;
    IconButton *m_previous;
    IconButton *m_play;
    IconButton *m_next;
    bool m_artReady = false;
};

// The applications using the camera or the microphone, as a small capsule
// over the modules: a badge in the device's colour, then their names. A
// click opens the page that allows each.
class DeviceUsersTile : public ui::View
{
public:
    static constexpr double kHeight = 26;
    static constexpr double kBadgeSize = 18;
    static constexpr double kBadgeInset = (kHeight - kBadgeSize) / 2;
    static constexpr double kTextGap = 6;
    static constexpr double kTrailingPadding = 12;

    DeviceUsersTile();

    void setUsers(const std::vector<DeviceUser> &users);
    const std::vector<DeviceUser> &users() const { return m_users; }
    // Its width with every name whole, at most `limit`.
    double widthFor(double limit) const;

    std::function<void()> onClicked;

    bool acceptsPointer() const override { return true; }
    double heightForWidth(double) const override { return m_users.empty() ? 0 : kHeight; }
    ui::SizeF sizeHint() const override { return {widthFor(1e6), heightForWidth(0)}; }

protected:
    void layout() override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;

private:
    class Badge;

    std::vector<DeviceUser> m_users;
    Badge *m_badge;
    ui::Label *m_names;
    bool m_pressed = false;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_TILES_H_
