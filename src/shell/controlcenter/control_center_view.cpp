// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/control_center_view.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <vector>

#include "base/i18n.h"
#include "shell/controlcenter/control_center_services.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/status_panel.h"
#include "shell/controlcenter/tiles.h"
#include "ui/animation.h"
#include "ui/theme.h"
#include "ui/window.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

ControlCenterView::ControlCenterView(ControlCenterServices &services)
    : m_services(services)
{
    m_users = addChild<DeviceUsersTile>();
    m_users->onClicked = [this] {
        m_detailSource = m_users;
        if (onPrivacyDetail)
            onPrivacyDetail();
    };

    m_wireless = addChild<CardItem>();
    m_wireless->setGlyph("network-wireless-connected-100");
    m_wireless->setTitle(tr("Wi-Fi"));
    m_wireless->onClicked = [this] { m_services.enableWireless(!m_wireless->isChecked()); };
    m_wireless->setHasDetail(true);
    m_wireless->onDetail = [this] {
        m_detailSource = m_wireless;
        if (onWirelessDetail)
            onWirelessDetail();
    };

    m_bluetooth = addChild<CardItem>();
    m_bluetooth->setArtwork("bluetooth-symbolic");
    m_bluetooth->setTitle(tr("Bluetooth"));
    m_bluetooth->onClicked = [this] { m_services.setBluetoothEnabled(!m_services.bluetoothEnabled()); };
    m_bluetooth->setHasDetail(true);
    m_bluetooth->onDetail = [this] {
        m_detailSource = m_bluetooth;
        if (onBluetoothDetail)
            onBluetoothDetail();
    };

    m_media = addChild<MediaTile>();
    m_media->onPrevious = [this] { m_services.mediaPrevious(); };
    m_media->onPlay = [this] { m_services.mediaPlay(); };
    m_media->onPause = [this] { m_services.mediaPause(); };
    m_media->onNext = [this] { m_services.mediaNext(); };

    // TRANSLATORS: the title of the screen brightness slider.
    m_brightness = addChild<TileSlider>(tr("Display"));
    m_brightness->setIcons(panel::artwork("brightness", true), panel::artwork("brightness", true));
    m_brightness->slider()->setRange(1, 100, 1);
    m_brightness->slider()->onMoved = [this](double value) {
        m_services.setBrightness(int(std::lround(value)));
    };

    m_sound = addChild<TileSlider>(tr("Sound"));
    m_sound->setIcons(panel::artwork("audio-volume-low-symbolic", true),
                      panel::artwork("audio-volume-high-symbolic", true));
    m_sound->setHasDetail(true);
    m_sound->onDetail = [this] {
        m_detailSource = m_sound;
        if (onSoundDetail)
            onSoundDetail();
    };
    m_sound->slider()->setRange(0, 1, 0.01);
    m_sound->slider()->onMoved = [this](double value) {
        if (!m_services.hasSink())
            return;
        m_services.setVolume(value);
        m_services.setMuted(value == 0);
    };

    m_doNotDisturb = addChild<CardItem>();
    m_doNotDisturb->setArtwork("do-not-disturb");
    m_doNotDisturb->setTitle(tr("Do Not Disturb"));
    m_doNotDisturb->onClicked = [this] { m_services.setDoNotDisturb(!m_services.doNotDisturb()); };

    m_darkMode = addChild<CardItem>();
    m_darkMode->setShape(CardItem::Shape::Circle);
    m_darkMode->setArtwork("dark-mode");
    m_darkMode->setTitle(tr("Dark Mode"));
    m_darkMode->onClicked = [this] { m_services.setDarkMode(!ui::Theme::current().darkMode); };

    // Opens the page that allows each, rather than toggling either.
    m_privacy = addChild<CardItem>();
    m_privacy->setShape(CardItem::Shape::Circle);
    m_privacy->setArtwork("camera");
    m_privacy->setTitle(tr("Camera & Microphone"));
    m_privacy->onClicked = [this] {
        m_detailSource = m_privacy;
        if (onPrivacyDetail)
            onPrivacyDetail();
    };

    refresh();
}

