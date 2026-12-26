// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/control_center_view.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "base/i18n.h"
#include "shell/controlcenter/control_center_services.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/status_panel.h"
#include "shell/controlcenter/tiles.h"
#include "shell/shell_style.h"
#include "ui/animation.h"
#include "ui/theme.h"
#include "ui/window.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

ControlCenterView::ControlCenterView(ControlCenterServices &services)
    : m_services(services)
    , m_separate(panel::separateModules())
{
    m_users = addChild<DeviceUsersTile>();

    m_wireless = addChild<CardItem>();
    // The look's own artwork where its pack brings some; the icon theme's
    // glyph else.
    if (panel::hasPackArtwork("network-wireless"))
        m_wireless->setArtwork("network-wireless");
    else
        m_wireless->setGlyph("network-wireless-connected-100");
    m_wireless->setTitle(tr("Wi-Fi"));
    m_wireless->onClicked = [this] { m_services.enableWireless(!m_wireless->isChecked()); };
    m_wireless->setHasDetail(true);
    m_wireless->onDetail = [this] {
        m_detailSource = m_wireless;
        if (onWirelessDetail)
            onWirelessDetail();
    };

    m_ethernet = addChild<CardItem>();
    m_ethernet->setArtwork("network-wired-symbolic");
    m_ethernet->setTitle(tr("Ethernet"));
    m_ethernet->setHasDetail(true);
    m_ethernet->onClicked = m_ethernet->onDetail = [this] {
        m_detailSource = m_ethernet;
        if (onEthernetDetail)
            onEthernetDetail();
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

    m_darkMode = addChild<CardItem>();
    m_darkMode->setArtwork("dark-mode");
    m_darkMode->setTitle(tr("Dark Mode"));
    m_darkMode->onClicked = [this] { m_services.setDarkMode(!ui::Theme::current().darkMode); };

    m_doNotDisturb = addChild<CardItem>();
    m_doNotDisturb->setArtwork("do-not-disturb");
    m_doNotDisturb->setTitle(tr("Do Not Disturb"));
    m_doNotDisturb->onClicked = [this] { m_services.setDoNotDisturb(!m_services.doNotDisturb()); };

    m_camera = addChild<CardItem>();
    m_camera->setArtwork("camera");
    m_camera->setTitle(tr("Camera"));
    m_camera->onClicked = [this] { m_services.setCameraEnabled(!m_camera->isChecked()); };

    m_microphone = addChild<CardItem>();
    m_microphone->setArtwork("microphone");
    m_microphone->setTitle(tr("Microphone"));
    m_microphone->onClicked = [this] { m_services.setMicrophoneEnabled(!m_microphone->isChecked()); };

    m_media = addChild<MediaTile>();
    m_media->onPrevious = [this] { m_services.mediaPrevious(); };
    m_media->onPlay = [this] { m_services.mediaPlay(); };
    m_media->onPause = [this] { m_services.mediaPause(); };
    m_media->onNext = [this] { m_services.mediaNext(); };

    // TRANSLATORS: the title of the screen brightness slider.
    m_brightness = addChild<TileSlider>(tr("Display"));
    m_brightness->slider()->setRange(1, 100, 1);
    m_brightness->slider()->setIcon(panel::artwork("brightness", false));
    m_brightness->setIcons(panel::artwork("brightness", true), panel::artwork("brightness", true));
    m_brightness->onDetail = [this] {
        m_detailSource = m_brightness;
        if (onDisplayDetail)
            onDisplayDetail();
    };
    m_brightness->slider()->onMoved = [this](double value) {
        m_services.setBrightness(int(std::lround(value)));
    };

    // Shown when brightness control is unavailable but an external display is attached.
    m_displayCard = addChild<CardItem>();
    m_displayCard->setGlyph("video-display-symbolic");
    m_displayCard->setTitle(tr("Display"));
    m_displayCard->setHasDetail(true);
    m_displayCard->onClicked = m_displayCard->onDetail = [this] {
        m_detailSource = m_displayCard;
        if (onDisplayDetail)
            onDisplayDetail();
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

    if (m_separate) {
        for (CardItem *pill : {m_wireless, m_bluetooth})
            pill->setShape(CardItem::Shape::Pill);
        for (CardItem *circle : circles())
            circle->setShape(CardItem::Shape::Circle);
        m_media->setSquare(true);
        m_brightness->setModule(true);
        m_displayCard->setShape(CardItem::Shape::Pill);
        m_sound->setModule(true);
        m_users->setCapsule(true);
    }

    refresh();
}

ControlCenterView::~ControlCenterView() = default;

void ControlCenterView::retranslate()
{
    m_ethernet->setTitle(tr("Ethernet"));
    m_wireless->setTitle(tr("Wi-Fi"));
    m_bluetooth->setTitle(tr("Bluetooth"));
    m_darkMode->setTitle(tr("Dark Mode"));
    m_doNotDisturb->setTitle(tr("Do Not Disturb"));
    m_camera->setTitle(tr("Camera"));
    m_microphone->setTitle(tr("Microphone"));
    // TRANSLATORS: the title of the screen brightness slider.
    m_brightness->setTitle(tr("Display"));
    m_displayCard->setTitle(tr("Display"));
    m_sound->setTitle(tr("Sound"));
    m_users->retranslate();
    refresh();
}

void ControlCenterView::refresh()
{
    const double before = layoutHeight();

    m_users->setUsers(m_services.deviceUsers());
    m_users->setVisible(!m_users->users().empty());

    updateConnections();
    m_wireless->setChecked(m_services.wirelessHardwareEnabled() && m_services.wirelessEnabled());
    const std::string network = m_services.wirelessName();
    m_wireless->setStatus(!m_wireless->isChecked() ? tr("Off") : !network.empty() ? network : tr("On"));

    m_bluetooth->setChecked(m_services.bluetoothEnabled());
    m_bluetooth->setStatus(m_bluetooth->isChecked() ? tr("On") : tr("Off"));

    m_darkMode->setChecked(ui::Theme::current().darkMode);
    m_darkMode->setStatus(m_darkMode->isChecked() ? tr("On") : tr("Off"));
    m_doNotDisturb->setChecked(m_services.doNotDisturb());
    m_doNotDisturb->setStatus(m_doNotDisturb->isChecked() ? tr("On") : tr("Off"));
    m_camera->setChecked(m_services.cameraEnabled());
    m_camera->setStatus(m_camera->isChecked() ? tr("On") : tr("Off"));
    m_microphone->setChecked(m_services.microphoneEnabled());
    m_microphone->setStatus(m_microphone->isChecked() ? tr("On") : tr("Off"));

    m_media->setState(m_services.media());

    const bool hasExternal = m_services.hasExternalDisplay();
    const bool hasBrightness = m_services.brightnessEnabled();
    m_brightness->setVisible(hasBrightness);
    m_brightness->setHasDetail(hasExternal);
    m_brightness->slider()->setValue(m_services.brightness());

    m_displayCard->setVisible(!hasBrightness && hasExternal);
    const std::string mode = m_services.displayMode();
    m_displayCard->setChecked(hasExternal);
    m_displayCard->setStatus(mode == "extend"          ? tr("Extend")
                             : mode == "mirror"        ? tr("Mirror")
                             : mode == "external-only" ? tr("External Only")
                             : mode == "internal-only" ? tr("Internal Only")
                                                       : tr("Displays"));

    const bool sink = m_services.hasSink();
    m_sound->setVisible(sink);
    m_sound->slider()->setValue(sink ? m_services.volume() : 0);
    m_sound->slider()->setIcon(panel::artwork(volumeIconName(sink, m_services.volume()), false));

    requestLayout();
    if (layoutHeight() != before && onHeightChanged)
        onHeightChanged();
}

void ControlCenterView::updateConnections()
{
    const bool bluetooth = m_services.bluetoothAvailable();
    m_bluetooth->setVisible(bluetooth);
    if (m_separate) {
        m_wireless->setVisible(m_services.wirelessHardwareEnabled());
        m_ethernet->setVisible(false);
        return;
    }

    const NetworkDevices devices = m_services.networkDevices();
    const bool ethernet = devices.ethernet != NetworkDevices::Ethernet::NoCarrier;
    m_wireless->setVisible(devices.wifi);
    m_ethernet->setVisible(ethernet && !(devices.wifi && bluetooth));
    m_ethernet->setChecked(devices.ethernet == NetworkDevices::Ethernet::Connected);
    m_ethernet->setStatus(ethernetStatus(devices.ethernet));

    const bool hadConnections = !m_connections.empty();
    m_connections.clear();
    for (CardItem *card : {m_wireless, m_ethernet, m_bluetooth}) {
        if (card->isVisible())
            m_connections.push_back(card);
    }

    const bool hasConnections = !m_connections.empty();
    if (hasConnections == hadConnections)
        return;
    const double target = hasConnections ? kRowStep : 0;
    if (!window() || !isVisible()) {
        if (m_resize)
            m_resize->stop();
        m_connectionExtent = target;
        return;
    }

    if (!m_resize) {
        m_resize = std::make_unique<ui::Animation>(window());
        m_resize->setDuration(status_panel::kHeightDuration);
        m_resize->setEasing(ui::Animation::Easing::Linear);
    }
    m_resize->stop();
    m_resize->onUpdate = [this, from = m_connectionExtent, target](double t) {
        m_connectionExtent = from + (target - from) * panel::glide(t);
        requestLayout();
        if (onHeightChanged)
            onHeightChanged();
    };
    m_resize->start();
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
    return {m_darkMode, m_doNotDisturb, m_camera, m_microphone};
}

// The device users on top; Wi-Fi and Bluetooth beside the media square; the
// sliders; a row of circles.
double ControlCenterView::separateHeight() const
{
    const double cell = panel::kModuleCell;
    const double gap = panel::kModuleGap;
    std::vector<double> heights;
    if (m_users->isVisible())
        heights.push_back(m_users->heightForWidth(kSeparateWidth));
    heights.push_back(2 * cell + gap);
    for (const TileSlider *slider : {m_brightness, m_sound}) {
        if (slider->isVisible())
            heights.push_back(slider->heightForWidth(kSeparateWidth));
    }
    if (m_displayCard->isVisible())
        heights.push_back(cell);
    heights.push_back(cell);
    double height = 0;
    for (double value : heights)
        height += value;
    return height + (heights.size() - 1) * gap;
}

void ControlCenterView::layoutSeparate()
{
    const double cell = panel::kModuleCell;
    const double gap = panel::kModuleGap;
    double y = 0;
    if (m_users->isVisible()) {
        // A capsule as wide as its names, centred over the modules.
        const double height = m_users->heightForWidth(kSeparateWidth);
        const double width = m_users->widthFor(kSeparateWidth);
        m_users->setGeometry({(kSeparateWidth - width) / 2, y, width, height});
        y += height + gap;
    }

    const double half = 2 * cell + gap;
    double pillY = y;
    for (CardItem *pill : pills()) {
        pill->setGeometry({0, pillY, half, cell});
        pillY += cell + gap;
    }
    m_media->setGeometry({half + gap, y, half, half});
    y += half + gap;

    if (m_displayCard->isVisible()) {
        m_displayCard->setGeometry({0, y, kSeparateWidth, cell});
        y += cell + gap;
    }
    for (TileSlider *slider : {m_brightness, m_sound}) {
        if (!slider->isVisible())
            continue;
        const double height = slider->heightForWidth(kSeparateWidth);
        slider->setGeometry({0, y, kSeparateWidth, height});
        y += height + gap;
    }

    double x = 0;
    for (CardItem *circle : circles()) {
        circle->setGeometry({x, y, cell, cell});
        x += cell + gap;
    }
}

double ControlCenterView::radiusOf(const ui::View *module) const
{
    if (!m_separate)
        return panel::tileRadius();
    if (module == m_users)
        return module->geometry().height / 2;
    if (module != m_media && module != m_brightness && module != m_sound)
        return panel::kModuleCell / 2;
    const double radius = module == m_media ? panel::mediaRadius() : panel::moduleRadius();
    return std::min(radius, module->geometry().height / 2);
}

render::GlassParams ControlCenterView::glassOf(const ui::View *module) const
{
    const ui::RectF rect = module->geometry();
    return panel::fittedGlass(module == m_media ? panel::mediaGlass() : panel::moduleGlass(),
                              std::min(rect.width, rect.height));
}

static base::RectF windowRect(const ui::View *view)
{
    const ui::PointF origin = view->mapToWindow({0, 0});
    const ui::PointF end = view->mapToWindow({view->geometry().width, view->geometry().height});
    return base::RectF(origin.x, origin.y, end.x - origin.x, end.y - origin.y);
}

void ControlCenterView::appendGlass(std::vector<render::BackdropItem> &items, float opacity,
                                    const GlassPresence &presence, const ui::View *skip) const
{
    if (opacity <= 0)
        return;
    const std::optional<PresenceStyle> &style = shellStyle().controlCenter.presence;
    const auto add = [&](const ui::View *module, bool circular) {
        const base::RectF rect = windowRect(module);
        if (!module->isVisible() || module == skip || rect.isEmpty())
            return;
        render::BackdropItem item;
        item.rect = rect;
        item.radius = radiusOf(module);
        item.opacity = opacity;
        item.circular = circular;
        items.push_back(presentItem(item, glassOf(module), style.value_or(PresenceStyle {}), presence));
    };
    add(m_users, true);
    for (const CardItem *pill : pills())
        add(pill, true);
    add(m_media, false);
    add(m_displayCard, true);
    add(m_brightness, false);
    add(m_sound, false);
    for (const CardItem *circle : circles())
        add(circle, true);
}

double ControlCenterView::layoutHeight() const
{
    if (m_separate)
        return separateHeight();
    const double width = kInnerWidth;
    std::vector<double> heights;
    if (m_users->isVisible())
        heights.push_back(m_users->heightForWidth(width));
    heights.push_back(CardItem::kHeight + m_connectionExtent);
    heights.push_back(CardItem::kHeight + kRowStep);
    if (m_brightness->isVisible())
        heights.push_back(m_brightness->heightForWidth(width));
    if (m_displayCard->isVisible())
        heights.push_back(CardItem::kHeight);
    if (m_sound->isVisible())
        heights.push_back(m_sound->heightForWidth(width));
    double height = 0;
    for (double value : heights)
        height += value;
    return height + (heights.size() - 1) * kGap;
}

double ControlCenterView::windowHeight(double scale) const
{
    if (!m_separate)
        return std::ceil(layoutHeight() + 2 * kGap);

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
        m_darkMode->setStatus(m_darkModeShown ? tr("On") : tr("Off"));
        m_media->setState(m_services.media());
    }
    if (m_separate) {
        layoutSeparate();
        return;
    }

    const double width = kInnerWidth;
    double y = kGap;

    if (m_users->isVisible()) {
        const double height = m_users->heightForWidth(width);
        m_users->setGeometry({kGap, y, width, height});
        y += height + kGap;
    }

    const double area = CardItem::kHeight + m_connectionExtent;
    for (CardItem *card : m_connections)
        card->setClipsChildren(m_connectionExtent < kRowStep);
    if (m_connections.size() == 2) {
        const double row = (area - kGap) / 2;
        m_connections[0]->setGeometry({kGap, y, kColumn, row});
        m_connections[1]->setGeometry({kGap, y + row + kGap, kColumn, row});
        m_media->setGeometry({kColumn + 2 * kGap, y, kColumn, area});
    } else {
        const double row = std::max(0.0, m_connectionExtent - kGap);
        if (!m_connections.empty())
            m_connections.front()->setGeometry({kGap, y, width, row});
        m_media->setGeometry({kGap, y + m_connectionExtent, width, CardItem::kHeight});
    }
    y += area + kGap;

    int index = 0;
    for (CardItem *card : circles()) {
        card->setGeometry({kGap + (index % 2) * (kColumn + kGap), y + (index / 2) * kRowStep,
                           kColumn, CardItem::kHeight});
        ++index;
    }
    y += 2 * kRowStep;

    if (m_displayCard->isVisible()) {
        m_displayCard->setGeometry({kGap, y, width, CardItem::kHeight});
        y += CardItem::kHeight + kGap;
    }
    for (TileSlider *slider : {m_brightness, m_sound}) {
        if (!slider->isVisible())
            continue;
        const double height = slider->heightForWidth(width);
        slider->setGeometry({kGap, y, width, height});
        y += height + kGap;
    }
}

static double windowScale(const ui::View *view)
{
    const ui::Window *window = view->window();
    return window && window->scale() > 0 ? window->scale() : 1;
}

static double lerp(double from, double to, double t)
{
    return from + (to - from) * t;
}

static double ramp(double from, double to, double t)
{
    return std::clamp((t - from) / (to - from), 0.0, 1.0);
}

ControlCenterPager::ControlCenterPager(std::unique_ptr<ControlCenterView> main)
{
    m_main = main.get();
    addChild(std::move(main));
    m_main->onHeightChanged = [this] { sizeChanged(); };
    panel::setControlCenterRoot(this, true);
    if (shellStyle().controlCenter.details == DetailsStyle::FromModule) {
        m_sheet = addChild<ui::View>();
        m_sheet->setClipsChildren(true);
        m_sheet->setVisible(false);
    }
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
    ui::View *holder = m_sheet ? m_sheet : this;
    if (m_detail)
        holder->takeChild(m_detail);
    m_detail = page.get();
    holder->addChild(std::move(page));
    m_source = m_main->takeDetailSource();
    if (m_sheet)
        m_sheet->setVisible(true);
    m_detail->onShownBottomChanged = [this] {
        requestLayout();
        sizeChanged();
    };
    m_detail->setGeometry({0, 0, windowWidth(), m_detail->contentHeight()});
    m_detail->setShown(false);
    m_detail->setShown(true);
    slideTo(1);
}

void ControlCenterPager::showMain()
{
    if (m_detail)
        slideTo(0);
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
        m_tween->setDuration(status_panel::kHeightDuration);
        m_tween->setEasing(ui::Animation::Easing::Linear);
        m_tween->onUpdate = [this](double t) { setProgress(m_from + (m_target - m_from) * panel::glide(t)); };
        m_tween->onFinished = [this] { settle(); };
    }
    m_tween->stop();
    m_from = m_progress;
    m_main->setVisible(true);
    m_main->setLayered(true);
    m_detail->setLayered(true);
    if (!m_sheet) {
        setClipsChildren(true);
        setChildClipRadius(componentRadius(ShellComponent::ControlCenter, panel::kPanelRadius));
    }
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
        (m_sheet ? m_sheet : this)->takeChild(m_detail);
        m_detail = nullptr;
        m_source = nullptr;
        if (m_sheet)
            m_sheet->setVisible(false);
    }
    m_main->setVisible(m_target == 0);
    m_main->setLayered(false);
    if (m_detail)
        m_detail->setLayered(false);
    setClipsChildren(false);
    requestLayout();
    sizeChanged();
}

