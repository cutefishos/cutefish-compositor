// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/tiles.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "base/i18n.h"
#include "base/url.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/shell_style.h"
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

static constexpr std::chrono::milliseconds kChevronFade {150};

static constexpr ui::Color kLightArtwork = ui::Color::rgb(0x383838);
static constexpr ui::Color kWhite = ui::Color::rgb(0xFFFFFF);

void SvgIcon::setFile(std::string file)
{
    if (file == m_file)
        return;
    m_file = std::move(file);
    requestPaint();
}

void SvgIcon::setTint(std::optional<ui::Color> tint)
{
    if (m_tint == tint)
        return;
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
    : ui::Icon("chevron-right-small", kSize)
{
    setOpacity(0);
}

DetailChevron::~DetailChevron() = default;

void DetailChevron::setShown(bool shown)
{
    const double target = shown ? 1 : 0;
    if (!window()) {
        setOpacity(target);
        return;
    }
    if (!m_fade) {
        m_fade = std::make_unique<ui::Animation>(window());
        m_fade->setDuration(kChevronFade);
        m_fade->setEasing(ui::Animation::Easing::OutQuad);
        m_fade->onUpdate = [this](double t) { setOpacity(m_from + (m_to - m_from) * t); };
    }
    m_fade->stop();
    m_from = opacity();
    m_to = target;
    m_fade->start();
}

CardItem::CardItem()
{
    m_svg = addChild<SvgIcon>();
    m_glyph = addChild<ui::Icon>(std::string(), kIconSize);
    m_glyph->setVisible(false);
    m_chevron = addChild<DetailChevron>();
    m_chevron->setVisible(false);
    m_title = addChild<ui::Label>();
    m_title->setElide(ui::Label::Elide::Right);
    m_status = addChild<ui::Label>();
    m_status->setElide(ui::Label::Elide::Right);
}

CardItem::~CardItem() = default;

void CardItem::setShape(Shape shape)
{
    if (shape == m_shape)
        return;
    m_shape = shape;
    const bool module = isModule();
    m_title->setWeight(module ? panel::kModuleTitleWeight : 400);
    m_status->setWeight(module ? panel::kModuleDetailWeight : 400);
    // A long title, or a long network's name, takes a second line.
    for (ui::Label *label : {m_title, m_status}) {
        label->setWrap(module);
        label->setMaximumLineCount(module ? 2 : 0);
    }
    m_chevron->setSize(module ? DetailChevron::kModuleSize : DetailChevron::kSize);
    requestLayout();
    requestPaint();
}

double CardItem::iconSize() const
{
    return m_shape == Shape::Circle ? kCircleIconSize : isModule() ? kModuleIconSize : kIconSize;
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
        m_title->setText(std::move(title));
        requestLayout();
    }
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
    if (detail == m_hasDetail)
        return;
    m_hasDetail = detail;
    setTracksHover(detail);
    m_chevron->setVisible(detail);
    requestLayout();
}

ui::RectF CardItem::plateRect() const
{
    if (m_shape == Shape::Circle)
        return localRect();
    if (m_shape == Shape::Pill)
        return {kModulePlateGap, (geometry().height - kModulePlateSize) / 2, kModulePlateSize, kModulePlateSize};
    const double padding = ui::Theme::current().largeSpacing;
    return {padding, (geometry().height - kPlateSize) / 2, kPlateSize, kPlateSize};
}

bool CardItem::onPlate(const ui::PointF &point) const
{
    const ui::RectF plate = plateRect();
    const double dx = point.x - (plate.x + plate.width / 2);
    const double dy = point.y - (plate.y + plate.height / 2);
    return dx * dx + dy * dy <= plate.width * plate.width / 4;
}

void CardItem::hoverChanged()
{
    m_chevron->setShown(m_hasDetail && isHovered() && m_shape != Shape::Circle);
}

