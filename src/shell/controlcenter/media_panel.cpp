// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include "shell/controlcenter/media_panel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "base/i18n.h"
#include "base/url.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/tiles.h"
#include "ui/animation.h"
#include "ui/icon.h"
#include "ui/image_view.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace {
constexpr int kDemiBold = 600;
constexpr double kHorizontalPadding = status_panel::kHorizontalPadding;
constexpr double kCoverSize = 216;
constexpr double kBarHeight = 4;
constexpr double kButton = 40;
constexpr double kSpacing = 14;
constexpr double kSmall = 0.82;
constexpr double kElastic = 0.9;
constexpr std::chrono::milliseconds kGrowDuration {280};

std::string clockText(double seconds)
{
    // A player may report no length, or one that is not a number.
    const int total = std::isfinite(seconds) ? int(std::clamp(seconds, 0.0, 359999.0)) : 0;
    char text[24];
    if (total >= 3600)
        std::snprintf(text, sizeof text, "%d:%02d:%02d", total / 3600, total / 60 % 60, total % 60);
    else
        std::snprintf(text, sizeof text, "%02d:%02d", total / 60, total % 60);
    return text;
}
} // namespace

// The window's own outline round the cover: a hairline of ink, inside the
// edge, with the cover's corners.
class CoverFrame : public ui::View
{
protected:
    void paint(ui::Painter &painter) override
    {
        const ui::Rect device = painter.snappedRect({0, 0, geometry().width, geometry().height});
        const ui::Color ink = panel::dark() ? ui::Color{255, 255, 255, 36} : ui::Color{0, 0, 0, 31};
        painter.strokeDeviceRoundedRect(device, ui::Theme::current().mediumRadius * painter.scale(), ink,
                                        1.0 * painter.scale());
    }
};

// The track as a thin bar, filled to the place reached. A press or a drag
// shows the place under the pointer; the player is asked to move once, when
// the pointer is let go, not on every motion of a drag.
class PositionBar : public ui::View
{
public:
    void setFraction(double fraction)
    {
        fraction = std::isfinite(fraction) ? std::clamp(fraction, 0.0, 1.0) : 0.0;
        if (fraction == m_fraction)
            return;
        m_fraction = fraction;
        requestPaint();
    }

    // A player that cannot seek leaves the bar a plain gauge.
    void setSeekable(bool seekable)
    {
        if (seekable == m_seekable)
            return;
        m_seekable = seekable;
        if (!seekable)
            m_down = false;
        requestPaint();
    }

    // Held down: the place reached is the pointer's, not the player's.
    bool dragging() const { return m_down; }

    ui::SizeF sizeHint() const override { return {0, kBarHeight}; }
    bool acceptsPointer() const override { return m_seekable; }

    // The fraction under the pointer while it is pressed or dragged.
    std::function<void(double)> onPreview;
    // The fraction chosen, once, when the pointer is let go.
    std::function<void(double)> onSeek;

protected:
    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left || !m_seekable)
            return;
        m_down = true;
        preview(event);
    }

    void pointerMove(const ui::PointerEvent &event) override
    {
        if (m_down)
            preview(event);
    }

    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left || !m_down)
            return;
        m_down = false;
        if (geometry().width <= 0)
            return;
        const double fraction = preview(event);
        if (onSeek)
            onSeek(fraction);
    }

    void paint(ui::Painter &painter) override
    {
        const double y = (geometry().height - kBarHeight) / 2;
        const double width = geometry().width;
        painter.fillRoundedRect({0, y, width, kBarHeight}, kBarHeight / 2, panel::textColor(0.2));
        if (m_fraction > 0)
            painter.fillRoundedRect({0, y, std::max(kBarHeight, width * m_fraction), kBarHeight}, kBarHeight / 2,
                                    panel::textColor(m_seekable ? 0.85 : 0.5));
    }

private:
    // Shows the place under the pointer and returns it as a fraction.
    double preview(const ui::PointerEvent &event)
    {
        if (geometry().width <= 0)
            return m_fraction;
        const double fraction = std::clamp(event.position.x / geometry().width, 0.0, 1.0);
        setFraction(fraction);
        if (onPreview)
            onPreview(fraction);
        return fraction;
    }

    double m_fraction = 0;
    bool m_down = false;
    bool m_seekable = false;
};