void ControlCenterPager::sizeChanged()
{
    if (onSizeChanged)
        onSizeChanged();
}

double ControlCenterPager::windowHeight(double scale) const
{
    const double main = m_main->windowHeight(scale);
    if (!m_detail)
        return main;
    const double detail = detailHeight();
    if (m_progress <= 0)
        return main;
    if (m_progress >= 1)
        return detail;
    if (holdsMorphRoom())
        return std::max(main, detail);
    return std::round(main + (detail - main) * m_progress);
}

double ControlCenterPager::detailHeight() const
{
    return m_detail ? std::max(1.0, std::round(m_detail->shownBottom())) : 0;
}

bool ControlCenterPager::holdsMorphRoom() const
{
    return m_sheet && m_detail && m_progress > 0 && m_progress < 1;
}

ui::RectF ControlCenterPager::sourceRect() const
{
    if (m_source && m_source->isVisible())
        return m_source->geometry();
    return {0, 0, windowWidth(), detailHeight()};
}

ui::RectF ControlCenterPager::morphPanelRect() const
{
    const double main = m_main->windowHeight(windowScale(this));
    return {0, 0, windowWidth(), lerp(main, detailHeight(), m_progress)};
}

base::RectF ControlCenterPager::glassRoom() const
{
    return holdsMorphRoom() ? windowRect(this) : base::RectF();
}