void CardItem::updateIcon()
{
    const bool white = panel::dark(this) || m_checked;
    // Lit, the glyph takes its colour from what lights the module.
    // A separate module's glyph is in its ink.
    const ui::Color color = m_checked ? panel::moduleOnGlyphColor(this, m_shape == Shape::Circle)
            : white ? (isModule() ? panel::moduleTextColor(this) : kWhite) : kLightArtwork;
    if (!m_artwork.empty()) {
        m_svg->setFile(panel::artwork(m_artwork, white));
        m_svg->setTint(white && color != kWhite ? std::optional<ui::Color>(color) : std::nullopt);
    }
    m_glyph->setColor(color);
}

// A pill's disc, then its title over its status up to the chevron at its
// end; a circle is its glyph alone.
void CardItem::layoutModule()
{
    const bool circle = m_shape == Shape::Circle;
    m_title->setVisible(!circle);
    m_status->setVisible(!circle && !m_status->text().empty());
    m_chevron->setVisible(m_hasDetail && !circle);
    if (circle)
        return;
    const ui::RectF plate = plateRect();
    const double height = geometry().height;
    const double chevron = DetailChevron::kModuleSize;
    m_chevron->setColor(panel::moduleChevronColor(this));
    m_chevron->setGeometry({geometry().width - kModuleChevronInset - chevron, (height - chevron) / 2, chevron,
                            chevron});
    m_title->setColor(panel::moduleTextColor(this));
    m_status->setFontSize(ui::Theme::current().smallFontSize());
    m_status->setColor(panel::secondaryTextColor(this));
    // The text runs from just past the disc up to the chevron's glyph, which
    // is narrower than its box.
    const double right = geometry().width - (m_hasDetail ? kModuleChevronInset + chevron - 3 : kModulePlateGap);
    const double x = plate.x + plate.width + kModuleTextGap;
    const double width = std::max(0.0, right - x);
    const double titleHeight = m_title->heightForWidth(width);
    const double statusHeight = m_status->isVisible() ? m_status->heightForWidth(width) : 0;
    const double top = (height - titleHeight - statusHeight) / 2;
    m_title->setGeometry({x, top, width, titleHeight});
    m_status->setGeometry({x, top + titleHeight, width, statusHeight});
}

void CardItem::layout()
{
    const ui::Theme &theme = ui::Theme::current();
    updateIcon();
    const double padding = theme.largeSpacing;
    const double height = geometry().height;
    const ui::RectF slot = plateRect();
    const double size = iconSize();
    const ui::RectF icon {slot.x + (slot.width - size) / 2, slot.y + (slot.height - size) / 2, size, size};
    m_glyph->setSize(size);
    m_svg->setGeometry(icon);
    m_glyph->setGeometry(icon);
    if (isModule()) {
        layoutModule();
        return;
    }
    m_title->setVisible(true);
    m_chevron->setVisible(m_hasDetail);

    m_title->setColor(panel::ink(this));
    m_status->setFontSize(theme.smallFontSize());
    m_status->setColor(panel::secondaryTextColor(this));
    m_status->setVisible(!m_status->text().empty());
    double right = geometry().width - padding;
    if (m_hasDetail) {
        const double size = DetailChevron::kSize;
        m_chevron->setColor(panel::secondaryTextColor(this));
        m_chevron->setGeometry({right - size, (height - size) / 2, size, size});
        right -= size + theme.smallSpacing;
    }
    const double x = slot.x + kPlateSize + theme.smallSpacing * 1.5;
    const double width = std::max(0.0, right - x);
    const double titleHeight = m_title->sizeHint().height;
    const double statusHeight = m_status->isVisible() ? m_status->sizeHint().height : 0;
    const double top = (height - titleHeight - statusHeight) / 2;
    m_title->setGeometry({x, top, width, titleHeight});
    m_status->setGeometry({x, top + titleHeight, width, statusHeight});
}

