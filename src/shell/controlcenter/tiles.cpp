// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/tiles.h"

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "base/url.h"
#include "shell/controlcenter/panel_style.h"
#include "ui/animation.h"
#include "ui/icon.h"
#include "ui/geometry.h"
#include "ui/image_view.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"

using cutefish::i18n::format;
using cutefish::i18n::tr;

namespace cutefish::shell {

void SvgIcon::setFile(std::string file)
{
    if (file == m_file)
        return;
    m_file = std::move(file);
    requestPaint();
}

void SvgIcon::setTint(std::optional<ui::Color> tint)
{
    m_tint = tint;
    requestPaint();
}

void SvgIcon::paint(ui::Painter &painter)
{
    if (m_file.empty())
        return;
    const ui::Rect device = painter.snappedRect(localRect());
    const double scale = painter.scale();
    const ui::PointF offset = painter.offset();
    painter.drawSvg(m_file,
                    {device.x / scale - offset.x, device.y / scale - offset.y, device.width / scale,
                     device.height / scale},
                    m_tint);
}

HoverFade::HoverFade(ui::View *owner, std::function<void(double value)> apply)
    : m_owner(owner)
    , m_apply(std::move(apply))
{
}

HoverFade::~HoverFade() = default;

void HoverFade::setShown(bool shown)
{
    const double target = shown ? 1 : 0;
    if (target == m_target)
        return;
    m_target = target;
    ui::Window *window = m_owner->window();
    if (!window) {
        if (m_animation)
            m_animation->stop();
        set(target);
        return;
    }
    if (!m_animation || m_animationWindow != window) {
        m_animation = std::make_unique<ui::Animation>(window);
        m_animationWindow = window;
        m_animation->setDuration(panel::kHoverFade);
        m_animation->setEasing(ui::Animation::Easing::OutQuad);
        m_animation->onUpdate = [this](double t) { set(m_from + (m_target - m_from) * t); };
    }
    m_animation->stop();
    m_from = m_value;
    m_animation->start();
}

void HoverFade::jumpTo(bool shown)
{
    m_target = shown ? 1 : 0;
    if (m_animation)
        m_animation->stop();
    set(m_target);
}

void HoverFade::set(double value)
{
    if (value == m_value)
        return;
    m_value = value;
    if (m_apply)
        m_apply(value);
}

DetailChevron::DetailChevron()
    : m_fade(this, [this](double value) {
        setOpacity(value);
        setVisible(value > 0);
    })
{
    m_icon = addChild<SvgIcon>();
    m_icon->setFile(panel::artwork("chevron-right", true));
    setOpacity(0);
    setVisible(false);
}

void DetailChevron::layout()
{
    m_icon->setTint(panel::moduleChevronColor());
    m_icon->setGeometry(localRect());
}

CardItem::CardItem()
{
    m_svg = addChild<SvgIcon>();
    m_glyph = addChild<ui::Icon>(std::string(), kIconSize);
    m_glyph->setVisible(false);
    m_title = addChild<ui::Label>();
    m_title->setElide(ui::Label::Elide::Right);
    m_title->setWeight(panel::kModuleTitleWeight);
    // A long title, such as Do Not Disturb, takes a second line.
    m_title->setWrap(true);
    m_title->setMaximumLineCount(2);
    m_status = addChild<ui::Label>();
    m_status->setWeight(panel::kModuleDetailWeight);
    // A long network name takes a second line.
    m_status->setWrap(true);
    m_status->setMaximumLineCount(2);
    m_status->setElide(ui::Label::Elide::Right);
    m_chevron = addChild<DetailChevron>();
    setTracksHover(true);
}

CardItem::~CardItem() = default;

void CardItem::setShape(Shape shape)
{
    if (shape == m_shape)
        return;
    m_shape = shape;
    requestLayout();
    requestPaint();
}

void CardItem::setArtwork(std::string name)
{
    m_artwork = std::move(name);
    m_glyph->setVisible(false);
    m_svg->setVisible(true);
    updateIcon();
}

void CardItem::setGlyph(std::string name)
{
    m_artwork.clear();
    m_glyph->setIconName(std::move(name));
    m_glyph->setVisible(true);
    m_svg->setVisible(false);
    updateIcon();
}

void CardItem::setChecked(bool checked)
{
    if (checked == m_checked)
        return;
    m_checked = checked;
    updateIcon();
    requestPaint();
}

void CardItem::setTitle(std::string title)
{
    if (title != m_title->text()) {
        setName(title);
        m_title->setText(std::move(title));
        requestLayout();
    }
}

const std::string &CardItem::title() const
{
    return m_title->text();
}

void CardItem::setStatus(std::string status)
{
    if (status != m_status->text()) {
        m_status->setText(std::move(status));
        requestLayout();
    }
}

void CardItem::setHasDetail(bool detail)
{
    m_hasDetail = detail;
    if (!detail)
        m_chevron->setShown(false);
    requestLayout();
}

void CardItem::hoverChanged()
{
    m_chevron->setShown(isHovered() && m_hasDetail && m_shape == Shape::Pill);
}

ui::RectF CardItem::plateRect() const
{
    if (m_shape == Shape::Circle)
        return localRect();
    return {kPlateGap, (geometry().height - kPlateSize) / 2, kPlateSize, kPlateSize};
}

bool CardItem::onPlate(const ui::PointF &point) const
{
    const ui::RectF plate = plateRect();
    const double dx = point.x - (plate.x + plate.width / 2);
    const double dy = point.y - (plate.y + plate.height / 2);
    return dx * dx + dy * dy <= plate.width * plate.width / 4;
}

void CardItem::updateIcon()
{
    // A pill's lit disc carries the accent; a lit circle, all disc, a dark
    // glyph.
    const ui::Color color = !m_checked ? panel::moduleTextColor()
            : m_shape == Shape::Circle ? panel::moduleCircleOnGlyphColor()
                                       : panel::moduleOnGlyphColor();
    if (!m_artwork.empty()) {
        m_svg->setFile(panel::artwork(m_artwork, true));
        m_svg->setTint(color);
    }
    m_glyph->setColor(color);
}

void CardItem::layout()
{
    const ui::Theme &theme = ui::Theme::current();
    updateIcon();
    const bool circle = m_shape == Shape::Circle;
    const double iconSize = circle ? kCircleIconSize : kIconSize;
    const ui::RectF plate = plateRect();
    const ui::RectF icon {plate.x + (plate.width - iconSize) / 2, plate.y + (plate.height - iconSize) / 2, iconSize,
                          iconSize};
    m_glyph->setSize(iconSize);
    m_svg->setGeometry(icon);
    m_glyph->setGeometry(icon);

    m_title->setVisible(!circle);
    m_status->setVisible(!circle && !m_status->text().empty());
    if (circle)
        return;
    // The chevron sits close to the end, across from the disc.
    const double chevronSize = DetailChevron::kSize;
    m_chevron->setGeometry({geometry().width - kChevronInset - chevronSize, (geometry().height - chevronSize) / 2,
                            chevronSize, chevronSize});

    const double height = geometry().height;
    m_title->setColor(panel::moduleTextColor());
    m_status->setFontSize(theme.smallFontSize());
    m_status->setColor(panel::moduleSecondaryTextColor());
    // The text runs from just past the disc up to the chevron's glyph, which
    // is narrower than its box.
    const double right = geometry().width - (m_hasDetail ? kChevronInset + DetailChevron::kSize - 3 : kPlateGap);
    const double x = plate.x + plate.width + kTextGap;
    const double width = std::max(0.0, right - x);
    const double titleHeight = m_title->heightForWidth(width);
    const double statusHeight = m_status->isVisible() ? m_status->heightForWidth(width) : 0;
    const double top = (height - titleHeight - statusHeight) / 2;
    m_title->setGeometry({x, top, width, titleHeight});
    m_status->setGeometry({x, top + titleHeight, width, statusHeight});
}

void CardItem::paint(ui::Painter &painter)
{
    const bool pressed = m_pressed && m_platePressed;
    const ui::Color plate = m_checked ? panel::moduleOnColor(pressed) : panel::moduleFillColor(pressed);
    if (m_shape == Shape::Circle) {
        if (!m_checked && !pressed)
            return;
        const ui::RectF rect = localRect();
        painter.fillRoundedRect(rect, rect.width / 2, plate);
        return;
    }
    const ui::RectF rect = panel::parityPlate(plateRect(), kIconSize, painter.scale());
    painter.fillRoundedRect(rect, rect.width / 2, plate);
}

void CardItem::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left)
        return;
    m_pressed = true;
    m_platePressed = !m_hasDetail || onPlate(event.position);
    requestPaint();
}

