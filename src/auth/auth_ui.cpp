// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "auth/auth_ui.h"
#include "core/main_loop.h"
#include "auth/auth_controller.h"
#include "auth/auth_status.h"
#include "auth/auth_view.h"
#include "auth/greetd_backend.h"
#include "auth/login_sessions.h"
#include "auth/pam_backend.h"
#include "base/locale.h"
#include "core/logging.h"
#include "input/xkb_tracker.h"
#include "scene/node.h"
#include "scene/wallpaper_picture.h"
#include "session/session_controller.h"
#include "shell/wallpaper/bar_backdrop.h"
#include "toolkit/toolkit_host.h"
#include "ui/application.h"
#include "ui/embedded_window.h"
#include "ui/theme.h"
#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

namespace cutefish::auth {
namespace {
class AuthNode final : public scene::Node
{
public:
    AuthNode(AuthUi *ui, const session::SecureContainer *secure)
        : Node("auth-panel")
        , m_ui(ui)
        , m_secure(secure)
    {
    }

    Content content() const override { return Content::Translucent; }

    void releaseRenderResources() override { m_ui->releaseRenderResources(); }

protected:
    void paint(render::Renderer &renderer, const base::Rect &geometry) const override
    {
        render::Texture *texture = m_ui->panelTexture(renderer);
        if (!texture)
            return;
        const session::CoverSample sample = m_secure->sample(renderer);
        if (sample.panelOpacity <= 0)
            return;
        const base::PointF center = base::RectF(geometry).center();
        base::AffineTransform transform;
        transform.translate(center.x(), center.y());
        transform.scale(sample.panelScale, sample.panelScale);
        transform.translate(-center.x(), -center.y());
        if (const base::RectF field = m_ui->fieldBounds(); !field.isEmpty()) {
            render::GlassParams fade;
            fade.opacity = sample.panelOpacity * m_ui->fieldOpacity();
            fade.ignoresOpaqueBackdrop = true;
            const base::RectF blurred =
                    transform.mapRect(field.translated(base::PointF(geometry.origin())));
            renderer.drawBackgroundBlur(blurred.toEnclosingRect(),
                                        base::roundToInt(blurred.height() / 2), geometry, fade);
        }
        // Mapped at rest, so its device-density texels land on device pixels.
        if (sample.panelScale == 1) {
            renderer.drawTextureMapped(texture, geometry, sample.panelOpacity, base::AffineTransform());
            return;
        }
        renderer.drawTextureTransformed(texture, geometry, transform, sample.panelOpacity);
    }

private:
    AuthUi *m_ui;
    const session::SecureContainer *m_secure;
};

class StatusNode final : public scene::Node
{
public:
    StatusNode(AuthUi *ui, const session::SecureContainer *secure)
        : Node("auth-status")
        , m_ui(ui)
        , m_secure(secure)
    {
    }

    Content content() const override { return Content::Translucent; }