MediaPanel::MediaPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Media Controls"), tr("Sound Settings"), "sound", services)
{
    m_cover = body()->addChild<SvgIcon>();
    m_art = body()->addChild<ui::ImageView>();
    m_art->setFillMode(ui::ImageView::FillMode::PreserveAspectCrop);
    m_art->setCornerRadius(ui::Theme::current().mediumRadius, ui::Corners::Continuous);
    m_art->setVisible(false);
    m_art->onStatusChanged = [this](ui::ImageView::Status status) {
        m_artReady = status == ui::ImageView::Status::Ready;
        m_art->setVisible(m_artReady);
        m_cover->setVisible(!m_artReady);
    };
    m_frame = body()->addChild<CoverFrame>();
    m_title = body()->addChild<ui::Label>();
    m_title->setElide(ui::Label::Elide::Right);
    m_title->setWeight(kDemiBold);
    m_artist = body()->addChild<ui::Label>();
    m_artist->setElide(ui::Label::Elide::Right);
    // Set here, not while laying out: the heights asked for below depend on
    // them, whatever script a title is in.
    m_artist->setFontSize(ui::Theme::current().smallFontSize());
    m_bar = body()->addChild<PositionBar>();
    // While dragging, the time shows where the pointer is; the player is
    // asked to move only when the pointer is let go.
    m_bar->onPreview = [this](double fraction) {
        const double length = this->services().media().length;
        if (length > 0)
            m_elapsed->setText(clockText(fraction * length));
    };
    m_bar->onSeek = [this](double fraction) {
        const double length = this->services().media().length;
        if (length > 0)
            this->services().mediaSeek(fraction * length);
    };
    m_elapsed = body()->addChild<ui::Label>();
    m_total = body()->addChild<ui::Label>();
    for (ui::Label *label : {m_elapsed, m_total})
        label->setFontSize(ui::Theme::current().smallFontSize());
    m_previous = body()->addChild<IconButton>();
    m_play = body()->addChild<IconButton>();
    m_next = body()->addChild<IconButton>();
    m_previous->onClicked = [this] { this->services().mediaPrevious(); };
    m_play->onClicked = [this] {
        if (m_state.playing)
            this->services().mediaPause();
        else
            this->services().mediaPlay();
    };
    m_next->onClicked = [this] { this->services().mediaNext(); };
    // After the children exist: this re-measures the panel, which calls
    // bodyHeight(), and that reads the title, artist and time labels.
    setFooterless(true);
    refresh();
}

MediaPanel::~MediaPanel() = default;

ui::View *MediaPanel::positionBar() const
{
    return m_bar;
}

void MediaPanel::retranslate()
{
    setTitles(tr("Media Controls"), tr("Sound Settings"));
    refresh();
}

void MediaPanel::opened()
{
    // The place reached moves on while the panel is open.
    if (!m_clock && window()) {
        m_clock = std::make_unique<ui::Animation>(window());
        m_clock->setDuration(std::chrono::milliseconds(500));
        m_clock->setLoops(-1);
        m_clock->onUpdate = [this](double) { tick(); };
    }
    if (m_clock)
        m_clock->start();
}

void MediaPanel::tick()
{
    if (!built())
        return;
    const MediaState state = services().media();
    m_state.position = state.position;
    m_state.length = state.length;
    m_total->setText(clockText(state.length));
    // The pointer holds the bar and the time while it drags.
    if (m_bar->dragging())
        return;
    const double fraction = state.length > 0 ? state.position / state.length : 0;
    m_bar->setFraction(fraction);
    m_elapsed->setText(clockText(state.position));
}

// A new track's cover fades in over 0.2 s.
void MediaPanel::fadeArt()
{
    if (!window())
        return;
    if (!m_fade) {
        m_fade = std::make_unique<ui::Animation>(window());
        m_fade->setDuration(std::chrono::milliseconds(200));
        m_fade->setEasing(ui::Animation::Easing::Linear);
        m_fade->onUpdate = [this](double t) {
            m_art->setOpacity(t);
            m_cover->setOpacity(t);
        };
    }
    m_fade->stop();
    m_fade->start();
}

void MediaPanel::animateCover(double target)
{
    if (target == m_coverTarget)
        return;
    m_coverTarget = target;
    if (!window()) {
        m_coverScale = target;
        return;
    }
    if (!m_grow) {
        m_grow = std::make_unique<ui::Animation>(window());
        m_grow->setDuration(kGrowDuration);
        m_grow->setEasing(ui::Animation::Easing::Linear);
        m_grow->onUpdate = [this](double t) {
            // A very slight overshoot, settling back.
            const double u = t - 1;
            const double back = 1 + (kElastic + 1) * u * u * u + kElastic * u * u;
            m_coverScale = m_coverFrom + (m_coverTarget - m_coverFrom) * back;
            requestLayout();
        };
    }
    m_grow->stop();
    m_coverFrom = m_coverScale;
    m_grow->start();
}

