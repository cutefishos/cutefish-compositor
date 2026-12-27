// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/osd/osd.h"

#include <algorithm>
#include <cmath>

#include "base/dbus.h"
#include "base/i18n.h"
#include "base/logging.h"
#include "base/strings.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "input/keyboard_settings.h"
#include "shell/controlcenter/control_center_services.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/glass_presence.h"
#include "shell/controlcenter/tiles.h"
#include "shell/osd/level_track.h"
#include "shell/shell_data.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "ui/animation.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"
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
static constexpr double kDotGap = 4;

static double scaleOf(const ui::View *view)
{
    const ui::Window *window = view->window();
    return window && window->scale() > 0 ? window->scale() : 1;
}

// The level as a slider module: its name over the slider, a dot under it
// where each key press lands, and the knob only under the pointer, which
// holds the OSD open.
class Osd::Module final : public ui::View
{
public:
    explicit Module(Osd *osd)
        : m_osd(osd)
    {
        setTracksHover(true);
    }

    bool acceptsPointer() const override { return true; }

    double height() const
    {
        if (m_osd->m_separate)
            return TileSlider::kModuleHeight;
        return std::ceil(TileSlider::titledHeight(m_osd->m_title, scaleOf(this)));
    }

    void updateKnob() { showKnob(isHovered() || m_osd->m_slider->isPressed()); }

protected:
    void hoverChanged() override
    {
        m_osd->holdOpen();
        updateKnob();
    }

    void layout() override
    {
        if (m_osd->m_separate) {
            const ui::Color ink = panel::moduleTextColor(this);
            m_osd->m_title->setColor(ink);
            m_osd->m_low->setTint(ink);
            m_osd->m_high->setTint(ink);
            TileSlider::layoutModule(geometry().width, scaleOf(this), TileSlider::kModulePadding, m_osd->m_title,
                                     m_osd->m_low, m_osd->m_high, m_osd->m_slider);
            return;
        }
        m_osd->m_title->setColor(panel::ink(this));
        TileSlider::layoutTitled(m_osd->m_title, m_osd->m_slider, geometry().width, scaleOf(this));
    }

    void paint(ui::Painter &painter) override
    {
        const int steps = m_osd->steps();
        if (steps <= 0)
            return;
        // Under where the knob's centre comes to rest after each press.
        const ui::RectF slider = m_osd->m_slider->geometry();
        const double scale = painter.scale();
        const ui::Color dot = panel::secondaryTextColor(this);
        const bool line = m_osd->m_slider->isLine();
        // A line's dots sit close under it, where its fill ends after each
        // press, its round end included.
        const double inset = line ? LevelTrack::kLineThickness / 2 : slider.height / 2;
        const double y = snapToDevice(line ? slider.y + slider.height / 2 + LevelTrack::kLineThickness / 2 + kDotGap
                                           : slider.y + slider.height + kDotGap,
                                      scale);
        const double travel = slider.width - 2 * inset;
        for (int i = 0; i <= steps; ++i) {
            const double x = slider.x + inset + travel * m_osd->stepPosition(i);
            painter.fillRoundedRect({snapToDevice(x - kDot / 2, scale), y, kDot, kDot}, kDot / 2, dot);
        }
    }

private:
    void showKnob(bool shown)
    {
        const double target = shown ? 1 : 0;
        if (target == m_knobTarget)
            return;
        m_knobTarget = target;
        if (m_fade)
            m_fade->stop();
        if (!window()) {
            m_osd->m_slider->setKnobOpacity(target);
            return;
        }
        if (!m_fade) {
            m_fade = std::make_unique<ui::Animation>(window());
            m_fade->setDuration(Osd::kKnobFade);
            m_fade->setEasing(ui::Animation::Easing::OutQuad);
            m_fade->onUpdate = [this](double t) {
                m_osd->m_slider->setKnobOpacity(m_knobFrom + (m_knobTarget - m_knobFrom) * t);
            };
        }
        m_knobFrom = m_osd->m_slider->knobOpacity();
        m_fade->start();
    }

    Osd *m_osd;
    std::unique_ptr<ui::Animation> m_fade;
    double m_knobFrom = 0;
    double m_knobTarget = 0;
};

// Holds the level's track or its module, and has the window draw a held
// knob's lens.
class Osd::Root final : public ui::View, public KnobGlassHost
{
public:
    explicit Root(Osd *osd)
        : m_osd(osd)
    {
    }

