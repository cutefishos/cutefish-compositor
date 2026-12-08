// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/osd/osd.h"

#include <algorithm>
#include <cmath>

#include "base/dbus.h"
#include "base/i18n.h"
#include "base/logging.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/tiles.h"
#include "shell/shell_data.h"
#include "shell/shell_window.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "wm/window.h"

namespace cutefish::shell {

namespace dbus = base::dbus;
using cutefish::i18n::tr;

static const base::LogCategory cfOsd("cutefish.shell.osd");

// On PipeWire's scale, where 1 is normal.
static constexpr double kNormalVolume = 1.0;
static constexpr double kVolumeStep = kNormalVolume / Osd::kVolumeSteps;
static constexpr double kBrightnessStep = 100.0 / Osd::kBrightnessSteps;

static constexpr double kDot = 2;

// Holds the panel open and shows the knob under the pointer; dots mark each key step.
class Osd::Content final : public ui::View
{
public:
    explicit Content(Osd *osd)
        : m_osd(osd)
        , m_knob(this, [osd](double value) { osd->m_slider->setKnobOpacity(value); })
    {
        setTracksHover(true);
    }

    bool acceptsPointer() const override { return true; }

    void updateKnob() { m_knob.setShown(isHovered() || m_osd->m_slider->isPressed()); }

protected:
    void hoverChanged() override
    {
        m_osd->holdOpen();
        updateKnob();
    }

    void layout() override
    {
        const double scale = window() && window()->scale() > 0 ? window()->scale() : 1;
        TileSlider::layoutModule(geometry().width, scale, TileSlider::kPadding, m_osd->m_title, m_osd->m_low,
                                 m_osd->m_high, m_osd->m_slider);
    }

    void paint(ui::Painter &painter) override
    {
        const int steps = m_osd->steps();
        if (steps <= 0)
            return;
        const ui::RectF line = m_osd->m_slider->geometry();
        const double scale = painter.scale();
        const double y = snapToDevice(line.y + line.height / 2 + LevelSlider::kLineThickness / 2 + 4, scale);
        const ui::Color dot = panel::secondaryTextColor(this);
        // Where the fill ends after each press, its round end included.
        const double inset = LevelSlider::kLineThickness / 2;
        for (int i = 0; i <= steps; ++i) {
            const double x = line.x + inset + (line.width - 2 * inset) * m_osd->stepPosition(i);
            painter.fillRoundedRect({snapToDevice(x - kDot / 2, scale), y, kDot, kDot}, kDot / 2, dot);
        }
    }

private:
    Osd *m_osd;
    HoverFade m_knob;
};

// Draws the panel's glass and its held knob's lens, once a frame.
class Osd::Root final : public ui::View, public KnobGlassHost
{
public:
    explicit Root(Osd *osd)
        : m_osd(osd)
    {
    }

