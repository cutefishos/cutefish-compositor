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
        if (onWirelessDetail)
            onWirelessDetail();
    };

    m_bluetooth = addChild<CardItem>();
    m_bluetooth->setArtwork("bluetooth-symbolic");
    m_bluetooth->setTitle(tr("Bluetooth"));
    m_bluetooth->onClicked = [this] { m_services.setBluetoothEnabled(!m_services.bluetoothEnabled()); };
    m_bluetooth->setHasDetail(true);
    m_bluetooth->onDetail = [this] {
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
    m_brightness->slider()->onMoved = [this](double value) {
        m_services.setBrightness(int(std::lround(value)));
    };

    m_sound = addChild<TileSlider>(tr("Sound"));
    m_sound->setIcons(panel::artwork("audio-volume-low-symbolic", true),
                      panel::artwork("audio-volume-high-symbolic", true));
    m_sound->setHasDetail(true);
    m_sound->onDetail = [this] {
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
        m_sound->setModule(true);
        m_users->setCapsule(true);
    }

    refresh();
}

ControlCenterView::~ControlCenterView() = default;

void ControlCenterView::retranslate()
{
    m_wireless->setTitle(tr("Wi-Fi"));
    m_bluetooth->setTitle(tr("Bluetooth"));
    m_darkMode->setTitle(tr("Dark Mode"));
    m_doNotDisturb->setTitle(tr("Do Not Disturb"));
    m_camera->setTitle(tr("Camera"));
    m_microphone->setTitle(tr("Microphone"));
    // TRANSLATORS: the title of the screen brightness slider.
    m_brightness->setTitle(tr("Display"));
    m_sound->setTitle(tr("Sound"));
    m_users->retranslate();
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
    m_darkMode->setStatus(m_darkMode->isChecked() ? tr("On") : tr("Off"));
    m_doNotDisturb->setChecked(m_services.doNotDisturb());
    m_doNotDisturb->setStatus(m_doNotDisturb->isChecked() ? tr("On") : tr("Off"));
    m_camera->setChecked(m_services.cameraEnabled());
    m_camera->setStatus(m_camera->isChecked() ? tr("On") : tr("Off"));
    m_microphone->setChecked(m_services.microphoneEnabled());
    m_microphone->setStatus(m_microphone->isChecked() ? tr("On") : tr("Off"));

    m_media->setState(m_services.media());

    m_brightness->setVisible(m_services.brightnessEnabled());
    m_brightness->slider()->setValue(m_services.brightness());

    const bool sink = m_services.hasSink();
    m_sound->setVisible(sink);
    m_sound->slider()->setValue(sink ? m_services.volume() : 0);
    m_sound->slider()->setIcon(panel::artwork(volumeIconName(sink, m_services.volume()), false));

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
                                    const GlassPresence &presence) const
{
    const std::optional<PresenceStyle> &style = shellStyle().controlCenter.presence;
    const auto add = [&](const ui::View *module, bool circular) {
        const base::RectF rect = windowRect(module);
        if (!module->isVisible() || rect.isEmpty())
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
    add(m_brightness, false);
    add(m_sound, false);
    for (const CardItem *circle : circles())
        add(circle, true);
}

double ControlCenterView::layoutHeight() const
{
    if (m_separate)
        return separateHeight();
    const double width = kWidth - 2 * kGap;
    std::vector<double> heights;
    if (m_users->isVisible())
        heights.push_back(m_users->heightForWidth(width));
    int cards = 0;
    for (const CardItem *card : {m_wireless, m_bluetooth, m_darkMode, m_doNotDisturb, m_camera, m_microphone})
        cards += card->isVisible();
    const int rows = (cards + 1) / 2;
    if (rows > 0)
        heights.push_back(rows * CardItem::kHeight + (rows - 1) * kGap);
    heights.push_back(MediaTile::kHeight);
    if (m_brightness->isVisible())
        heights.push_back(m_brightness->heightForWidth(width));
    if (m_sound->isVisible())
        heights.push_back(m_sound->heightForWidth(width));
    double height = 0;
    for (double value : heights)
        height += value;
    return height + (heights.size() - 1) * kGap;
}

double ControlCenterView::windowHeight(double scale) const
{
    double size = std::ceil(layoutHeight() + (m_separate ? 0 : kGap * 2));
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

    const double width = kWidth - 2 * kGap;
    double y = kGap;

    if (m_users->isVisible()) {
        const double height = m_users->heightForWidth(width);
        m_users->setGeometry({kGap, y, width, height});
        y += height + kGap;
    }

    const double cellWidth = (width - kGap) / 2;
    int index = 0;
    for (CardItem *card : {m_wireless, m_bluetooth, m_darkMode, m_doNotDisturb, m_camera, m_microphone}) {
        if (!card->isVisible())
            continue;
        const int row = index / 2;
        const int column = index % 2;
        card->setGeometry({kGap + column * (cellWidth + kGap), y + row * (CardItem::kHeight + kGap), cellWidth,
                           CardItem::kHeight});
        ++index;
    }
    const int rows = (index + 1) / 2;
    if (rows > 0)
        y += rows * CardItem::kHeight + (rows - 1) * kGap + kGap;

    m_media->setGeometry({kGap, y, width, MediaTile::kHeight});
    y += MediaTile::kHeight + kGap;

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

ControlCenterPager::ControlCenterPager(std::unique_ptr<ControlCenterView> main)
{
    m_main = main.get();
    addChild(std::move(main));
    m_main->onHeightChanged = [this] { sizeChanged(); };
    panel::setControlCenterRoot(this, true);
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
        takeChild(m_detail);
    m_detail = page.get();
    addChild(std::move(page));
    m_detail->onShownBottomChanged = [this] {
        requestLayout();
        sizeChanged();
    };
    m_detail->setGeometry({0, 0, pageWidth(), m_detail->contentHeight()});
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
    setClipsChildren(true);
    setChildClipRadius(componentRadius(ShellComponent::ControlCenter, panel::kPanelRadius));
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
        takeChild(m_detail);
        m_detail = nullptr;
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

// A page of separate modules is as wide as their grid, so the window keeps
// its width.
double ControlCenterPager::pageWidth() const
{
    return m_main->isSeparate() ? ControlCenterView::kSeparateWidth : status_panel::kWidth;
}

double ControlCenterPager::windowWidth() const
{
    const double main = m_main->width();
    if (!m_detail)
        return main;
    return std::round(main + (pageWidth() - main) * m_progress);
}

double ControlCenterPager::windowHeight(double scale) const
{
    const double main = m_main->windowHeight(scale);
    if (!m_detail)
        return main;
    const double detail = std::max(1.0, std::round(m_detail->shownBottom()));
    if (m_progress <= 0)
        return main;
    if (m_progress >= 1)
        return detail;
    return std::round(main + (detail - main) * m_progress);
}

void ControlCenterPager::layout()
{
    const double scale = windowScale(this);
    const auto snapped = [scale](double x) { return std::round(x * scale) / scale; };
    m_main->setGeometry({0, 0, m_main->width(), m_main->windowHeight(scale)});
    m_main->setOpacity(1 - m_progress);
    m_main->setTransform({{snapped(-kSlide * m_progress), 0}, 1});
    if (m_detail) {
        m_detail->setGeometry({0, 0, pageWidth(), std::max(1.0, std::ceil(m_detail->shownBottom()))});
        m_detail->setOpacity(m_progress);
        m_detail->setTransform({{snapped(kSlide * (1 - m_progress)), 0}, 1});
    }
}

void ControlCenterPager::childrenLaidOut()
{
    if (onGlassChanged)
        onGlassChanged();
}

std::vector<render::BackdropItem> ControlCenterPager::glass(const GlassPresence &presence) const
{
    std::vector<render::BackdropItem> items;
    if (!m_main->isSeparate())
        return items;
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