void CardItem::paint(ui::Painter &painter)
{
    panel::paintTile(painter, localRect(), this);
    const bool pressed = m_pressed && m_platePressed;
    ui::Color plate;
    if (m_checked)
        plate = panel::moduleOnColor(this, pressed);
    else if (isModule())
        plate = panel::moduleFillColor(this, pressed);
    else
        plate = panel::plateColor(this, pressed);
    if (m_shape == Shape::Circle) {
        // Its glass is the plate at rest.
        if (m_checked || pressed)
            panel::paintGlassButton(painter, localRect(), geometry().width / 2, plate);
        return;
    }
    const ui::RectF rect = panel::parityPlate(plateRect(), iconSize(), painter.scale());
    panel::paintGlassButton(painter, rect, rect.width / 2, plate);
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
    : m_surface(ui::Theme::current().background)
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

void IconButton::layout()
{
    const double size = geometry().height * 0.75;
    m_icon->setGeometry({(geometry().width - size) / 2, (geometry().height - size) / 2, size, size});
}

void IconButton::paint(ui::Painter &painter)
{
    if (!isEnabled() || (!isHovered() && !m_pressed))
        return;
    // Bare glyphs on the glass at rest; under the pointer the button
    // comes forward as a glass capsule, brighter yet while pressed.
    const bool dark = panel::isDark(m_surface);
    const bool pressed = m_pressed && m_inside;
    const ui::Color color = panel::on(m_surface, pressed ? (dark ? 0.3 : 0.2) : (dark ? 0.2 : 0.1));
    const ui::RectF rect = localRect();
    panel::paintGlassButton(painter, rect, rect.height / 2, color);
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

static constexpr double kButtonSize = 28;

MediaTile::MediaTile()
{
    m_cover = addChild<SvgIcon>();
    m_art = addChild<ui::ImageView>();
    m_art->setFillMode(ui::ImageView::FillMode::PreserveAspectFit);
    m_art->setCornerRadius(ui::Theme::current().smallRadius, ui::Corners::Continuous);
    m_art->setVisible(false);
    m_art->onStatusChanged = [this](ui::ImageView::Status status) {
        m_artReady = status == ui::ImageView::Status::Ready;
        m_art->setVisible(m_artReady);
        m_cover->setVisible(!m_artReady);
        requestPaint();
    };
    m_title = addChild<ui::Label>();
    m_title->setElide(ui::Label::Elide::Right);
    m_artist = addChild<ui::Label>();
    m_artist->setElide(ui::Label::Elide::Right);
    m_artist->setOpacity(0.6);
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
    const bool white = panel::dark(this);
    m_title->setColor(panel::ink(this));
    m_artist->setColor(panel::ink(this));
    m_cover->setFile(panel::artwork("media-cover", white));
    const bool useDefaultIcons = !m_square && shellStyle().controlCenter.iconsDirectory.empty();
    const auto setControl = [&](IconButton *button, const char *name) {
        button->setSurfaceColor(panel::tileInkColor(this));
        if (useDefaultIcons) {
            button->setFile(panel::artwork(name));
            button->setTint(white ? kWhite.withAlpha(0.82) : kLightArtwork.withAlpha(0.74));
        } else {
            button->setFile(panel::artwork(name, white));
            button->setTint(m_square && white ? std::optional<ui::Color>(panel::moduleTextColor(this)) : std::nullopt);
        }
    };
    setControl(m_previous, "media-skip-backward-symbolic");
    setControl(m_play, m_state.playing ? "media-playback-pause-symbolic" : "media-playback-start-symbolic");
    setControl(m_next, "media-skip-forward-symbolic");
    if (m_square)
        m_title->setColor(panel::moduleTextColor(this));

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

void MediaTile::setSquare(bool square)
{
    if (square == m_square)
        return;
    m_square = square;
    m_title->setWeight(square ? panel::kModuleTitleWeight : 400);
    m_artist->setWeight(square ? panel::kModuleDetailWeight : 400);
    requestLayout();
}

// One gap inside the module's corner, so the cover's follows it.
static double squareArtRadius()
{
    return std::max(0.0, panel::mediaRadius() - MediaTile::kSquarePadding);
}

void MediaTile::layoutStacked()
{
    const ui::Theme &theme = ui::Theme::current();
    const double padding = m_square ? kSquarePadding : theme.largeSpacing;
    const double button = kSquareButtonSize;
    const double width = geometry().width;
    // The playback glyphs occupy the middle half of each hit target.
    const double glyphInset = button / 4;
    const double buttonInset = m_square ? padding / 2 : padding - glyphInset;
    const double buttonY = geometry().height - buttonInset - button;
    const double playX = (width - button) / 2;
    const double step = m_square ? playX - padding : button + 8;
    m_previous->setGeometry({playX - step, buttonY, button, button});
    m_play->setGeometry({playX, buttonY, button, button});
    m_next->setGeometry({playX + step, buttonY, button, button});

    const double textWidth = std::max(0.0, width - 2 * padding);
    const double titleHeight = m_title->sizeHint().height;
    const double opticalOffset = m_square ? 0 : glyphInset / 2;
    const double coverGap = theme.smallSpacing + opticalOffset;
    const double textBottom = buttonY - theme.smallSpacing + opticalOffset;
    const double artistHeight = m_artist->sizeHint().height;
    m_title->setVisible(m_square || titleHeight <= textBottom);
    m_artist->setVisible(!m_artist->text().empty() && (m_square || titleHeight + artistHeight <= textBottom));
    const double latestTop = textBottom - titleHeight - (m_artist->isVisible() ? artistHeight : 0);
    const double artSize = m_square ? kArtSize : std::clamp(latestTop - padding - coverGap, 0.0,
                                                           CardItem::kHeight - 2 * padding);
    const ui::RectF art {padding, padding, artSize, artSize};
    m_cover->setGeometry(art);
    m_art->setGeometry(art);
    m_art->setCornerRadius(m_square ? squareArtRadius() : theme.smallRadius, ui::Corners::Continuous);

    const double belowArt = art.y + art.height + coverGap;
    double centered = (belowArt + latestTop) / 2;
    if (!m_square && !m_state.hasPlayer) {
        const auto ink = m_title->inkBoundingRect();
        centered += titleHeight / 2 - (m_title->baselineOffset() + ink.y + ink.height / 2);
    }
    const double top = m_square ? belowArt : std::max(0.0, std::min(centered, latestTop));
    m_title->setGeometry({padding, top, textWidth, titleHeight});
    m_artist->setGeometry({padding, top + titleHeight, textWidth, artistHeight});
}

void MediaTile::layout()
{
    const ui::Theme &theme = ui::Theme::current();
    updateArtwork();
    const double padding = theme.largeSpacing;
    const double spacing = theme.smallSpacing;
    const double buttonsWidth = 3 * kButtonSize + 2 * spacing;
    const bool stacked = geometry().width < 2 * buttonsWidth + 2 * padding;
    if (!m_square)
        m_title->setWeight(stacked && m_state.hasPlayer ? panel::kModuleTitleWeight : 400);
    m_artist->setFontSize(theme.smallFontSize());
    m_art->setSourceSize({kArtSize, kArtSize});
    if (m_square || stacked) {
        layoutStacked();
        return;
    }

    m_title->setVisible(true);
    m_artist->setVisible(!m_artist->text().empty());
    const double content = std::max(0.0, geometry().height - 2 * padding);
    const ui::RectF art {padding, padding, content, content};
    m_cover->setGeometry(art);
    m_art->setGeometry(art);

    const double iconInset = (kButtonSize - kButtonSize * 0.75) / 2;
    const double rightMargin = -iconInset - (kButtonSize - iconInset * 2) * 3.125 / 16 + 2;
    const double buttonsX = geometry().width - padding - rightMargin - buttonsWidth;
    const double buttonY = padding + (content - kButtonSize) / 2;
    m_previous->setGeometry({buttonsX, buttonY, kButtonSize, kButtonSize});
    m_play->setGeometry({buttonsX + kButtonSize + spacing, buttonY, kButtonSize, kButtonSize});
    m_next->setGeometry({buttonsX + 2 * (kButtonSize + spacing), buttonY, kButtonSize, kButtonSize});

    const double x = art.x + art.width + padding;
    const double width = std::max(0.0, buttonsX - padding - x);
    const double titleHeight = m_title->sizeHint().height;
    const double artistHeight = m_artist->isVisible() ? m_artist->sizeHint().height : 0;
    const double top = padding + (content - titleHeight - artistHeight) / 2;
    m_title->setGeometry({x, top, width, titleHeight});
    m_artist->setGeometry({x, top + titleHeight, width, artistHeight});
}

void MediaTile::paint(ui::Painter &painter)
{
    panel::paintTile(painter, localRect(), this);
    if (m_artReady)
        return;
    if (m_square) {
        painter.fillRoundedRect(m_cover->geometry(), squareArtRadius(), panel::moduleFillColor(this),
                                ui::Corners::Continuous);
        return;
    }
    const ui::Color surface = panel::tileInkColor(this);
    const ui::RectF art = m_cover->geometry();
    painter.fillRoundedRect(art, ui::Theme::current().smallRadius,
                            panel::on(surface, panel::isDark(surface) ? 0.15 : 0.1), ui::Corners::Continuous);
}

std::string deviceUsageText(const DeviceUser &user)
{
    // Whole sentences rather than joined parts, so each translates as one.
    const std::string pattern = [&user] {
        if (user.camera && user.microphone && user.systemAudio)
            // TRANSLATORS: {name} is an application's name, as in the other "is using" sentences.
            return tr("{name} is using the camera and microphone and recording system audio");
        if (user.camera && user.microphone)
            return tr("{name} is using the camera and microphone");
        if (user.camera && user.systemAudio)
            return tr("{name} is using the camera and recording system audio");
        if (user.microphone && user.systemAudio)
            return tr("{name} is using the microphone and recording system audio");
        if (user.camera)
            return tr("{name} is using the camera");
        if (user.microphone)
            return tr("{name} is using the microphone");
        return tr("{name} is recording system audio");
    }();
    return format(pattern, {{"name", user.name}});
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

DeviceUsersTile::DeviceUsersTile() = default;

void DeviceUsersTile::setCapsule(bool capsule)
{
    if (capsule == m_capsule)
        return;
    m_capsule = capsule;
    if (capsule && !m_badge) {
        m_badge = addChild<Badge>();
        m_names = addChild<ui::Label>();
        m_names->setWeight(panel::kModuleTitleWeight);
        m_names->setElide(ui::Label::Elide::Right);
    }
    if (m_badge) {
        m_badge->setVisible(capsule);
        m_names->setVisible(capsule);
    }
    rebuild();
}

void DeviceUsersTile::setUsers(const std::vector<DeviceUser> &users)
{
    if (users == m_users)
        return;
    m_users = users;
    rebuild();
}

double DeviceUsersTile::widthFor(double limit) const
{
    if (m_users.empty() || !m_capsule)
        return m_users.empty() ? 0 : limit;
    const double whole = kBadgeInset + kBadgeSize + kCapsuleTextGap + std::ceil(m_names->sizeHint().width)
            + kCapsuleTrailing;
    return std::min(whole, limit);
}

void DeviceUsersTile::rebuild()
{
    for (Row &row : m_rows) {
        takeChild(row.icon);
        takeChild(row.sentence);
    }
    m_rows.clear();
    if (m_capsule) {
        const auto uses = [this](bool DeviceUser::*device) {
            return std::any_of(m_users.begin(), m_users.end(),
                               [device](const DeviceUser &user) { return user.*device; });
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
        return;
    }
    for (const DeviceUser &user : m_users) {
        Row row;
        row.icon = addChild<ui::ThemeIcon>(user.icon.empty() ? "application-x-executable" : user.icon,
                                           kIconSize);
        row.sentence = addChild<ui::Label>(deviceUsageText(user));
        row.sentence->setWrap(true);
        row.sentence->setMaximumLineCount(2);
        row.dot = user.camera ? ui::accent::green : user.microphone ? ui::accent::orange : ui::accent::purple;
        m_rows.push_back(row);
    }
    requestLayout();
}

void DeviceUsersTile::retranslate()
{
    for (size_t i = 0; i < m_rows.size(); ++i)
        m_rows[i].sentence->setText(deviceUsageText(m_users[i]));
    requestLayout();
}

double DeviceUsersTile::inset() const
{
    return ui::Theme::current().largeSpacing + (CardItem::kPlateSize - kIconSize) / 2;
}

double DeviceUsersTile::sentenceWidth(double width) const
{
    const ui::Theme &theme = ui::Theme::current();
    const double spacing = theme.smallSpacing * 1.5;
    const double sentenceX = theme.largeSpacing + CardItem::kPlateSize + spacing;
    return std::max(0.0, width - inset() - 6 - spacing - sentenceX);
}

double DeviceUsersTile::rowHeight(const Row &row, double width) const
{
    return std::max(kIconSize, row.sentence->heightForWidth(sentenceWidth(width)));
}

double DeviceUsersTile::heightForWidth(double width) const
{
    if (m_capsule)
        return m_users.empty() ? 0 : kCapsuleHeight;
    if (m_rows.empty())
        return 0;
    const double spacing = ui::Theme::current().smallSpacing * 1.5;
    double height = 2 * inset() + (m_rows.size() - 1) * spacing;
    for (const Row &row : m_rows)
        height += rowHeight(row, width);
    return height;
}

void DeviceUsersTile::layout()
{
    if (m_capsule) {
        const ui::RectF rect = localRect();
        m_badge->setGeometry({kBadgeInset, kBadgeInset, kBadgeSize, kBadgeSize});
        const double x = kBadgeInset + kBadgeSize + kCapsuleTextGap;
        const double height = m_names->sizeHint().height;
        m_names->setColor(panel::moduleTextColor(this));
        m_names->setGeometry({x, (rect.height - height) / 2, std::max(0.0, rect.width - x - kCapsuleTrailing),
                              height});
        return;
    }
    const ui::Theme &theme = ui::Theme::current();
    const double spacing = theme.smallSpacing * 1.5;
    const double left = theme.largeSpacing;
    const double width = sentenceWidth(geometry().width);
    double y = inset();
    for (const Row &row : m_rows) {
        const double height = rowHeight(row, geometry().width);
        row.icon->setGeometry({left + (CardItem::kPlateSize - kIconSize) / 2, y + (height - kIconSize) / 2,
                               kIconSize, kIconSize});
        row.sentence->setColor(panel::ink(this));
        const double sentenceHeight = row.sentence->heightForWidth(width);
        row.sentence->setGeometry({left + CardItem::kPlateSize + spacing, y + (height - sentenceHeight) / 2,
                                   width, sentenceHeight});
        y += height + spacing;
    }
}

void DeviceUsersTile::paint(ui::Painter &painter)
{
    if (m_capsule)
        return;
    panel::paintTile(painter, localRect(), this);
    const double spacing = ui::Theme::current().smallSpacing * 1.5;
    double y = inset();
    for (const Row &row : m_rows) {
        const double height = rowHeight(row, geometry().width);
        painter.fillRoundedRect({geometry().width - inset() - 6, y + (height - 6) / 2, 6, 6}, 3, row.dot);
        y += height + spacing;
    }
}

} // namespace cutefish::shell