void MediaPanel::refresh()
{
    if (!built())
        return;
    const MediaState state = services().media();
    const bool white = panel::dark();
    m_state = state;
    m_cover->setFile(panel::artwork("media-cover", white));
    m_previous->setFile(panel::artwork("media-skip-backward-symbolic", white));
    m_play->setFile(panel::artwork(state.playing ? "media-playback-pause-symbolic"
                                                 : "media-playback-start-symbolic",
                                   white));
    m_next->setFile(panel::artwork("media-skip-forward-symbolic", white));
    const bool control = state.hasPlayer && state.canControl;
    m_previous->setEnabled(control && state.canGoPrevious);
    m_play->setEnabled(control && (state.playing ? state.canPause : state.canPlay));
    m_next->setEnabled(control && state.canGoNext);
    m_bar->setSeekable(control && state.canSeek && state.length > 0);
    for (IconButton *button : {m_previous, m_play, m_next}) {
        button->setSurfaceColor(panel::statusSurfaceColor());
        button->setOpacity(button->isEnabled() ? 1 : 0.35);
    }
    std::string title = tr("Not Playing");
    if (state.hasPlayer)
        title = !state.title.empty() ? state.title : state.identity;
    m_title->setText(std::move(title));
    m_artist->setText(state.hasPlayer ? state.artist : std::string());

    std::string path;
    if (state.hasPlayer && base::url::isLocalFile(state.artUrl))
        path = base::url::toLocalFile(state.artUrl).value_or(std::string());
    else if (state.hasPlayer && state.artUrl.starts_with("/"))
        path = state.artUrl;
    if (path != m_art->source()) {
        fadeArt();
        m_artReady = false;
        m_art->setVisible(false);
        m_cover->setVisible(true);
        m_art->setSource(path);
    }
    m_artist->setColor(panel::secondaryTextColor());
    m_title->setColor(panel::textColor());
    for (ui::Label *label : {m_elapsed, m_total})
        label->setColor(panel::secondaryTextColor());
    animateCover(state.playing ? 1.0 : kSmall);
    tick();
    contentChanged();
}

double MediaPanel::bodyHeight() const
{
    const ui::Theme &theme = ui::Theme::current();
    // Asked by the base class while the constructor is still running.
    if (!built())
        return kCoverSize;
    // The cover's full size; the cover shrinks inside it.
    return kCoverSize + kSpacing + m_title->sizeHint().height + m_artist->sizeHint().height + kSpacing
            + m_elapsed->sizeHint().height + kSpacing + kButton + theme.smallSpacing;
}

void MediaPanel::layoutBody(double top)
{
    if (!built())
        return;
    const double x = kHorizontalPadding;
    const double width = panelWidth() - 2 * kHorizontalPadding;
    double y = top;

    // Whole, even logical pixels, so that no edge falls between two device
    // pixels while it scales and a row of the picture is cut or comes back.
    const double size = std::round(kCoverSize * m_coverScale / 2) * 2;
    const ui::RectF art {std::round(x + (width - size) / 2), std::round(y + (kCoverSize - size) / 2), size, size};
    m_cover->setGeometry(art);
    m_art->setGeometry(art);
    m_frame->setGeometry(art);
    // No sourceSize: always decode the full-resolution art.
    y += kCoverSize + kSpacing;

    const double titleHeight = m_title->sizeHint().height;
    const double artistHeight = m_artist->sizeHint().height;
    m_title->setGeometry({x, y, width, titleHeight});
    m_artist->setGeometry({x, y + titleHeight, width, artistHeight});
    y += titleHeight + artistHeight + kSpacing;

    // The bar between the two times.
    const double timeHeight = m_elapsed->sizeHint().height;
    const double elapsedWidth = m_elapsed->sizeHint().width;
    const double totalWidth = m_total->sizeHint().width;
    m_elapsed->setGeometry({x, y, elapsedWidth, timeHeight});
    m_total->setGeometry({x + width - totalWidth, y, totalWidth, timeHeight});
    const double barX = x + elapsedWidth + 8;
    m_bar->setGeometry({barX, y, std::max(0.0, x + width - totalWidth - 8 - barX), timeHeight});
    y += timeHeight + kSpacing;

    const double buttons = 3 * kButton + 2 * 28;
    double bx = x + (width - buttons) / 2;
    for (IconButton *button : {m_previous, m_play, m_next}) {
        button->setGeometry({bx, y, kButton, kButton});
        bx += kButton + 28;
    }
}

} // namespace cutefish::shell