double ControlCenterPager::sourceRadius() const
{
    const double page = componentRadius(ShellComponent::ControlCenter, panel::kPanelRadius);
    return m_source && m_source->isVisible() ? m_main->radiusOf(m_source) : page;
}

ui::RectF ControlCenterPager::sheetRect() const
{
    const ui::RectF from = sourceRect();
    const double t = m_progress;
    return {lerp(from.x, 0, t), lerp(from.y, 0, t), lerp(from.width, windowWidth(), t),
            lerp(from.height, detailHeight(), t)};
}

double ControlCenterPager::sheetRadius() const
{
    const ui::RectF sheet = sheetRect();
    const double page = componentRadius(ShellComponent::ControlCenter, panel::kPanelRadius);
    return std::min(lerp(sourceRadius(), page, m_progress), std::min(sheet.width, sheet.height) / 2);
}

// The page grows out of its module, its contents fading in as the other
// modules fade out where they are.
void ControlCenterPager::layoutGrowing()
{
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    m_main->setOpacity(m_detail ? 1 - ramp(0, kFadeOut, m_progress) : 1);
    m_main->setTransform({});
    if (!m_detail)
        return;
    const ui::RectF sheet = sheetRect();
    m_sheet->setGeometry({snapped(sheet.x), snapped(sheet.y), snapped(sheet.width), snapped(sheet.height)});
    m_sheet->setChildClipRadius(sheetRadius());
    m_detail->setGeometry({0, 0, windowWidth(), std::max(1.0, std::ceil(m_detail->shownBottom()))});
    m_detail->setOpacity(ramp(kContentFrom, kContentTo, m_progress));
    m_detail->setTransform({});
}