    void releaseRenderResources() override { m_ui->releaseStatusRenderResources(); }

protected:
    void paint(render::Renderer &renderer, const base::Rect &geometry) const override
    {
        render::Texture *texture = m_ui->statusTexture(renderer);
        if (!texture)
            return;
        const float opacity = m_secure->sample(renderer).backdrop;
        if (opacity <= 0)
            return;
        renderer.drawTextureMapped(texture, geometry, opacity, base::AffineTransform());
    }

private:
    AuthUi *m_ui;
    const session::SecureContainer *m_secure;
};

input::CursorShape sessionCursor(ui::CursorShape shape)
{
    switch (shape) {
    case ui::CursorShape::Text:
        return input::CursorShape::Text;
    case ui::CursorShape::Pointer:
        return input::CursorShape::Pointer;
    default:
        return input::CursorShape::Default;
    }
}

// The panel reads keys before the KeyTranslator, so it gives Command the meaning clients get.
uint32_t toolkitModifiers(const input::XkbTracker *xkb, input::ShortcutConvention convention)
{
    uint32_t modifiers = ui::NoModifier;
    if (xkb->modifierActive(XKB_MOD_NAME_SHIFT))
        modifiers |= ui::ShiftModifier;
    if (xkb->modifierActive(XKB_MOD_NAME_CTRL))
        modifiers |= ui::ControlModifier;
    if (xkb->modifierActive(XKB_MOD_NAME_ALT))
        modifiers |= ui::AltModifier;
    if (xkb->modifierActive(XKB_MOD_NAME_LOGO))
        modifiers |= convention == input::ShortcutConvention::Command ? ui::ControlModifier
                                                                      : ui::SuperModifier;
    return modifiers;
}
} // namespace

AuthUi::AuthUi(session::SessionController *session, const input::XkbTracker *xkb,
               AuthBackend *backend)
    : m_session(session)
    , m_xkb(xkb)
    , m_injectedBackend(backend)
    , m_refresh(core::mainLoop())
    , m_repeatTimer(core::mainLoop())
{
    // Before the observer is added: adding it reports the state, which
    // schedules a refresh.
    m_refresh.setSingleShot(true);
    m_refresh.onTimeout = [this] { refresh(); };
    m_session->addObserver(this);
    m_session->setAuthInput(this);
    scheduleRefresh();
    m_repeatTimer.onTimeout = [this] {
        if (!m_session->isBlocked() || !m_window || !m_repeatFocus
            || m_window->focusView() != m_repeatFocus || !m_repeatFocus->isEnabled()
            || m_session->state() == session::SessionState::Unlocking) {
            m_repeatTimer.stop();
            return;
        }
        m_repeatTimer.start(m_keyRepeat.interval);
        sendKey(m_repeatCode, true, true);
    };
    // logind authenticates the sender and identifies this compositor's session.
    if (base::dbus::Connection *bus = base::dbus::Connection::system(core::mainLoop())) {
        const base::dbus::Proxy manager(bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                                        "org.freedesktop.login1.Manager");
        m_prepareForSleep = manager.onSignal("PrepareForSleep", [this](const base::dbus::Message &message) {
            bool sleeping = false;
            if (message.read(sleeping) && !sleeping && m_screen && m_session->isBlocked())
                m_screen->tick();
        });
        const std::optional<base::dbus::ObjectPath> path =
                manager.call("GetSessionByPID", uint32_t(getpid())).value<base::dbus::ObjectPath>();
        if (path) {
            const base::dbus::Proxy logindSession(bus, "org.freedesktop.login1", path->path,
                                                  "org.freedesktop.login1.Session");
            m_lockRequested = logindSession.onSignal(
                    "Lock", [this](const base::dbus::Message &) { m_session->requestLock(); });
        }
    }
}

AuthUi::~AuthUi()
{
    m_session->setAuthInput(nullptr);
    m_session->removeObserver(this);
    clear();
    m_judgement.cancel();
    m_wallpaperLoaded.reset();
    if (m_statusNode) {
        m_statusNode->parent()->removeChild(m_statusNode);
        m_statusNode = nullptr;
    }
    m_status = nullptr;
    m_statusPanel.reset();
    toolkit::destroyWindow(m_statusWindow);
}

void AuthUi::onSessionStateChanged(session::SessionState state)
{
    if (state == session::SessionState::Active || state == session::SessionState::Unlocking) {
        if (m_screen)
            m_screen->hideKeyboard();
        m_repeatTimer.stop();
        m_cursorShape = input::CursorShape::Default;
        cursorShapeChanged(m_cursorShape);
    }
    // A lock that cancelled an unlock needs a fresh authentication.
    if (state == session::SessionState::Active
        || (state == session::SessionState::Locking
            && m_state == session::SessionState::Unlocking)) {
        m_authenticated = false;
        m_resetPending = true;
    }
    m_state = state;
    // Authentication signals may still be on the stack when state changes.
    scheduleRefresh();
}

void AuthUi::onSessionOutputsChanged()
{
    if (m_screen)
        m_screen->cancelKey();
    scheduleRefresh();
}

void AuthUi::onSessionSleepingChanged(bool sleeping)
{
    if (sleeping && m_screen)
        m_screen->hideKeyboard();
    if (m_controller)
        m_controller->setSleeping(sleeping);
}

void AuthUi::scheduleRefresh()
{
    if (!m_refresh.isActive())
        m_refresh.start(std::chrono::nanoseconds(0));
}

void AuthUi::clear()
{
    m_repeatTimer.stop();
    m_repeatFocus = nullptr;
    m_started = false;
    if (m_node) {
        m_node->parent()->removeChild(m_node);
        m_node = nullptr;
    }
    m_screen = nullptr;
    m_panel.reset();
    toolkit::destroyWindow(m_window);
    m_controllerSubscriptions.clear();
    m_controller.reset();
    m_backend.reset();
    m_sized = false;
    m_pointerInside = false;
    m_viewCursor = input::CursorShape::Default;
    m_attempted = false;
    m_authenticated = false;
}

ui::View *AuthUi::focusView() const
{
    return m_window ? m_window->focusView() : nullptr;
}

void AuthUi::refresh()
{
    if (m_resetPending) {
        clear();
        m_resetPending = false;
    }
    if (m_authenticated && m_session->state() == session::SessionState::Locked)
        m_session->requestUnlock();
    if (m_session->state() == session::SessionState::Unlocking)
        return;
    auto *secure = m_session->secureContainer();
    if (!secure || secure->outputs().empty()) {
        if (m_node)
            m_node->setVisible(false);
        if (m_statusNode)
            m_statusNode->setVisible(false);
        return;
    }
    if (!m_attempted) {
        m_attempted = true;
        const bool login = m_session->state() == session::SessionState::Login;
        if (!m_injectedBackend) {
            if (login)
                m_backend = std::make_unique<GreetdBackend>();
            else
                m_backend = std::make_unique<PamBackend>();
        }
        m_controller = std::make_unique<AuthController>(
                login ? AuthController::Login : AuthController::Lock,
                m_injectedBackend ? m_injectedBackend : m_backend.get());
        m_controller->setPasswordRequired(m_passwordRequired);
        m_controller->setSleeping(m_session->isSleeping());
        m_controller->prepare();
        m_controllerSubscriptions.push_back(
                m_controller->stateChanged.connect([this] { m_repeatTimer.stop(); }));
        toolkit::application();
        if (login) {
            if (!m_greeterLanguage)
                m_greeterLanguage = currentLanguageEnvironment();
            if (!m_greeterKeyboardLayout)
                m_greeterKeyboardLayout = m_xkb ? m_xkb->layoutName() : std::string();
            const auto applyUser = [this, secure](bool crossfade) {
                if (m_controller->typesUserName() || m_controller->userName().empty())
                    return;
                const std::string user = m_controller->userName();
                secure->setSettingsFile(loginBackgroundFile(user), crossfade);
                const auto language = loginLanguageEnvironment(user);
                toolkit::application().setLanguageEnvironment(language ? *language : *m_greeterLanguage);
                if (m_keyboardLayoutApplier) {
                    const auto layout = loginKeyboardLayout(user);
                    const std::string target = layout ? *layout : *m_greeterKeyboardLayout;
                    if (!m_xkb || m_xkb->layoutName() != target) {
                        if (!m_keyboardLayoutApplier(target) && layout
                            && target != *m_greeterKeyboardLayout)
                            m_keyboardLayoutApplier(*m_greeterKeyboardLayout);
                    }
                }
            };
            applyUser(false);
            m_controllerSubscriptions.push_back(
                    m_controller->userChanged.connect([applyUser] { applyUser(true); }));
        }
        m_controllerSubscriptions.push_back(
                m_controller->authenticationSucceeded.connect([this, login] {
                    // greetd owns login handoff; the greeter stays covered until it exits.
                    if (!login && !m_resetPending) {
                        m_authenticated = true;
                        m_session->requestUnlock();
                    }
                }));
        m_window = std::make_unique<ui::EmbeddedWindow>();
        auto screen = std::make_unique<AuthScreen>(m_window.get(), m_controller.get());
        m_screen = screen.get();
        // Stay entirely within the secure window. No desktop seat events or
        // input-method messages are involved in editing either login field.
        m_screen->onScreenKey = [this](const ui::KeyEvent &event) {
            if (!m_session->isBlocked() || m_session->isSleeping() || m_resetPending
                || m_session->state() == session::SessionState::Unlocking
                || !m_node || !m_node->isEffectivelyVisible())
                return;
            m_controller->userActive();
            m_window->key(event, true);
            m_window->key(event, false);
        };
        m_window->setContentView(std::move(screen));
        if (login) {
            const auto updateClock = [this] {
                std::optional<bool> format;
                if (!m_controller->typesUserName() && !m_controller->userName().empty()) {
                    const auto path = loginBackgroundFile(m_controller->userName());
                    format = base::RegionalPreferences::read(path).twentyFourHour;
                }
                m_screen->setClockFormat(format);
            };
            updateClock();
            m_controllerSubscriptions.push_back(m_controller->userChanged.connect(updateClock));
        }
        m_screen->focusPassword();
        m_panel = std::make_unique<toolkit::PanelTexture>(m_window.get());
        m_window->onRenderRequested = [this] {
            m_dirty = true;
            if (m_session->isBlocked())
                scheduleRefresh();
        };
        m_window->onCursorShapeChanged = [this](ui::CursorShape shape) {
            m_viewCursor = sessionCursor(shape);
            if (m_session->isBlocked())
                updateCursor();
        };
        m_focused = false;
        m_node = secure->authContainer()->addChild(std::make_unique<AuthNode>(this, secure));
        // The panel stays first; the icons kept from the last lock come after it.
        secure->authContainer()->lower(m_node);
    }
    if (m_session->isBlocked() && !m_started) {
        m_started = true;
        m_controller->start();
    }
    // A focused field's blinking caret would wake the compositor for an unseen panel.
    if (m_focused != m_session->isBlocked()) {
        m_focused = m_session->isBlocked();
        m_window->setKeyboardFocus(m_focused);
        m_window->setActive(m_focused);
        m_screen->setKeyboardFocused(m_focused);
    }
    m_screen->setBlocked(m_session->isBlocked());
    const session::SecureOutput &target = panelOutput(secure->outputs());
    m_panelOutput = target.name;
    refreshStatus(target);
    const base::Rect output = target.bounds;
    const double scale = target.scale;
    const int width = m_screen->keyboardVisible() ? output.width() : std::min(480, output.width());
    const base::Size size(width, output.height());
    const base::Rect bounds(output.origin()
                                    + base::Point((output.width() - size.width()) / 2,
                                                  (output.height() - size.height()) / 2),
                            size);
    m_node->setGeometry(bounds);
    m_node->setVisible(!size.isEmpty());
    if (size.isEmpty())
        return;
    // Drawn at the output's density, so the image is not stretched and blurred.
    if (!(m_window->size() == ui::SizeF {double(size.width()), double(size.height())})
        || m_scale != scale || !m_sized) {
        m_scale = scale;
        m_window->setScale(scale);
        m_window->setSize({double(size.width()), double(size.height())});
        m_sized = true;
        m_dirty = true;
    }
    if (m_dirty) {
        // Only laid out ahead of the lock, which draws it in its first frame:
        // an image drawn now would hold memory nothing reads.
        if (m_session->isBlocked())
            m_node->notifyChanged();
        else
            m_window->updateLayout();
    }
    if (m_session->isBlocked())
        updateCursor();
}

const session::SecureOutput &
AuthUi::panelOutput(const std::vector<session::SecureOutput> &outputs) const
{
    const base::PointF pointer = m_pointerLocator ? m_pointerLocator() : m_pointerPosition;
    for (const session::SecureOutput &output : outputs) {
        // Both edges count as inside.
        const base::RectF bounds(output.bounds);
        if (pointer.x() >= bounds.x() && pointer.x() <= bounds.right() && pointer.y() >= bounds.y()
            && pointer.y() <= bounds.bottom())
            return output;
    }
    for (const session::SecureOutput &output : outputs) {
        if (output.primary)
            return output;
    }
    return outputs.front();
}

base::RectF AuthUi::fieldBounds() const
{
    if (!m_screen)
        return {};
    m_window->updateLayout();
    return m_screen->fieldBounds();
}

double AuthUi::fieldOpacity() const
{
    return m_screen ? m_screen->fieldOpacity() : 1;
}

ui::Bitmap AuthUi::renderImage()
{
    if (m_resetPending || !m_window || !m_node || !m_node->isVisible())
        return {};
    if (m_dirty || m_panel->image().isNull()) {
        m_dirty = false;
        if (m_panel->renderImage())
            ++m_imageGeneration;
    }
    return m_panel->image();
}

render::Texture *AuthUi::panelTexture(render::Renderer &renderer)
{
    if (m_resetPending || !m_window || !m_node || !m_node->isVisible())
        return nullptr;
    const bool dirty = m_dirty;
    m_dirty = false;
    return m_panel->texture(renderer, dirty);
}

void AuthUi::releaseRenderResources()
{
    if (m_panel)
        m_panel->releaseRenderResources();
}

void AuthUi::refreshStatus(const session::SecureOutput &target)
{
    auto *secure = m_session->secureContainer();
    if (!m_statusWindow) {
        toolkit::application();
        m_statusWindow = std::make_unique<ui::EmbeddedWindow>();
        m_statusWindow->setBackgroundColor(ui::Color {0, 0, 0, 0});
        auto status = std::make_unique<AuthStatus>(m_session->state() == session::SessionState::Login);
        m_status = status.get();
        m_statusWindow->setContentView(std::move(status));
        m_statusPanel = std::make_unique<toolkit::PanelTexture>(m_statusWindow.get());
        m_statusWindow->onRenderRequested = [this] {
            m_statusDirty = true;
            if (m_session->isBlocked())
                scheduleRefresh();
        };
        m_statusNode = secure->authContainer()->addChild(std::make_unique<StatusNode>(this, secure));
        // The loaded wallpaper's node may not be in place yet.
        m_wallpaperLoaded = secure->wallpaperLoaded.connect([this] { scheduleRefresh(); });
    }
    judgeBackdrop();

    const base::Rect output = target.bounds;
    const int width = std::min(int(std::ceil(m_status->preferredWidth())), output.width());
    const base::Size size(width, std::min(int(AuthStatus::kHeight), output.height()));
    m_statusNode->setGeometry(base::Rect(output.x() + output.width() - size.width(), output.y(), size.width(),
                                         size.height()));
    m_statusNode->setVisible(!size.isEmpty());
    if (size.isEmpty())
        return;
    if (!(m_statusWindow->size() == ui::SizeF {double(size.width()), double(size.height())})
        || m_statusScale != target.scale) {
        m_statusScale = target.scale;
        m_statusWindow->setScale(target.scale);
        m_statusWindow->setSize({double(size.width()), double(size.height())});
        m_statusDirty = true;
    }
    if (m_statusDirty) {
        if (m_session->isBlocked())
            m_statusNode->notifyChanged();
        else
            m_statusWindow->updateLayout();
    }
}

void AuthUi::judgeBackdrop()
{
    const auto *secure = m_session->secureContainer();
    const std::shared_ptr<scene::WallpaperPicture> picture = secure->wallpaperPicture(m_panelOutput);
    // Shared with the desktop, only the strip its bar is judged from is kept.
    const bool strip = picture != nullptr;
    const ui::Bitmap image = strip ? picture->barStrip() : secure->wallpaperImage(m_panelOutput);
    if (image.isNull()) {
        if (!m_judged)
            m_status->setLightContents(ui::Theme::current().darkMode);
        return;
    }
    if (m_panelOutput == m_judgedOutput && image.constBits() == m_judgedPixels)
        return;
    m_judgedOutput = m_panelOutput;
    m_judgedPixels = image.constBits();
    int outputHeight = 1;
    for (const session::SecureOutput &output : secure->outputs()) {
        if (output.name == m_panelOutput)
            outputHeight = std::max(1, output.bounds.height());
    }
    const int barHeight = int(std::lround(AuthStatus::kHeight * image.height() / outputHeight));
    m_judgement = base::ThreadPool::global().run(
            [image, barHeight, strip] {
                return shell::BarBackdrop::styleForSample(strip ? shell::BarBackdrop::sampleStrip(image)
                                                                : shell::BarBackdrop::sampleImage(image, barHeight));
            },
            [this](shell::BarBackdrop::Style style) {
                m_judged = true;
                m_status->setLightContents(style.useLightForeground);
            });
}

ui::Bitmap AuthUi::renderStatusImage()
{
    if (!m_statusWindow || !m_statusNode->isVisible())
        return {};
    if (m_statusDirty || m_statusPanel->image().isNull()) {
        m_statusDirty = false;
        m_statusPanel->renderImage();
    }
    return m_statusPanel->image();
}

render::Texture *AuthUi::statusTexture(render::Renderer &renderer)
{
    if (!m_statusWindow || !m_statusNode->isVisible())
        return nullptr;
    const bool dirty = m_statusDirty;
    m_statusDirty = false;
    return m_statusPanel->texture(renderer, dirty);
}

void AuthUi::releaseStatusRenderResources()
{
    if (m_statusPanel)
        m_statusPanel->releaseRenderResources();
}

bool AuthUi::onKey(input::Timestamp, uint32_t code, bool pressed)
{
    if (!pressed && code == m_repeatCode)
        m_repeatTimer.stop();
    if (!sendKey(code, pressed, false))
        return true;
    if (pressed) {
        m_screen->revealPassword();
        m_controller->userActive();
    }
    if (pressed && m_keyRepeat.enabled && m_xkb->keyRepeats(code) && !m_controller->busy()
        && !m_controller->succeeded()) {
        m_repeatCode = code;
        m_repeatFocus = m_window->focusView();
        m_repeatTimer.start(m_keyRepeat.delay);
    }
    return true;
}

bool AuthUi::sendKey(uint32_t code, bool pressed, bool repeat)
{
    if (!m_session->isBlocked() || m_resetPending || !m_window || !m_xkb
        || !m_node->isEffectivelyVisible())
        return false;
    ui::KeyEvent event;
    event.key = m_xkb->keysym(code);
    event.keycode = code;
    event.modifiers = toolkitModifiers(m_xkb, m_convention);
    event.repeat = repeat;
    const char32_t unicode = xkb_keysym_to_utf32(event.key);
    if (unicode >= 0x20 && unicode != 0x7f) {
        char text[8] = {};
        if (xkb_keysym_to_utf8(event.key, text, sizeof(text)) > 0)
            event.text = text;
    }
    m_window->key(event, pressed);
    return true;
}

void AuthUi::updateCursor()
{
    const input::CursorShape shape =
            m_window && m_node && m_node->isEffectivelyVisible() && m_pointerInside
            ? m_viewCursor
            : input::CursorShape::Default;
    if (shape != m_cursorShape) {
        m_cursorShape = shape;
        cursorShapeChanged(shape);
    }
}

bool AuthUi::onPointerMotion(input::Timestamp, const base::PointF &position)
{
    m_pointerPosition = position;
    const auto *secure = m_session->secureContainer();
    if (m_node && secure && !secure->outputs().empty()
        && panelOutput(secure->outputs()).name != m_panelOutput)
        scheduleRefresh();
    if (!m_resetPending && m_window && m_node->isEffectivelyVisible()) {
        const base::PointF local = position - base::PointF(m_node->absolutePosition());
        // Both edges count as inside.
        const base::Size size = m_node->geometry().size();
        m_pointerInside = local.x() >= 0 && local.y() >= 0 && local.x() <= size.width()
                && local.y() <= size.height();
        m_window->updateLayout();
        m_window->pointerMove({local.x(), local.y()});
        updateCursor();
        m_controller->userActive();
    }
    return true;
}

void AuthUi::onTouchCancel(input::Timestamp)
{
    if (m_screen)
        m_screen->cancelKey();
}

bool AuthUi::onPointerButton(input::Timestamp, const base::PointF &position, uint32_t button,
                             bool pressed)
{
    if (m_resetPending || !m_window || !m_node->isEffectivelyVisible())
        return true;
    if (pressed)
        m_controller->userActive();
    if (button != BTN_LEFT)
        return true;
    const base::PointF local = position - base::PointF(m_node->absolutePosition());
    m_window->updateLayout();
    m_window->pointerMove({local.x(), local.y()});
    m_window->pointerButton(ui::MouseButton::Left, pressed, m_xkb ? toolkitModifiers(m_xkb, m_convention) : 0);
    if (pressed && m_keyboardTrigger && m_keyboardTrigger() && !m_screen->keyboardVisible()) {
        const auto layout = m_xkb ? m_xkb->layoutName() : std::string();
        m_screen->showKeyboardAt({local.x(), local.y()}, layout,
                                 layout.empty() || layout == "us" ? m_alternateLayout : "us");
        if (m_screen->keyboardVisible())
            scheduleRefresh();
    }
    return true;
}
} // namespace cutefish::auth