    void knobGlassChanged() override { m_osd->applyKnobGlass(); }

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
    auto track = std::make_unique<LevelTrack>();
    m_track = track.get();
    auto content = std::make_unique<Root>(this);
    m_content = content.get();
    content->addChild(std::move(track));
    m_track->setGeometry({double(kPadding), double(kPadding), double(kWidth - 2 * kPadding),
                          double(kTrackHeight)});
    m_layoutLabel = content->addChild<ui::Label>();
    m_layoutLabel->setTextAlignment(ui::Label::TextAlignment::Center);
    m_layoutLabel->setVerticallyCentered(true);
    m_layoutLabel->setElide(ui::Label::Elide::Middle);
    m_layoutLabel->setFontSize(18);
    m_layoutLabel->setWeight(600);
    m_module = content->addChild<Module>(this);
    // A module of the Control Center's: it wears its palette.
    panel::setControlCenterRoot(m_module, true);
    m_title = m_module->addChild<ui::Label>();
    m_title->setElide(ui::Label::Elide::Right);
    m_slider = m_module->addChild<LevelSlider>();
    m_low = m_module->addChild<SvgIcon>();
    m_high = m_module->addChild<SvgIcon>();
    m_slider->setRange(0, 1, 0);
    m_slider->setKnobOpacity(0);
    m_slider->onMoved = [this](double fraction) { moved(fraction); };
    m_slider->onPressedChanged = [this] {
        holdOpen();
        m_module->updateKnob();
    };
    m_window->setContentView(std::move(content));
    m_hung = shellStyle().osd.position == OsdPosition::BarItem;
    m_presence = std::make_unique<GlassPresenceAnimator>([this] { applyPresence(); });
    configure();
    m_subscriptions.push_back(m_shell->styleChanged.connect([this] {
        const bool hung = shellStyle().osd.position == OsdPosition::BarItem;
        if (hung != m_hung) {
            // Another shape opens anew.
            cut();
            m_hung = hung;
        }
        configure();
        update();
    }));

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
    m_layoutChanged.reset();
    m_subscriptions.clear();
    if (m_service && m_shell->bus())
        m_shell->bus()->releaseName("org.cutefish.Osd");
    m_service.reset();
    m_presence.reset();
    panel::setControlCenterRoot(m_module, false);
    m_window.reset();
}

void Osd::followKeyboardLayout(input::KeyboardSettings &settings)
{
    m_layoutChanged = settings.layoutChanged.connect([this, &settings, last = settings.layout()]() mutable {
        const auto active = settings.layout();
        // Changing from an inherited layout to the same explicit layout can
        // notify settings clients without changing what the keyboard types.
        if (active == last)
            return;
        last = active;
        m_layoutLabel->setText(base::strings::toUpper(active));
        present(Kind::KeyboardLayout);
    });
}

void Osd::configure()
{
    m_separate = m_hung && panel::separateModules();
    const bool layout = m_kind == Kind::KeyboardLayout;
    m_layoutLabel->setVisible(layout);
    m_track->setVisible(!layout && !m_hung);
    m_module->setVisible(!layout && m_hung);
    m_slider->setLine(m_separate);
    m_title->setWeight(m_separate ? panel::kModuleTitleWeight : 400);
    m_low->setVisible(m_separate);
    m_high->setVisible(m_separate);
    // The track is for the eye only: clicks go to whatever is underneath.
    // The module's slider sets the level, but not while it goes.
    m_window->setAcceptsInput(m_hung && !layout && !m_presence->isHiding());
    // A module casts no shadow, as in the Control Center.
    m_window->surface()->setCastsShadow(!m_hung);
    const base::Size size = this->size();
    m_module->setGeometry({0, 0, double(size.width()), double(size.height())});
    m_layoutLabel->setGeometry({double(kPadding), 0, double(size.width() - 2 * kPadding), double(size.height())});
    m_window->setSize(size);
    applyPresence();
}

base::Size Osd::size() const
{
    return m_hung ? base::Size(kModuleWidth, int(m_module->height())) : base::Size(kWidth, kHeight);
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

bool Osd::isClosing() const
{
    return m_presence->isHiding();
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
    case Kind::KeyboardLayout:
        break;
    }
    return std::nullopt;
}