ControlCenterView::~ControlCenterView() = default;

void ControlCenterView::retranslate()
{
    m_wireless->setTitle(tr("Wi-Fi"));
    m_bluetooth->setTitle(tr("Bluetooth"));
    m_darkMode->setTitle(tr("Dark Mode"));
    m_doNotDisturb->setTitle(tr("Do Not Disturb"));
    m_privacy->setTitle(tr("Camera & Microphone"));
    // TRANSLATORS: the title of the screen brightness slider.
    m_brightness->setTitle(tr("Display"));
    m_sound->setTitle(tr("Sound"));
    refresh();
}

void ControlCenterView::refresh()
{
    const double before = layoutHeight();

    m_users->setUsers(m_services.deviceUsers());
    m_users->setVisible(!m_users->users().empty());

    m_wireless->setVisible(m_services.wirelessHardwareEnabled());
    m_wireless->setChecked(m_services.wirelessEnabled());
    const std::string network = m_services.wirelessName();
    m_wireless->setStatus(!m_wireless->isChecked() ? tr("Off") : !network.empty() ? network : tr("On"));

    m_bluetooth->setVisible(m_services.bluetoothAvailable());
    m_bluetooth->setChecked(m_services.bluetoothEnabled());
    m_bluetooth->setStatus(m_bluetooth->isChecked() ? tr("On") : tr("Off"));

    m_darkMode->setChecked(ui::Theme::current().darkMode);
    m_doNotDisturb->setChecked(m_services.doNotDisturb());
    m_doNotDisturb->setStatus(m_doNotDisturb->isChecked() ? tr("On") : tr("Off"));

    m_media->setState(m_services.media());

    m_brightness->setVisible(m_services.brightnessEnabled());
    m_brightness->slider()->setValue(m_services.brightness());

    const bool sink = m_services.hasSink();
    m_sound->setVisible(sink);
    m_sound->slider()->setValue(sink ? m_services.volume() : 0);

    requestLayout();
    if (layoutHeight() != before && onHeightChanged)
        onHeightChanged();
}

std::vector<CardItem *> ControlCenterView::pills() const
{
    std::vector<CardItem *> result;
    for (CardItem *card : {m_wireless, m_bluetooth}) {
        if (card->isVisible())
            result.push_back(card);
    }
    return result;
}

std::vector<CardItem *> ControlCenterView::circles() const
{
    return {m_darkMode, m_privacy};
}

// The device users on top; Wi-Fi and Bluetooth beside Now Playing; the
// sliders; Do Not Disturb and a row of circles.
double ControlCenterView::layoutHeight() const
{
    std::vector<double> heights;
    if (m_users->isVisible())
        heights.push_back(m_users->heightForWidth(kWidth));
    const size_t pills = this->pills().size();
    heights.push_back(std::max(MediaTile::kHeight, pills * kCell + (pills > 0 ? pills - 1 : 0) * kGap));
    for (const TileSlider *slider : {m_brightness, m_sound}) {
        if (slider->isVisible())
            heights.push_back(TileSlider::kHeight);
    }
    heights.push_back(kCell);
    double height = 0;
    for (double value : heights)
        height += value;
    return height + (heights.size() - 1) * kGap;
}

double ControlCenterView::contentHeight(double scale) const
{
    double size = std::ceil(layoutHeight());
    for (int i = 0; i < 120 && std::abs(size * scale - std::round(size * scale)) > 0.001; ++i)
        ++size;
    return size;
}