void CardItem::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_pressed)
        return;
    m_pressed = false;
    requestPaint();
    const ui::RectF rect = localRect();
    const bool inside = event.position.x >= 0 && event.position.y >= 0 && event.position.x < rect.width
            && event.position.y < rect.height;
    if (!inside)
        return;
    if (m_platePressed) {
        if ((!m_hasDetail || onPlate(event.position)) && onClicked)
            onClicked();
    } else if (!onPlate(event.position) && onDetail) {
        onDetail();
    }
}

IconButton::IconButton()
    : m_surface(panel::theme().background)
{
    m_icon = addChild<SvgIcon>();
    setTracksHover(true);
}

void IconButton::setFile(std::string file)
{
    m_icon->setFile(std::move(file));
}

void IconButton::setTint(std::optional<ui::Color> tint)
{
    m_icon->setTint(tint);
}

void IconButton::setSurfaceColor(ui::Color color)
{
    m_surface = color;
    requestPaint();
}

void IconButton::setFilled(bool filled)
{
    m_filled = filled;
    requestPaint();
}

void IconButton::setIconSize(double size)
{
    m_iconSize = size;
    requestLayout();
}

void IconButton::layout()
{
    const double size = m_iconSize > 0 ? m_iconSize : geometry().height * 0.75;
    m_icon->setGeometry({(geometry().width - size) / 2, (geometry().height - size) / 2, size, size});
}