// The volume hangs from the Sound item where the bar shows one; every other
// level, and the volume without it, from the Control Center's.
std::optional<MenuBarLevelItems::Item> Osd::item() const
{
    if (!m_items || barCovered())
        return std::nullopt;
    using Item = MenuBarLevelItems::Item;
    if (m_kind == Kind::KeyboardLayout)
        return m_items->levelAnchor(Item::KeyboardLayout) ? std::optional(Item::KeyboardLayout) : std::nullopt;
    if (m_kind == Kind::Volume && m_items->levelAnchor(Item::Sound))
        return Item::Sound;
    if (m_items->levelAnchor(Item::ControlCenter))
        return Item::ControlCenter;
    return std::nullopt;
}

base::Rect Osd::hungGeometry() const
{
    const base::Size size = this->size();
    ShellWindow *bar = m_items ? m_items->levelBar() : nullptr;
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    if (!output)
        return base::Rect(base::Point(), size);
    const auto centred = [&](const base::Rect &area, int y) {
        return base::Rect(base::Point(int(std::lround(area.x() + (area.width() - size.width()) / 2.0)), y), size);
    };
    const base::Rect area = m_shell->workArea(*output);
    // Over full-screen content the bar is away: where it would hang, at the
    // screen's horizontal centre.
    if (barCovered()) {
        const base::Rect screen = output->bounds;
        const int barHeight = bar ? bar->geometry().height() : area.y() - screen.y();
        return centred(screen, screen.y() + barHeight + kTopMargin);
    }
    const std::optional<MenuBarLevelItems::Item> anchored = item();
    if (!anchored)
        return centred(area, area.y() + kTopMargin);
    const base::Rect anchor = *m_items->levelAnchor(*anchored);
    const base::Point origin = bar ? bar->geometry().topLeft() : base::Point();
    const double centre = origin.x() + anchor.x() + anchor.width() / 2.0;
    const int margin = int(panel::kPopupMargin);
    const int x = std::clamp(int(std::lround(centre - size.width() / 2.0)), area.x() + margin,
                             area.x() + area.width() - size.width() - margin);
    return base::Rect(base::Point(x, origin.y() + anchor.y() + anchor.height() + kTopMargin), size);
}

base::Rect Osd::geometry() const
{
    if (m_hung)
        return hungGeometry();
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return base::Rect(0, 0, kWidth, kHeight);
    const base::Rect area = m_shell->workArea(*output);
    return base::Rect(int(std::lround(area.x() + (area.width() - kWidth) / 2.0)),
                      area.y() + kTopMargin, kWidth, kHeight);
}

void Osd::place()
{
    m_window->setGeometry(geometry());
}

// Beside separate modules it is one piece of glass on its content's own
// swell and rise, without the frost the Control Center has behind its own.
void Osd::applyModuleGlass()
{
    const std::optional<PresenceStyle> &style = shellStyle().osd.presence;
    const GlassPresence presence = style ? m_presence->state() : GlassPresence {};
    m_window->surface()->setShadowOpacity(float(presence.shadowOpacity()));
    const ui::PointF start = m_module->mapToWindow({0, 0});
    const ui::PointF end = m_module->mapToWindow({m_module->geometry().width, m_module->geometry().height});
    render::BackdropItem module;
    module.rect = base::RectF(start.x, start.y, end.x - start.x, end.y - start.y);
    const double radius = std::min(componentRadius(ShellComponent::Osd, panel::moduleRadius()),
                                   m_module->geometry().height / 2);
    module.radius = m_module->geometry().height > 0 ? radius * module.rect.height() / m_module->geometry().height
                                                    : radius;
    const bool dark = panel::controlCenterDark();
    const render::GlassParams glass = componentGlass(ShellComponent::Osd, panel::moduleGlass(), dark);
    render::GlassParams backdrop = glass;
    backdrop.auraSpread = 0;
    m_window->setBackgroundBlurItems({presentItem(module, glass, style.value_or(PresenceStyle {}), presence)},
                                     presentBackdrop(backdrop, presence));
}