void ControlCenterView::layout()
{
    if (m_darkModeShown != ui::Theme::current().darkMode) {
        m_darkModeShown = ui::Theme::current().darkMode;
        m_darkMode->setChecked(m_darkModeShown);
        m_media->setState(m_services.media());
    }

    double y = 0;
    if (m_users->isVisible()) {
        const double height = m_users->heightForWidth(kWidth);
        const double width = m_users->widthFor(kWidth);
        m_users->setGeometry({(kWidth - width) / 2, y, width, height});
        y += height + kGap;
    }

    const double half = 2 * kCell + kGap;
    double pillY = y;
    for (CardItem *card : pills()) {
        card->setGeometry({0, pillY, half, kCell});
        pillY += kCell + kGap;
    }
    m_media->setGeometry({half + kGap, y, half, MediaTile::kHeight});
    y = std::max(pillY, y + MediaTile::kHeight + kGap);

    for (TileSlider *slider : {m_brightness, m_sound}) {
        if (!slider->isVisible())
            continue;
        slider->setGeometry({0, y, kWidth, TileSlider::kHeight});
        y += TileSlider::kHeight + kGap;
    }

    m_doNotDisturb->setGeometry({0, y, half, kCell});
    double x = half + kGap;
    for (CardItem *circle : circles()) {
        circle->setGeometry({x, y, kCell, kCell});
        x += kCell + kGap;
    }
}

static base::RectF windowRect(const ui::View *view)
{
    const ui::PointF origin = view->mapToWindow({0, 0});
    const ui::PointF end = view->mapToWindow({view->geometry().width, view->geometry().height});
    return base::RectF(origin.x, origin.y, end.x - origin.x, end.y - origin.y);
}

double ControlCenterView::radiusOf(const ui::View *module) const
{
    if (module == m_wireless || module == m_bluetooth || module == m_doNotDisturb)
        return kCell / 2;
    if (module == m_users)
        return DeviceUsersTile::kHeight / 2;
    for (const CardItem *circle : circles()) {
        if (module == circle)
            return kCell / 2;
    }
    return module == m_media ? panel::kMediaRadius : panel::kModuleRadius;
}

void ControlCenterView::appendGlass(std::vector<render::BackdropItem> &items, float opacity,
                                    const ui::View *skip) const
{
    const auto add = [&](const ui::View *view, double radius, bool circular) {
        if (!view->isVisible() || view == skip)
            return;
        const base::RectF rect = windowRect(view);
        if (rect.isEmpty())
            return;
        // At its full size throughout: only its glass fills in, the lensing
        // growing in from nothing, which alone reads as a gentle swell.
        render::BackdropItem item;
        item.rect = rect;
        item.radius = radius;
        item.opacity = opacity;
        item.circular = circular;
        items.push_back(presentItem(
                item, shellGlass(GlassRole::Module, {view->geometry().width, view->geometry().height}), m_presence));
    };
    add(m_users, DeviceUsersTile::kHeight / 2, true);
    for (const CardItem *card : pills())
        add(card, kCell / 2, true);
    add(m_media, panel::kMediaRadius, false);
    add(m_brightness, panel::kModuleRadius, false);
    add(m_sound, panel::kModuleRadius, false);
    add(m_doNotDisturb, kCell / 2, true);
    for (const CardItem *circle : circles())
        add(circle, kCell / 2, true);
}

static double windowScale(const ui::View *view)
{
    const ui::Window *window = view->window();
    return window && window->scale() > 0 ? window->scale() : 1;
}

// The page grows out of its module's glass while the other modules fade out.
static constexpr std::chrono::milliseconds kMorphDuration {380};
// The share of the morph the other modules take to fade out.
static constexpr double kFadeOut = 0.35;
// How much higher the panel sits as it comes and goes, as well as larger.
static constexpr double kPresenceRise = 1.2;
// Where in the morph the page's contents start and finish fading in.
static constexpr double kContentFrom = 0.25;
static constexpr double kContentTo = 0.85;

static double lerp(double a, double b, double t)
{
    return a + (b - a) * t;
}

static double ramp(double from, double to, double t)
{
    return std::clamp((t - from) / (to - from), 0.0, 1.0);
}

ControlCenterPager::ControlCenterPager(std::unique_ptr<ControlCenterView> main)
{
    // Its modules and pages wear the Control Center's own palette.
    panel::setControlCenterRoot(this, true);
    m_frame = addChild<ui::View>();
    m_main = main.get();
    m_frame->addChild(std::move(main));
    m_sheet = m_frame->addChild<ui::View>();
    m_sheet->setClipsChildren(true);
    m_sheet->setVisible(false);
    m_main->onHeightChanged = [this] { sizeChanged(); };
}