void ControlCenterPager::layout()
{
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    m_main->setGeometry({0, 0, m_main->width(), m_main->windowHeight(scale)});
    if (m_sheet) {
        layoutGrowing();
        return;
    }
    m_main->setOpacity(1 - m_progress);
    m_main->setTransform({{snapped(-kSlide * m_progress), 0}, 1});
    if (m_detail) {
        m_detail->setGeometry({0, 0, windowWidth(), std::max(1.0, std::ceil(m_detail->shownBottom()))});
        m_detail->setOpacity(m_progress);
        m_detail->setTransform({{snapped(kSlide * (1 - m_progress)), 0}, 1});
    }
}

void ControlCenterPager::childrenLaidOut()
{
    if (onGlassChanged)
        onGlassChanged();
}

// The glass a growing page wears on its way from its module's to the
// panel's.
static render::GlassParams between(const render::GlassParams &module, const render::GlassParams &page, double t)
{
    render::GlassParams glass = page;
    const auto mix = [t](float from, float to) { return float(lerp(from, to, t)); };
    glass.bevel = mix(module.bevel, page.bevel);
    glass.depth = mix(module.depth, page.depth);
    glass.profile = mix(module.profile, page.profile);
    glass.displacement = mix(module.displacement, page.displacement);
    glass.chroma = mix(module.chroma, page.chroma);
    glass.saturation = mix(module.saturation, page.saturation);
    glass.rim = mix(module.rim, page.rim);
    glass.tintRed = mix(module.tintRed, page.tintRed);
    glass.tintGreen = mix(module.tintGreen, page.tintGreen);
    glass.tintBlue = mix(module.tintBlue, page.tintBlue);
    glass.tintAlpha = mix(module.tintAlpha, page.tintAlpha);
    return glass;
}