void Osd::applyGlass()
{
    if (m_separate) {
        applyModuleGlass();
        return;
    }
    const base::Size size = this->size();
    // Hung from the bar it is a module of the Control Center's on its own:
    // the modules' glass and corner, under what the look gives the OSD.
    const bool dark = m_hung ? panel::controlCenterDark() : ui::Theme::current().darkMode;
    const render::GlassParams builtIn =
            m_hung ? panel::moduleGlass()
                   : dark ? popupGlass(0.10, 0.10, 0.11, 0.75) : popupGlass(0.90, 0.90, 0.92, 0.72);
    render::GlassParams glass = componentGlass(ShellComponent::Osd, builtIn, dark);
    const double radius = m_hung ? std::min(componentRadius(ShellComponent::Osd, panel::moduleRadius()),
                                            size.height() / 2.0)
                                 : componentRadius(ShellComponent::Osd, kRadius);
    const std::optional<PresenceStyle> &presence = shellStyle().osd.presence;
    const GlassPresence state = presence ? m_presence->state() : GlassPresence {};
    if (presence)
        glass = presentSurface(glass, radius, *presence, state);
    m_window->surface()->setShadowOpacity(float(state.shadowOpacity()));
    m_window->setBackgroundBlur(base::Rect(base::Point(), size), int(std::lround(radius)), glass);
}

void Osd::applyPresence()
{
    const std::optional<PresenceStyle> &style = shellStyle().osd.presence;
    const GlassPresence presence = style ? m_presence->state() : GlassPresence {};
    // On a layer of its own while it comes and goes, so a step repaints
    // nothing of it.
    m_content->setLayered(!presence.isWhole());
    m_content->setOpacity(presence.contentOpacity());
    m_content->setTransform(style ? presence.contentTransform(*style) : ui::Transform {});
    applyGlass();
}

void Osd::applyKnobGlass()
{
    std::vector<render::BackdropItem> items = LevelSlider::knobGlass(m_content);
    if (items == m_knobItems)
        return;
    m_knobItems = std::move(items);
    m_window->setContentGlass(m_knobItems, LevelSlider::knobGlassParams());
}

void Osd::light()
{
    if (m_items && m_hung)
        m_items->showLevel(item());
}

void Osd::setBarItems(MenuBarLevelItems *items)
{
    if (items == m_items)
        return;
    // A null bar is going: nothing of it is lit any more, nor called.
    if (!items) {
        m_items = nullptr;
        if (m_hung)
            cut();
        return;
    }
    if (m_items && m_hung && isShown())
        m_items->showLevel(std::nullopt);
    m_items = items;
    if (m_hung && isShown())
        present(m_kind);
}

void Osd::dismiss()
{
    if (m_hung && isShown())
        hide();
}

void Osd::holdOpen()
{
    if (!m_hung || m_kind == Kind::KeyboardLayout)
        return;
    if (m_module->isHovered() || m_slider->isPressed())
        m_hideTimer.stop();
    else if (isShown() && !isClosing())
        m_hideTimer.start();
}

void Osd::cut()
{
    if (m_items && m_hung)
        m_items->showLevel(std::nullopt);
    // Hidden first, so letting go of the slider does not hold it open again.
    m_window->hide();
    m_slider->cancelPress();
    m_hideTimer.stop();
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
    case Kind::KeyboardLayout:
        return;
    }
    settle();
    update();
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
    case Kind::KeyboardLayout:
        break;
    }
    return 0;
}

void Osd::present(Kind kind)
{
    // Hung from the bar, the keys move an open panel's own controls instead.
    if (const std::optional<MenuBarLevelItems::Level> level = levelOf(kind);
        m_hung && level && m_items && m_items->showsLevelControls(*level)) {
        dismiss();
        return;
    }
    const bool wasLayout = m_kind == Kind::KeyboardLayout;
    m_kind = kind;
    if (wasLayout != (kind == Kind::KeyboardLayout)) {
        m_slider->cancelPress();
        configure();
        applyKnobGlass();
    }
    update();
    place();
    light();
    const std::optional<PresenceStyle> &presence = shellStyle().osd.presence;
    // In from none, or from wherever a going left it.
    if (!presence)
        m_presence->setWhole();
    else if (!isShown())
        m_presence->setNone();
    applyPresence();
    if (m_hung)
        m_window->setAcceptsInput(kind != Kind::KeyboardLayout);
    m_window->show();
    if (presence)
        m_presence->show(m_window->window(), presence->open);
    m_hideTimer.start();
    holdOpen();
}

