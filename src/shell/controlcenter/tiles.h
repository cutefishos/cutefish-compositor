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
    const std::string &file() const { return m_file; }
    void setTint(std::optional<ui::Color> tint);
    const std::optional<ui::Color> &tint() const { return m_tint; }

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

class DetailChevron : public ui::Icon
{
public:
    static constexpr double kSize = 12;
    // On a separate module.
    static constexpr double kModuleSize = 14;

    DetailChevron();
    ~DetailChevron() override;

    void setShown(bool shown);

private:
    std::unique_ptr<ui::Animation> m_fade;
    double m_from = 0;
    double m_to = 0;
};

class CardItem : public ui::View
{
public:
    // A tile with its title and status, or, as a separate module, a pill
    // with the same or a circle that is all plate.
    enum class Shape {
        Tile,
        Pill,
        Circle,
    };

    static constexpr double kPlateSize = 28;
    static constexpr double kIconSize = 16;
    static constexpr double kHeight = kPlateSize + 12 * 2 + 4;
    // A separate module's: the disc keeps one gap to the pill's edges.
    static constexpr double kModulePlateGap = 13;
    static constexpr double kModulePlateSize = panel::kModuleCell - 2 * kModulePlateGap;
    static constexpr double kModuleIconSize = 18;
    static constexpr double kCircleIconSize = 24;
    // From the disc to the title, and from the chevron's box to the end.
    static constexpr double kModuleTextGap = 7;
    static constexpr double kModuleChevronInset = 8;

    CardItem();
    ~CardItem() override;

    void setShape(Shape shape);
    Shape shape() const { return m_shape; }
    void setArtwork(std::string name);
    void setGlyph(std::string name);
    void setChecked(bool checked);
    bool isChecked() const { return m_checked; }
    void setTitle(std::string title);
    void setStatus(std::string status);
    void setHasDetail(bool detail);
    bool hasDetail() const { return m_hasDetail; }
    // In the card's coordinates.
    ui::RectF plateRect() const;
    DetailChevron *chevron() const { return m_chevron; }
    SvgIcon *artwork() const { return m_svg; }
    ui::Label *titleLabel() const { return m_title; }
    ui::Label *statusLabel() const { return m_status; }

    std::function<void()> onClicked;
    std::function<void()> onDetail;

    ui::SizeF sizeHint() const override { return {0, kHeight}; }
    bool acceptsPointer() const override { return true; }

protected:
    void layout() override;
    void paint(ui::Painter &painter) override;
    void hoverChanged() override;
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;

private:
    void updateIcon();
    bool onPlate(const ui::PointF &point) const;
    bool isModule() const { return m_shape != Shape::Tile; }
    double iconSize() const;
    void layoutModule();

    Shape m_shape = Shape::Tile;
    std::string m_artwork;
    bool m_checked = false;
    bool m_pressed = false;
    bool m_hasDetail = false;
    bool m_platePressed = false;
    SvgIcon *m_svg;
    ui::Icon *m_glyph;
    DetailChevron *m_chevron;
    ui::Label *m_title;
    ui::Label *m_status;
};

class IconButton : public ui::View
{
public:
    IconButton();

    void setFile(std::string file);
    void setTint(std::optional<ui::Color> tint);
    void setSurfaceColor(ui::Color color);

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
    bool m_pressed = false;
    bool m_inside = false;
};

class MediaTile : public ui::View
{
public:
    static constexpr double kHeight = 60;
    // As a square: its cover, its buttons, and what it keeps to its edges.
    static constexpr double kArtSize = 44;
    static constexpr double kSquareButtonSize = 32;
    static constexpr double kSquarePadding = 16;

    MediaTile();

    // A square with the cover over the title and the buttons along the
    // bottom, rather than a row.
    void setSquare(bool square);

    void setState(const MediaState &state);
    IconButton *previousButton() const { return m_previous; }
    IconButton *playButton() const { return m_play; }
    IconButton *nextButton() const { return m_next; }
    ui::Label *titleLabel() const { return m_title; }

    std::function<void()> onPrevious;
    std::function<void()> onPlay;
    std::function<void()> onPause;
    std::function<void()> onNext;
    // A press on the card itself, not on a button: opens the media page.
    std::function<void()> onExpand;

    ui::SizeF sizeHint() const override { return {0, kHeight}; }
    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    void layout() override;
    void paint(ui::Painter &painter) override;

private:
    void updateArtwork();
    void layoutSquare();

    MediaState m_state;
    SvgIcon *m_cover;
    ui::ImageView *m_art;
    ui::Label *m_title;
    ui::Label *m_artist;
    IconButton *m_previous;
    IconButton *m_play;
    IconButton *m_next;
    bool m_square = false;
    bool m_artReady = false;
    bool m_pressed = false;
};

class DeviceUsersTile : public ui::View
{
public:
    static constexpr double kIconSize = 20;
    // As a capsule over separate modules.
    static constexpr double kCapsuleHeight = 26;
    static constexpr double kBadgeSize = 18;
    static constexpr double kBadgeInset = (kCapsuleHeight - kBadgeSize) / 2;
    static constexpr double kCapsuleTextGap = 6;
    static constexpr double kCapsuleTrailing = 12;

    DeviceUsersTile();

    // A small capsule: a badge in the colour of the most private device in
    // use, then the applications' names; rather than a row for each.
    void setCapsule(bool capsule);
    bool isCapsule() const { return m_capsule; }
    // The capsule's width with every name whole, at most `limit`.
    double widthFor(double limit) const;
    ui::Label *names() const { return m_names; }

    void setUsers(const std::vector<DeviceUser> &users);
    const std::vector<DeviceUser> &users() const { return m_users; }
    void retranslate();

    double heightForWidth(double width) const override;
    ui::SizeF sizeHint() const override { return {0, heightForWidth(0)}; }

protected:
    void layout() override;
    void paint(ui::Painter &painter) override;

private:
    class Badge;
    struct Row {
        ui::View *icon;
        ui::Label *sentence;
        ui::Color dot;
    };

    void rebuild();

    double sentenceWidth(double width) const;
    double rowHeight(const Row &row, double width) const;
    double inset() const;

    std::vector<DeviceUser> m_users;
    std::vector<Row> m_rows;
    Badge *m_badge = nullptr;
    ui::Label *m_names = nullptr;
    bool m_capsule = false;
};

std::string deviceUsageText(const DeviceUser &user);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_TILES_H_