void ControlCenterPager::appendGrowingGlass(std::vector<render::BackdropItem> &items,
                                            const GlassPresence &presence) const
{
    const bool grows = m_detail && m_source && m_source->isVisible();
    if (m_main->isVisible() && m_progress < 1) {
        m_main->appendGlass(items, float(m_detail ? 1 - ramp(0, kFadeOut, m_progress) : 1), presence,
                            grows ? m_source : nullptr);
    }
    if (!m_detail)
        return;
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    const ui::RectF sheet = sheetRect();
    const ui::PointF start = mapToWindow({sheet.x, sheet.y});
    const ui::PointF end = mapToWindow({sheet.x + sheet.width, sheet.y + sheet.height});
    render::BackdropItem page;
    page.rect = base::RectF(snapped(start.x), snapped(start.y), snapped(end.x - start.x), snapped(end.y - start.y));
    page.radius = sheetRadius();
    page.opacity = float(grows ? 1.0 : m_progress);
    const std::optional<PresenceStyle> &style = shellStyle().controlCenter.presence;
    items.push_back(presentItem(page, between(grows ? m_main->glassOf(m_source) : panel::moduleGlass(),
                                              panel::controlCenterGlass(), m_progress),
                                style.value_or(PresenceStyle {}), presence));
}

// The one panel as a piece of glass in the morph's room, which the window's
// own glass would fill.
void ControlCenterPager::appendPanelGlass(std::vector<render::BackdropItem> &items,
                                          const GlassPresence &presence) const
{
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    const ui::RectF rect = morphPanelRect();
    const ui::PointF start = mapToWindow({rect.x, rect.y});
    const ui::PointF end = mapToWindow({rect.x + rect.width, rect.y + rect.height});
    render::BackdropItem panel;
    panel.rect = base::RectF(snapped(start.x), snapped(start.y), snapped(end.x - start.x), snapped(end.y - start.y));
    panel.radius = componentRadius(ShellComponent::ControlCenter, panel::kPanelRadius);
    const std::optional<PresenceStyle> &style = shellStyle().controlCenter.presence;
    items.push_back(presentItem(panel, panel::controlCenterGlass(), style.value_or(PresenceStyle {}), presence));
}

std::vector<render::BackdropItem> ControlCenterPager::glass(const GlassPresence &presence) const
{
    std::vector<render::BackdropItem> items;
    if (!m_main->isSeparate()) {
        if (holdsMorphRoom())
            appendPanelGlass(items, presence);
        return items;
    }
    if (m_sheet) {
        appendGrowingGlass(items, presence);
        return items;
    }
    // A page slides in over the modules, which slide out behind the frame's
    // edge.
    const base::RectF frame = windowRect(this);
    if (m_main->isVisible() && m_progress < 1) {
        const size_t first = items.size();
        m_main->appendGlass(items, float(1 - m_progress), presence);
        if (m_detail) {
            for (size_t i = first; i < items.size(); ++i)
                items[i].clip = frame;
        }
    }
    if (m_detail && !frame.isEmpty()) {
        render::BackdropItem page;
        page.rect = frame;
        page.radius = componentRadius(ShellComponent::ControlCenter, panel::kPanelRadius);
        page.opacity = float(m_progress);
        const std::optional<PresenceStyle> &style = shellStyle().controlCenter.presence;
        items.push_back(presentItem(page, panel::controlCenterGlass(), style.value_or(PresenceStyle {}), presence));
    }
    return items;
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