void IconButton::paint(ui::Painter &painter)
{
    const bool pressed = isEnabled() && m_pressed && m_inside;
    const ui::RectF rect = localRect();
    if (m_filled) {
        painter.fillRoundedRect(rect, rect.height / 2, panel::moduleFillColor(pressed));
        return;
    }
    if (!isEnabled() || !isHovered())
        return;
    const bool dark = panel::isDark(m_surface);
    const ui::Color color = panel::on(m_surface, pressed ? (dark ? 0.3 : 0.2) : (dark ? 0.2 : 0.1));
    painter.fillRoundedRect(rect, rect.height / 2, color);
}

void IconButton::hoverChanged()
{
    requestPaint();
}

void IconButton::enabledChanged()
{
    if (!isEnabled())
        m_pressed = false;
    requestPaint();
}

void IconButton::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !isEnabled())
        return;
    m_pressed = true;
    m_inside = true;
    requestPaint();
}

void IconButton::pointerMove(const ui::PointerEvent &event)
{
    if (!m_pressed)
        return;
    const ui::RectF rect = localRect();
    const bool inside = event.position.x >= 0 && event.position.y >= 0 && event.position.x < rect.width
            && event.position.y < rect.height;
    if (inside != m_inside) {
        m_inside = inside;
        requestPaint();
    }
}

void IconButton::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_pressed)
        return;
    pointerMove(event);
    m_pressed = false;
    requestPaint();
    if (m_inside && isEnabled() && onClicked)
        onClicked();
}

static constexpr double kButtonSize = 32;
static constexpr double kMediaPadding = 16;
// One gap from the tile's corner, so its corner follows the tile's.
static constexpr double kArtRadius = panel::kMediaRadius - kMediaPadding;