ControlCenterPager::~ControlCenterPager()
{
    panel::setControlCenterRoot(this, false);
}

bool ControlCenterPager::isSliding() const
{
    return m_tween && m_tween->isRunning();
}

void ControlCenterPager::showDetail(std::unique_ptr<StatusPanelView> page)
{
    if (m_detail)
        m_sheet->takeChild(m_detail);
    m_detail = page.get();
    m_sheet->addChild(std::move(page));
    m_detail->onShownBottomChanged = [this] {
        requestLayout();
        sizeChanged();
    };
    m_detail->setGeometry({0, 0, ControlCenterView::kWidth, m_detail->contentHeight()});
    m_detail->setShown(false);
    m_detail->setShown(true);
    // From the module that asked for it, or, with none, from the page's own
    // place.
    m_sourceView = m_main->detailSource();
    if (m_sourceView && m_sourceView->isVisible()) {
        const ui::RectF geometry = m_sourceView->geometry();
        const ui::PointF origin = m_sourceView->parent() == m_main ? ui::PointF {geometry.x, geometry.y}
                                                                    : ui::PointF {};
        m_source = {origin.x, origin.y, geometry.width, geometry.height};
        m_sourceRadius = m_main->radiusOf(m_sourceView);
    } else {
        m_sourceView = nullptr;
        m_source = {0, 0, ControlCenterView::kWidth, detailHeight()};
        m_sourceRadius = kPageRadius;
    }
    m_sheet->setVisible(true);
    slideTo(1);
}

void ControlCenterPager::showMain()
{
    if (m_detail)
        slideTo(0);
}

void ControlCenterPager::setPresence(const GlassPresence &presence)
{
    m_main->setPresence(presence);
    // Once over the whole frame, which has its own layer as it swells.
    m_frame->setOpacity(presence.contentOpacity());
    requestLayout();
}

void ControlCenterPager::setMargins(const ui::Margins &margins)
{
    if (margins == m_margins)
        return;
    m_margins = margins;
    requestLayout();
}

void ControlCenterPager::slideTo(double target)
{
    m_target = target;
    if (!window() || m_progress == target) {
        if (m_tween)
            m_tween->stop();
        setProgress(target);
        settle();
        return;
    }
    if (!m_tween) {
        m_tween = std::make_unique<ui::Animation>(window());
        m_tween->setDuration(kMorphDuration);
        m_tween->setEasing(ui::Animation::Easing::Linear);
        m_tween->onUpdate = [this](double t) { setProgress(m_from + (m_target - m_from) * panel::glide(t)); };
        m_tween->onFinished = [this] { settle(); };
    }
    m_tween->stop();
    m_from = m_progress;
    m_main->setVisible(true);
    m_main->setLayered(true);
    m_detail->setLayered(true);
    m_tween->start();
}

void ControlCenterPager::setProgress(double progress)
{
    if (progress == m_progress)
        return;
    m_progress = progress;
    requestLayout();
    sizeChanged();
}

void ControlCenterPager::settle()
{
    if (m_target == 0 && m_detail) {
        m_sheet->takeChild(m_detail);
        m_detail = nullptr;
        m_sourceView = nullptr;
        m_sheet->setVisible(false);
    }
    m_main->setVisible(m_target == 0);
    m_main->setLayered(false);
    if (m_detail)
        m_detail->setLayered(false);
    requestLayout();
    sizeChanged();
}

void ControlCenterPager::sizeChanged()
{
    if (onSizeChanged)
        onSizeChanged();
}

double ControlCenterPager::detailHeight() const
{
    return m_detail ? std::max(1.0, std::round(m_detail->shownBottom())) : 0;
}

double ControlCenterPager::frameWidth() const
{
    return ControlCenterView::kWidth;
}