    void knobGlassChanged() override { requestPaint(); }

protected:
    void paint(ui::Painter &) override { m_osd->syncGlass(); }

private:
    Osd *m_osd;
};

Osd::Osd(Shell *shell, std::unique_ptr<OsdLevels> levels)
    : m_shell(shell)
    , m_levels(std::move(levels))
    , m_hideTimer(core::mainLoop())
    , m_settleTimer(core::mainLoop())
{
    m_window = std::make_unique<ShellWindow>(shell, wm::WindowRole::Osd);
    m_window->setFocusPolicy(wm::FocusPolicy::NoFocus);
    m_window->surface()->setCastsShadow(false);
    auto root = std::make_unique<Root>(this);
    m_root = root.get();
    m_content = root->addChild<Content>(this);
    m_content->setGeometry({0, 0, double(kWidth), double(kHeight)});
    // White ink over grey glass: the Control Center's palette, its levels
    // white.
    panel::setControlCenterRoot(m_content, true);
    m_title = m_content->addChild<ui::Label>();
    m_title->setWeight(panel::kModuleTitleWeight);
    m_title->setElide(ui::Label::Elide::Right);
    m_low = m_content->addChild<SvgIcon>();
    m_high = m_content->addChild<SvgIcon>();
    m_slider = m_content->addChild<LevelSlider>();
    m_slider->setRange(0, 1, 0);
    m_slider->onMoved = [this](double fraction) { moved(fraction); };
    m_slider->onPressedChanged = [this] {
        holdOpen();
        m_content->updateKnob();
    };
    m_window->setContentView(std::move(root));
    m_window->setSize(base::Size(kWidth, kHeight));
    m_presence = std::make_unique<GlassPresenceAnimator>([this](const GlassPresence &presence) {
        applyPresence(presence);
    });
    m_presence->reset();

    m_hideTimer.setSingleShot(true);
    m_hideTimer.setInterval(kHideDelay);
    m_hideTimer.onTimeout = [this] { hide(); };
    m_settleTimer.setSingleShot(true);
    m_settleTimer.setInterval(kSettle);
    m_settleTimer.onTimeout = [this] {
        m_pendingVolume = -1;
        m_pendingMuted = -1;
        m_pendingMicrophoneMuted = -1;
        m_pendingBrightness = -1;
        m_pendingKeyboardBrightness = -1;
        update();
    };

    m_subscriptions.push_back(m_levels->changed.connect([this] { update(); }));
    m_subscriptions.push_back(m_levels->keyboardChangedByFirmware.connect([this] {
        present(Kind::KeyboardBrightness);
    }));
    m_subscriptions.push_back(m_shell->outputsChanged.connect([this] {
        if (isShown())
            place();
    }));
    update();
}

Osd::~Osd()
{
    m_presence.reset();
    panel::setControlCenterRoot(m_content, false);
    m_subscriptions.clear();
    if (m_service && m_shell->bus())
        m_shell->bus()->releaseName("org.cutefish.Osd");
    m_service.reset();
    m_window.reset();
}

bool Osd::registerService()
{
    if (m_service)
        return true;
    dbus::Connection *bus = m_shell->bus();
    if (!bus)
        return false;
    auto object = std::make_unique<dbus::Object>(bus, "/Osd", "org.cutefish.Osd");
    object->addMethod("volumeDown", [this] { volumeDown(); });
    object->addMethod("volumeUp", [this] { volumeUp(); });
    object->addMethod("toggleMute", [this] { toggleMute(); });
    object->addMethod("toggleMicrophoneMute", [this] { toggleMicrophoneMute(); });
    object->addMethod("brightnessDown", [this] { brightnessDown(); });
    object->addMethod("brightnessUp", [this] { brightnessUp(); });
    object->addMethod("keyboardBrightnessDown", [this] { keyboardBrightnessDown(); });
    object->addMethod("keyboardBrightnessUp", [this] { keyboardBrightnessUp(); });
    if (!object->publish() || !bus->requestName("org.cutefish.Osd", dbus::Connection::DoNotQueue)) {
        CF_WARNING(cfOsd) << "Cannot own org.cutefish.Osd";
        return false;
    }
    m_service = std::move(object);
    return true;
}

bool Osd::isShown() const
{
    return m_window->isShown();
}

bool Osd::barCovered() const
{
    if (!m_barCovered)
        return false;
    ShellWindow *bar = m_items ? m_items->levelBar() : nullptr;
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    return output && m_barCovered(output->bounds);
}

std::optional<MenuBarLevelItems::Level> Osd::levelOf(Kind kind)
{
    switch (kind) {
    case Kind::Volume:
        return MenuBarLevelItems::Level::Volume;
    case Kind::Brightness:
        return MenuBarLevelItems::Level::Display;
    case Kind::Microphone:
    case Kind::KeyboardBrightness:
        break;
    }
    return std::nullopt;
}

std::optional<MenuBarLevelItems::Item> Osd::item() const
{
    if (!m_items || barCovered())
        return std::nullopt;
    using Item = MenuBarLevelItems::Item;
    if (m_kind == Kind::Volume && m_items->levelAnchor(Item::Sound))
        return Item::Sound;
    if (m_items->levelAnchor(Item::ControlCenter))
        return Item::ControlCenter;
    return std::nullopt;
}

std::string Osd::barIcon() const
{
    switch (m_kind) {
    case Kind::Brightness:
        return "display";
    case Kind::KeyboardBrightness:
        return "keyboard-brightness";
    case Kind::Microphone:
        return "microphone";
    case Kind::Volume:
        break;
    }
    return volumeIcon();
}

base::Rect Osd::geometry() const
{
    ShellWindow *bar = m_items ? m_items->levelBar() : nullptr;
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    if (!output)
        return base::Rect(0, 0, kWidth, kHeight);
    // Over full-screen content the bar is away: where it would hang, at the
    // screen's horizontal centre.
    if (barCovered()) {
        const base::Rect screen = output->bounds;
        const int barHeight = bar ? bar->geometry().height() : m_shell->workArea(*output).y() - screen.y();
        return base::Rect(int(std::lround(screen.x() + (screen.width() - kWidth) / 2.0)),
                          screen.y() + barHeight + kTopMargin, kWidth, kHeight);
    }
    const base::Rect area = m_shell->workArea(*output);
    const int margin = int(panel::kPopupMargin);
    if (const std::optional<MenuBarLevelItems::Item> anchored = item()) {
        const base::Rect anchor = *m_items->levelAnchor(*anchored);
        const base::Point origin = bar ? bar->geometry().topLeft() : base::Point();
        const double centre = origin.x() + anchor.x() + anchor.width() / 2.0;
        const int x = std::clamp(int(std::lround(centre - kWidth / 2.0)), area.x() + margin,
                                 area.x() + area.width() - kWidth - margin);
        return base::Rect(x, origin.y() + anchor.y() + anchor.height() + kTopMargin, kWidth, kHeight);
    }
    return base::Rect(int(std::lround(area.x() + (area.width() - kWidth) / 2.0)), area.y() + kTopMargin, kWidth,
                      kHeight);
}

void Osd::place()
{
    m_window->setGeometry(geometry());
}

// Hung from the bar: it grows down from its top centre as it comes, a little
// smaller first, and shrinks back up into it as it goes.
void Osd::applyPresence(const GlassPresence &presence)
{
    const double scale = presence.scale(-kRise);
    const double hang = kHeight / 2.0 * (scale - 1);
    m_content->setTransform(scale == 1 ? ui::Transform {} : ui::Transform {{0, hang}, scale});
    m_content->setOpacity(presence.contentOpacity());
    m_root->requestPaint();
}

// A module of the Control Center on its own: the modules' glass on the
// Control Center's curves, without the frost behind it.
void Osd::syncGlass()
{
    const GlassPresence &presence = m_presence->state();
    const ui::PointF start = m_content->mapToWindow({0, 0});
    const ui::PointF end = m_content->mapToWindow({double(kWidth), double(kHeight)});
    render::BackdropItem pill;
    pill.rect = base::RectF(start.x, start.y, end.x - start.x, end.y - start.y);
    pill.radius = panel::kModuleRadius * presence.scale(-kRise);
    const std::vector<render::BackdropItem> items {
            presentItem(pill, shellGlass(GlassRole::Module, {double(kWidth), double(kHeight)}), presence)};
    render::GlassParams surface = panel::moduleBackdrop();
    surface.auraSpread = 0;
    surface.auraOpacity = 0;
    surface = presentSurface(surface, presence);
    if (!(items == m_window->surface()->backgroundBlurItems() && surface == m_window->surface()->glass()))
        m_window->setBackgroundBlurItems(items, surface);

    // Going, a held knob's lens drains with the rest of the glass.
    std::vector<render::BackdropItem> knobs = LevelSlider::knobGlass(m_root);
    for (render::BackdropItem &knob : knobs)
        knob.opacity *= float(presence.glassOpacity());
    m_window->setContentGlass(knobs, LevelSlider::knobGlassParams());
}

void Osd::light()
{
    if (!m_items)
        return;
    const std::optional<MenuBarLevelItems::Item> lit = item();
    // The Sound item already shows the level.
    m_items->showLevel(lit, lit == MenuBarLevelItems::Item::ControlCenter ? barIcon() : std::string());
}

void Osd::setBarItems(MenuBarLevelItems *items)
{
    if (items == m_items)
        return;
    // A null bar is going: nothing of it is lit any more, nor called.
    if (!items) {
        m_items = nullptr;
        cut();
        return;
    }
    if (m_items && isShown())
        m_items->showLevel(std::nullopt, {});
    m_items = items;
    if (isShown())
        present(m_kind);
}

void Osd::dismiss()
{
    if (isShown())
        hide();
}

void Osd::holdOpen()
{
    if (m_content->isHovered() || m_slider->isPressed())
        m_hideTimer.stop();
    else if (isShown())
        m_hideTimer.start();
}

void Osd::moved(double fraction)
{
    switch (m_kind) {
    case Kind::Volume:
        m_pendingVolume = fraction * kNormalVolume;
        m_levels->setVolume(m_pendingVolume);
        if (muted() != (fraction <= 0)) {
            m_pendingMuted = fraction <= 0 ? 1 : 0;
            m_levels->setMuted(fraction <= 0);
        }
        break;
    case Kind::Brightness:
        m_pendingBrightness = std::round(fraction * 100);
        m_levels->setBrightness(int(m_pendingBrightness));
        break;
    case Kind::KeyboardBrightness:
        m_pendingKeyboardBrightness = int(std::lround(fraction * m_levels->keyboardMaximum()));
        m_levels->setKeyboardBrightness(m_pendingKeyboardBrightness);
        break;
    case Kind::Microphone:
        return;
    }
    settle();
    update();
    light();
}

int Osd::keyboardStep() const
{
    return std::max(1, int(std::lround(m_levels->keyboardMaximum() / 10.0)));
}

double Osd::stepPosition(int index) const
{
    if (m_kind == Kind::KeyboardBrightness) {
        const int maximum = m_levels->keyboardMaximum();
        return maximum > 0 ? double(std::min(index * keyboardStep(), maximum)) / maximum : 0;
    }
    const int count = steps();
    return count > 0 ? double(index) / count : 0;
}

int Osd::steps() const
{
    switch (m_kind) {
    case Kind::Volume:
        return kVolumeSteps;
    case Kind::Brightness:
        return kBrightnessSteps;
    case Kind::KeyboardBrightness: {
        const int maximum = m_levels->keyboardMaximum();
        if (maximum <= 0)
            return 0;
        const int step = keyboardStep();
        return (maximum + step - 1) / step;
    }
    case Kind::Microphone:
        break;
    }
    return 0;
}

void Osd::present(Kind kind)
{
    // The keys then move the open panel's own controls.
    if (const std::optional<MenuBarLevelItems::Level> level = levelOf(kind);
        level && m_items && m_items->showsLevelControls(*level)) {
        dismiss();
        return;
    }
    m_kind = kind;
    update();
    place();
    light();
    m_window->show();
    // In as the Control Center comes, from wherever a going left it.
    m_presence->show(m_content->window());
    m_content->requestPaint();
    holdOpen();
    if (!m_content->isHovered() && !m_slider->isPressed())
        m_hideTimer.start();
}

void Osd::hide()
{
    m_hideTimer.stop();
    if (m_items)
        m_items->showLevel(std::nullopt, {});
    if (!isShown() || isClosing())
        return;
    // Out as the Control Center goes, the window kept until it has.
    m_slider->cancelPress();
    m_presence->hide(m_content->window(), [this] { cut(); });
}

void Osd::cut()
{
    // Hidden first, so letting go of the slider does not hold it open again.
    m_window->hide();
    m_slider->cancelPress(false);
    m_hideTimer.stop();
    m_presence->reset();
}

void Osd::settle()
{
    m_settleTimer.start();
}

double Osd::volume() const
{
    return m_pendingVolume >= 0 ? m_pendingVolume : m_levels->hasSink() ? m_levels->volume() : 0;
}

bool Osd::muted() const
{
    return m_pendingMuted >= 0 ? m_pendingMuted == 1
                               : m_levels->hasSink() && m_levels->muted();
}

bool Osd::microphoneMuted() const
{
    return m_pendingMicrophoneMuted >= 0 ? m_pendingMicrophoneMuted == 1
                                         : m_levels->hasMicrophone() && m_levels->microphoneMuted();
}

double Osd::brightness() const
{
    return m_pendingBrightness >= 0 ? m_pendingBrightness : m_levels->brightness();
}

int Osd::keyboardBrightness() const
{
    return m_pendingKeyboardBrightness >= 0 ? m_pendingKeyboardBrightness
                                            : m_levels->keyboardBrightness();
}

double Osd::position() const
{
    switch (m_kind) {
    case Kind::Brightness:
        return std::clamp(brightness() / 100, 0.0, 1.0);
    case Kind::KeyboardBrightness:
        return m_levels->keyboardMaximum() > 0
                ? double(keyboardBrightness()) / m_levels->keyboardMaximum()
                : 0;
    case Kind::Microphone:
        if (!m_levels->hasMicrophone() || microphoneMuted())
            return 0;
        return std::clamp(m_levels->microphoneVolume() / kNormalVolume, 0.0, 1.0);
    case Kind::Volume:
        break;
    }
    return muted() ? 0 : std::clamp(volume() / kNormalVolume, 0.0, 1.0);
}

std::string Osd::iconFile() const
{
    switch (m_kind) {
    case Kind::Brightness:
        return shellDataFile("brightness.svg");
    case Kind::KeyboardBrightness:
        return shellDataFile("keyboard-brightness.svg");
    case Kind::Microphone:
        return shellDataFile(microphoneMuted() ? "microphone-muted.svg" : "microphone.svg");
    case Kind::Volume:
        break;
    }
    return shellDataFile(volumeIcon() + ".svg");
}

std::string Osd::volumeIcon() const
{
    const double percent = volume() / kNormalVolume * 100;
    if (muted() || percent <= 0)
        return "audio-volume-muted-symbolic";
    if (percent <= 25)
        return "audio-volume-low-symbolic";
    if (percent <= 75)
        return "audio-volume-medium-symbolic";
    return "audio-volume-high-symbolic";
}

void Osd::update()
{
    switch (m_kind) {
    case Kind::Volume: {
        const std::string name = m_levels->sinkName();
        m_title->setText(name.empty() ? tr("Sound") : name);
        m_low->setFile(shellDataFile(muted() ? "audio-volume-muted-symbolic.svg" : "audio-volume-low-symbolic.svg"));
        m_high->setFile(shellDataFile("audio-volume-high-symbolic.svg"));
        break;
    }
    case Kind::Microphone:
        m_title->setText(tr("Microphone"));
        m_low->setFile(iconFile());
        m_high->setFile(shellDataFile("microphone.svg"));
        break;
    case Kind::Brightness:
        m_title->setText(tr("Display"));
        m_low->setFile(shellDataFile("brightness.svg"));
        m_high->setFile(shellDataFile("brightness.svg"));
        break;
    case Kind::KeyboardBrightness:
        m_title->setText(tr("Keyboard Brightness"));
        m_low->setFile(shellDataFile("keyboard-brightness.svg"));
        m_high->setFile(shellDataFile("keyboard-brightness.svg"));
        break;
    }
    const ui::Color ink = panel::textColor(m_content);
    m_title->setColor(ink);
    m_low->setTint(ink);
    m_high->setTint(ink);
    m_slider->setEnabled(m_kind != Kind::Microphone);
    m_slider->setValue(position());
    m_content->requestLayout();
    m_content->requestPaint();
}

void Osd::volumeUp()
{
    if (!m_levels->hasSink())
        return;
    if (muted()) {
        m_pendingMuted = 0;
        m_levels->setMuted(false);
    }
    // Another application can raise it past the normal volume; up never
    // lowers it.
    const double current = volume();
    m_pendingVolume = std::max(current,
                               std::min(kNormalVolume, (std::round(current / kVolumeStep) + 1) * kVolumeStep));
    settle();
    m_levels->setVolume(m_pendingVolume);
    present(Kind::Volume);
}

void Osd::volumeDown()
{
    if (!m_levels->hasSink())
        return;
    // Muted stays muted; the key only shows it.
    if (!muted()) {
        const double value = std::max(0.0, (std::round(volume() / kVolumeStep) - 1) * kVolumeStep);
        m_pendingVolume = value;
        settle();
        m_levels->setVolume(value);
        if (value == 0) {
            m_pendingMuted = 1;
            m_levels->setMuted(true);
        }
    }
    present(Kind::Volume);
}

void Osd::toggleMute()
{
    if (!m_levels->hasSink())
        return;
    const bool mute = !muted();
    m_pendingMuted = mute ? 1 : 0;
    settle();
    m_levels->setMuted(mute);
    present(Kind::Volume);
}

void Osd::toggleMicrophoneMute()
{
    if (!m_levels->hasMicrophone())
        return;
    const bool mute = !microphoneMuted();
    m_pendingMicrophoneMuted = mute ? 1 : 0;
    settle();
    m_levels->setMicrophoneMuted(mute);
    present(Kind::Microphone);
}

void Osd::stepBrightness(int steps)
{
    if (!m_levels->brightnessEnabled())
        return;
    const double index = std::round(brightness() / kBrightnessStep) + steps;
    const int value = int(std::clamp(std::round(index * kBrightnessStep), 0.0, 100.0));
    m_pendingBrightness = value;
    settle();
    m_levels->setBrightness(value);
    present(Kind::Brightness);
}

void Osd::brightnessUp()
{
    stepBrightness(1);
}

void Osd::brightnessDown()
{
    stepBrightness(-1);
}

void Osd::stepKeyboardBrightness(int steps)
{
    const int maximum = m_levels->keyboardMaximum();
    if (maximum <= 0)
        return;
    const int step = keyboardStep();
    const int index = int(std::lround(double(keyboardBrightness()) / step)) + steps;
    const int value = std::clamp(index * step, 0, maximum);
    m_pendingKeyboardBrightness = value;
    settle();
    m_levels->setKeyboardBrightness(value);
    present(Kind::KeyboardBrightness);
}

void Osd::keyboardBrightnessUp()
{
    stepKeyboardBrightness(1);
}

void Osd::keyboardBrightnessDown()
{
    stepKeyboardBrightness(-1);
}

} // namespace cutefish::shell