MediaTile::MediaTile()
{
    m_cover = addChild<SvgIcon>();
    m_art = addChild<ui::ImageView>();
    m_art->setFillMode(ui::ImageView::FillMode::PreserveAspectFit);
    m_art->setCornerRadius(kArtRadius, ui::Corners::Continuous);
    m_art->setVisible(false);
    m_art->onStatusChanged = [this](ui::ImageView::Status status) {
        m_artReady = status == ui::ImageView::Status::Ready;
        m_art->setVisible(m_artReady);
        m_cover->setVisible(!m_artReady);
        requestPaint();
    };
    m_title = addChild<ui::Label>();
    m_title->setElide(ui::Label::Elide::Right);
    m_title->setWeight(panel::kModuleTitleWeight);
    m_artist = addChild<ui::Label>();
    m_artist->setWeight(panel::kModuleDetailWeight);
    m_artist->setElide(ui::Label::Elide::Right);
    m_previous = addChild<IconButton>();
    m_play = addChild<IconButton>();
    m_next = addChild<IconButton>();
    m_previous->onClicked = [this] {
        if (onPrevious)
            onPrevious();
    };
    m_play->onClicked = [this] {
        if (m_state.playing ? bool(onPause) : bool(onPlay))
            (m_state.playing ? onPause : onPlay)();
    };
    m_next->onClicked = [this] {
        if (onNext)
            onNext();
    };
    setState({});
}

void MediaTile::setState(const MediaState &state)
{
    m_state = state;
    const bool control = state.hasPlayer && state.canControl;
    m_previous->setEnabled(control && state.canGoPrevious);
    m_play->setEnabled(control && (state.playing ? state.canPause : state.canPlay));
    m_next->setEnabled(control && state.canGoNext);
    for (IconButton *button : {m_previous, m_play, m_next})
        button->setOpacity(button->isEnabled() ? 1 : 0.35);
    std::string title = tr("Not Playing");
    if (state.hasPlayer)
        title = !state.title.empty() ? state.title : state.identity;
    m_title->setText(std::move(title));
    m_artist->setText(state.hasPlayer ? state.artist : std::string());
    updateArtwork();
    requestLayout();
}

void MediaTile::updateArtwork()
{
    m_cover->setFile(panel::artwork("media-cover", true));
    m_previous->setFile(panel::artwork("media-skip-backward-symbolic", true));
    m_play->setFile(panel::artwork(m_state.playing ? "media-playback-pause-symbolic"
                                                   : "media-playback-start-symbolic",
                                   true));
    m_next->setFile(panel::artwork("media-skip-forward-symbolic", true));
    for (IconButton *button : {m_previous, m_play, m_next}) {
        button->setTint(panel::moduleTextColor());
        button->setSurfaceColor(panel::tileInkColor());
    }

    std::string path;
    if (m_state.hasPlayer && base::url::isLocalFile(m_state.artUrl))
        path = base::url::toLocalFile(m_state.artUrl).value_or(std::string());
    else if (m_state.hasPlayer && m_state.artUrl.starts_with("/"))
        path = m_state.artUrl;
    if (path != m_art->source()) {
        m_artReady = false;
        m_art->setVisible(false);
        m_cover->setVisible(true);
        m_art->setSource(path);
    }
}

void MediaTile::layout()
{
    const ui::Theme &theme = ui::Theme::current();
    updateArtwork();
    const double padding = kMediaPadding;
    const double width = geometry().width;
    const double height = geometry().height;
    const ui::RectF art {padding, padding, kArtSize, kArtSize};
    m_cover->setGeometry(art);
    m_art->setGeometry(art);
    m_art->setSourceSize({kArtSize, kArtSize});

    const double buttonY = height - padding / 2 - kButtonSize;
    const double step = (width - 2 * padding - kButtonSize) / 2;
    m_previous->setGeometry({padding, buttonY, kButtonSize, kButtonSize});
    m_play->setGeometry({padding + step, buttonY, kButtonSize, kButtonSize});
    m_next->setGeometry({padding + 2 * step, buttonY, kButtonSize, kButtonSize});

    m_title->setColor(panel::moduleTextColor());
    m_artist->setFontSize(theme.smallFontSize());
    m_artist->setColor(panel::moduleSecondaryTextColor());
    m_artist->setVisible(!m_artist->text().empty());
    const double textWidth = std::max(0.0, width - 2 * padding);
    const double titleHeight = m_title->sizeHint().height;
    const double artistHeight = m_artist->isVisible() ? m_artist->sizeHint().height : 0;
    const double top = art.y + art.height + theme.smallSpacing;
    m_title->setGeometry({padding, top, textWidth, titleHeight});
    m_artist->setGeometry({padding, top + titleHeight, textWidth, artistHeight});
}