double ControlCenterPager::frameHeight(double scale) const
{
    const double main = m_main->contentHeight(scale);
    if (!m_detail || m_progress <= 0)
        return main;
    if (m_progress >= 1)
        return detailHeight();
    // Room for the whole morph at once, so the window is not resized each frame.
    const double sheetBottom = std::max(m_source.y + m_source.height, detailHeight());
    double height = std::ceil(std::max(main, sheetBottom));
    for (int i = 0; i < 120 && std::abs(height * scale - std::round(height * scale)) > 0.001; ++i)
        ++height;
    return height;
}

ui::RectF ControlCenterPager::frameRect() const
{
    return {m_margins.left, m_margins.top, frameWidth(), frameHeight(windowScale(this))};
}

ui::RectF ControlCenterPager::sheetRect() const
{
    const double t = m_progress;
    const ui::RectF target {0, 0, ControlCenterView::kWidth, detailHeight()};
    return {lerp(m_source.x, target.x, t), lerp(m_source.y, target.y, t), lerp(m_source.width, target.width, t),
            lerp(m_source.height, target.height, t)};
}

double ControlCenterPager::sheetRadius() const
{
    const ui::RectF sheet = sheetRect();
    return std::min(lerp(m_sourceRadius, kPageRadius, m_progress), std::min(sheet.width, sheet.height) / 2);
}

std::vector<render::BackdropItem> ControlCenterPager::glass() const
{
    std::vector<render::BackdropItem> items;
    const ui::PointF origin = m_frame->mapToWindow({0, 0});
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    if (m_main->isVisible() && m_progress < 1)
        m_main->appendGlass(items, float(1 - ramp(0, kFadeOut, m_progress)), m_detail ? m_sourceView : nullptr);
    if (m_detail) {
        const ui::RectF sheet = sheetRect();
        render::BackdropItem page;
        // Through the frame's swell as it comes and goes, as its contents.
        const ui::PointF start = m_frame->mapToWindow({sheet.x, sheet.y});
        const ui::PointF end = m_frame->mapToWindow({sheet.x + sheet.width, sheet.y + sheet.height});
        page.rect = base::RectF(snapped(start.x), snapped(start.y), snapped(end.x - start.x),
                                snapped(end.y - start.y));
        page.radius = sheetRadius();
        page.opacity = float(m_sourceView ? 1.0 : m_progress);
        // The page is the modules' own glass, made for its shape.
        items.push_back(presentItem(page, shellGlass(GlassRole::Module, {sheet.width, sheet.height}),
                                    m_main->presence()));
    }
    return items;
}

void ControlCenterPager::layout()
{
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    const ui::RectF frame = frameRect();
    m_frame->setGeometry(frame);
    // The whole panel a touch larger and higher as it comes and goes, about its centre.
    const GlassPresence &presence = m_main->presence();
    const ui::Transform swell {{0, -kPresenceRise * (1 - presence.value)}, presence.scale()};
    m_frame->setTransform(swell.isIdentity() ? ui::Transform {} : swell);
    m_main->setGeometry({0, 0, ControlCenterView::kWidth, m_main->contentHeight(scale)});
    m_main->setOpacity(m_detail ? 1 - ramp(0, kFadeOut, m_progress) : 1);
    m_main->setTransform({});
    if (m_detail) {
        const ui::RectF sheet = sheetRect();
        m_sheet->setGeometry({snapped(sheet.x), snapped(sheet.y), snapped(sheet.width), snapped(sheet.height)});
        m_sheet->setChildClipRadius(sheetRadius());
        m_detail->setGeometry({0, 0, ControlCenterView::kWidth, std::max(1.0, std::ceil(m_detail->shownBottom()))});
        m_detail->setOpacity(ramp(kContentFrom, kContentTo, m_progress));
        m_detail->setTransform({});
    }
}

std::string volumeIconName(bool hasSink, double volume)
{
    const double level = hasSink ? volume * 100.0 : -1;
    if (level <= 0)
        return "audio-volume-muted-symbolic";
    if (level <= 25)
        return "audio-volume-low-symbolic";
    if (level <= 75)
        return "audio-volume-medium-symbolic";
    return "audio-volume-high-symbolic";
}

} // namespace cutefish::shell