void Osd::hide()
{
    m_hideTimer.stop();
    if (m_hung) {
        if (m_items)
            m_items->showLevel(std::nullopt);
        m_slider->cancelPress();
    }
    const std::optional<PresenceStyle> &presence = shellStyle().osd.presence;
    if (!presence || !isShown()) {
        m_window->hide();
        return;
    }
    // The window stays until its glass has gone, taking no input meanwhile.
    if (m_hung)
        m_window->setAcceptsInput(false);
    m_presence->hide(m_window->window(), presence->close, [this] { m_window->hide(); });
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
    case Kind::KeyboardLayout:
        return 0;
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
    case Kind::KeyboardLayout:
        return {};
    case Kind::Brightness:
        return shellDataFile("brightness.svg");
    case Kind::KeyboardBrightness:
        return shellDataFile("keyboard-brightness.svg");
    case Kind::Microphone:
        return shellDataFile(microphoneMuted() ? "microphone-muted.svg" : "microphone.svg");
    case Kind::Volume:
        break;
    }
    const double percent = volume() / kNormalVolume * 100;
    if (muted() || percent <= 0)
        return shellDataFile("audio-volume-muted-symbolic.svg");
    if (percent <= 25)
        return shellDataFile("audio-volume-low-symbolic.svg");
    if (percent <= 75)
        return shellDataFile("audio-volume-medium-symbolic.svg");
    return shellDataFile("audio-volume-high-symbolic.svg");
}

std::string Osd::moduleTitle() const
{
    switch (m_kind) {
    case Kind::KeyboardLayout:
        return {};
    case Kind::Microphone:
        return tr("Microphone");
    case Kind::Brightness:
        // TRANSLATORS: the title of the screen brightness slider.
        return tr("Display");
    case Kind::KeyboardBrightness:
        return tr("Keyboard Brightness");
    case Kind::Volume:
        break;
    }
    // Beside separate modules the volume is named after its output.
    const std::string output = m_separate ? m_levels->sinkName() : std::string();
    return output.empty() ? tr("Sound") : output;
}

// The Control Center's own artwork where it has the level's, which a look's
// pack may bring.
std::string Osd::moduleIcon() const
{
    switch (m_kind) {
    case Kind::KeyboardLayout:
        return {};
    case Kind::Brightness:
        return panel::artwork("brightness", false);
    case Kind::Microphone:
        return microphoneMuted() ? iconFile() : panel::artwork("microphone", false);
    case Kind::KeyboardBrightness:
        return iconFile();
    case Kind::Volume:
        break;
    }
    return panel::artwork(volumeIconName(m_levels->hasSink() && !muted(), volume() / kNormalVolume), false);
}

// The level's low and high at the line's ends, in the Control Center's own
// artwork where it has the level's.
void Osd::updateLineIcons()
{
    const bool white = panel::dark(m_module);
    switch (m_kind) {
    case Kind::KeyboardLayout:
        return;
    case Kind::Volume:
        m_low->setFile(panel::artwork(muted() ? "audio-volume-muted-symbolic" : "audio-volume-low-symbolic", white));
        m_high->setFile(panel::artwork("audio-volume-high-symbolic", white));
        break;
    case Kind::Microphone:
        m_low->setFile(microphoneMuted() ? iconFile() : panel::artwork("microphone", white));
        m_high->setFile(panel::artwork("microphone", white));
        break;
    case Kind::Brightness:
        m_low->setFile(panel::artwork("brightness", white));
        m_high->setFile(panel::artwork("brightness", white));
        break;
    case Kind::KeyboardBrightness:
        m_low->setFile(iconFile());
        m_high->setFile(iconFile());
        break;
    }
}

void Osd::update()
{
    if (m_kind == Kind::KeyboardLayout) {
        m_layoutLabel->setColor(m_separate ? panel::moduleTextColor(m_module)
                                           : m_hung ? panel::ink(m_module) : std::nullopt);
        return;
    }
    if (m_hung) {
        m_title->setText(moduleTitle());
        m_slider->setIcon(moduleIcon());
        if (m_separate)
            updateLineIcons();
        // No key steps the microphone's level, and nothing here sets it.
        m_slider->setEnabled(m_kind != Kind::Microphone);
        m_slider->setGlides(isShown());
        m_slider->setValue(position());
        m_module->requestLayout();
        m_module->requestPaint();
        return;
    }
    // A held key glides; the first level after showing snaps.
    m_track->setAnimated(isShown());
    m_track->setPosition(position());
    m_track->setIcon(iconFile());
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