void MediaTile::paint(ui::Painter &painter)
{
    if (m_artReady)
        return;
    painter.fillRoundedRect(m_cover->geometry(), kArtRadius, panel::moduleFillColor(), ui::Corners::Continuous);
}

// A disc in the colour of the most private device in use, its glyph in white.
class DeviceUsersTile::Badge final : public ui::View
{
public:
    static constexpr double kGlyphInset = 4;

    Badge() { m_glyph = addChild<SvgIcon>(); }

    void set(ui::Color color, std::string glyph)
    {
        m_color = color;
        m_glyph->setFile(std::move(glyph));
        requestPaint();
    }

protected:
    void layout() override
    {
        const ui::RectF rect = localRect();
        m_glyph->setGeometry({kGlyphInset, kGlyphInset, rect.width - 2 * kGlyphInset, rect.height - 2 * kGlyphInset});
    }

    void paint(ui::Painter &painter) override
    {
        const ui::RectF rect = localRect();
        painter.fillRoundedRect(rect, rect.height / 2, m_color);
    }

private:
    SvgIcon *m_glyph;
    ui::Color m_color = ui::accent::purple;
};

DeviceUsersTile::DeviceUsersTile()
{
    m_badge = addChild<Badge>();
    m_names = addChild<ui::Label>();
    m_names->setWeight(panel::kModuleTitleWeight);
    m_names->setElide(ui::Label::Elide::Right);
}

void DeviceUsersTile::setUsers(const std::vector<DeviceUser> &users)
{
    if (users == m_users)
        return;
    m_users = users;
    const auto uses = [this](bool DeviceUser::*device) {
        return std::any_of(m_users.begin(), m_users.end(), [device](const DeviceUser &user) { return user.*device; });
    };
    if (uses(&DeviceUser::camera))
        m_badge->set(ui::accent::green, panel::artwork("camera", true));
    else if (uses(&DeviceUser::microphone))
        m_badge->set(ui::accent::orange, panel::artwork("microphone", true));
    else
        m_badge->set(ui::accent::purple, panel::artwork("audio-volume-high-symbolic", true));
    std::string names;
    for (const DeviceUser &user : m_users) {
        if (!names.empty())
            names += ", ";
        names += user.name;
    }
    m_names->setText(names);
    requestLayout();
}

double DeviceUsersTile::widthFor(double limit) const
{
    if (m_users.empty())
        return 0;
    const double whole = kBadgeInset + kBadgeSize + kTextGap + std::ceil(m_names->sizeHint().width) + kTrailingPadding;
    return std::min(whole, limit);
}

void DeviceUsersTile::layout()
{
    const ui::RectF rect = localRect();
    m_badge->setGeometry({kBadgeInset, kBadgeInset, kBadgeSize, kBadgeSize});
    const double x = kBadgeInset + kBadgeSize + kTextGap;
    const double height = m_names->sizeHint().height;
    m_names->setColor(panel::moduleTextColor());
    m_names->setGeometry({x, (rect.height - height) / 2, std::max(0.0, rect.width - x - kTrailingPadding), height});
}

void DeviceUsersTile::pointerPress(const ui::PointerEvent &event)
{
    m_pressed = event.button == ui::MouseButton::Left;
}

void DeviceUsersTile::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_pressed)
        return;
    m_pressed = false;
    const ui::RectF rect = localRect();
    if (event.position.x >= 0 && event.position.y >= 0 && event.position.x < rect.width
        && event.position.y < rect.height && onClicked)
        onClicked();
}

} // namespace cutefish::shell
