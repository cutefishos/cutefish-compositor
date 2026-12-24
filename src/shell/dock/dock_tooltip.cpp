// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_tooltip.h"

#include <algorithm>
#include <cmath>

#include "shell/dock/dock.h"
#include "shell/dock/dock_window.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "ui/bubble_shape.h"
#include "ui/embedded_window.h"
#include "ui/frame_client.h"
#include "ui/label.h"
#include "ui/theme.h"
#include "ui/window.h"

namespace cutefish::shell {

namespace {

constexpr double kTooltipTransitionMs = 170;

ui::RectF lerpTooltipRect(const ui::RectF &a, const ui::RectF &b, double t)
{
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
            std::max(1.0, a.width + (b.width - a.width) * t),
            std::max(1.0, a.height + (b.height - a.height) * t)};
}

double easeOutTooltip(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    const double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

} // namespace

class DockTooltip::Animator final : public ui::FrameClient
{
public:
    Animator(ui::Window *window, DockTooltip *owner)
        : ui::FrameClient(window)
        , m_owner(owner)
    {
    }

    void begin()
    {
        m_startNs = 0;
        startTicking();
    }

    void stop() { stopTicking(); }

protected:
    void tick(uint64_t frameTimeNs) override
    {
        if (m_startNs == 0)
            m_startNs = frameTimeNs;
        const double elapsedMs = double(frameTimeNs - m_startNs) / 1e6;
        const double t = std::clamp(elapsedMs / kTooltipTransitionMs, 0.0, 1.0);
        const double e = easeOutTooltip(t);
        const ui::RectF bounds = lerpTooltipRect(m_owner->m_fromBounds, m_owner->m_targetBounds, e);
        const double opacity = m_owner->m_fromPreview
                ? easeOutTooltip(std::clamp((t - 0.25) / 0.75, 0.0, 1.0))
                : 1.0;
        m_owner->applyBounds(bounds, opacity);
        if (t >= 1.0)
            stopTicking();
    }

private:
    DockTooltip *m_owner;
    uint64_t m_startNs = 0;
};

DockTooltip::DockTooltip(DockWindow *dock, Shell *shell)
    : m_dock(dock)
    , m_shell(shell)
    , m_preview(dock, shell, this)
{
}

DockTooltip::~DockTooltip()
{
    m_animator.reset();
    m_preview.hide();
    m_window.reset();
}

bool DockTooltip::isShown() const
{
    return m_window && !m_window->isHidden();
}

bool DockTooltip::isAnimating() const
{
    return m_animator && m_animator->isTicking();
}

std::optional<ui::RectF> DockTooltip::currentBounds() const
{
    if (!isShown() || m_currentBounds.width <= 0 || m_currentBounds.height <= 0)
        return std::nullopt;
    return m_currentBounds;
}

void DockTooltip::hide()
{
    if (m_animator)
        m_animator->stop();
    m_currentBounds = {};
    if (m_window)
        m_window->hide();
}

void DockTooltip::show(const std::string &text, const base::PointF &target, double farSide,
                       const ui::PointF &offset)
{
    place(text, target, farSide, offset, m_dock->dock().settings().direction() != DockSettings::Bottom, true);
}

void DockTooltip::showAbove(const std::string &text, const base::PointF &top)
{
    place(text, top, top.y(), {}, false, false);
}

void DockTooltip::place(const std::string &text, const base::PointF &target, double farSide,
                        const ui::PointF &offset, bool across, bool contained)
{
    const std::string previousText = m_text;
    const bool wasShown = isShown();
    m_text = text;
    if (text.empty()) {
        hide();
        return;
    }
    const DockSettings::Direction direction = m_dock->dock().settings().direction();
    const ui::Theme &theme = ui::Theme::current();
    ui::BubbleShape bubble;
    bubble.radius = componentRadius(ShellComponent::DockTooltip, theme.mediumRadius);
    bubble.continuousCorners = true;
    bubble.arrowEdge = across ? ui::BubbleShape::Edge::None : ui::BubbleShape::Edge::Bottom;

    if (!m_measure) {
        m_measure = m_dock->window()->window()->contentView()->addChild<ui::Label>();
        m_measure->setElide(ui::Label::Elide::None);
        m_measure->setVisible(false);
    }
    m_measure->setText(text);
    const ui::SizeF textSize = m_measure->sizeHint();
    const double width = std::ceil(std::max(textSize.width + theme.largeSpacing * 1.5,
                                            across ? 0 : bubble.minimumEdgeLength()));
    const double height = std::ceil(textSize.height + theme.largeSpacing + (across ? 0 : bubble.arrowLength));

    const base::Rect window = m_dock->window()->geometry();
    const Shell::Output *output = m_dock->targetOutput();
    base::Rect available = output ? m_shell->workArea(*output) : base::Rect();
    available.translate(-window.x(), -window.y());
    const double gap = theme.smallSpacing + (across ? bubble.arrowLength : 0);
    const auto within = [contained](double position, double size, double start, double length) {
        if (!contained)
            return std::round(position - size / 2);
        return std::round(std::max(start, std::min(position - size / 2, start + length - size)));
    };
    double x = 0;
    double y = 0;
    if (across) {
        x = direction == DockSettings::Left ? farSide + gap : farSide - gap - width;
        y = within(target.y(), height, available.y(), available.height());
    } else {
        x = within(target.x(), width, available.x(), available.width());
        y = farSide - gap - height;
    }
    x += offset.x;
    y += offset.y;

    const ui::RectF targetBounds {x, y, width, height};
    m_radius = bubble.radius;
    m_across = across;
    m_bubbleTarget = {target.x() + offset.x, target.y() + offset.y};
    m_textSize = textSize;
    m_arrowLength = across ? 0.0 : bubble.arrowLength;

    m_fromPreview = false;
    bool animate = false;
    if (const std::optional<ui::RectF> previewBounds = m_preview.currentBounds()) {
        m_fromBounds = *previewBounds;
        m_fromPreview = true;
        animate = true;
        m_preview.hide();
    } else {
        m_fromBounds = targetBounds;
    }
    (void)previousText;
    (void)wasShown;
    m_targetBounds = targetBounds;

    ui::PopupPlacement placement;
    placement.anchorRect = {std::round(m_fromBounds.x), std::round(m_fromBounds.y), 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    if (!m_window) {
        m_window = ui::Window::createPopup(m_dock->window()->window(), placement, false);
        auto content = std::make_unique<ui::View>();
        m_label = content->addChild<ui::Label>();
        m_label->setElide(ui::Label::Elide::None);
        m_window->setContentView(std::move(content));
        m_animator = std::make_unique<Animator>(m_window.get(), this);
    }
    m_label->setText(text);
    m_window->resize({std::max(1.0, std::round(m_fromBounds.width)),
                      std::max(1.0, std::round(m_fromBounds.height))});
    m_window->setPopupPlacement(placement);
    m_window->show();
    applyBounds(m_fromBounds, m_fromPreview ? 0.0 : 1.0);
    if (animate && m_animator)
        m_animator->begin();
    else if (m_animator)
        m_animator->stop();
}

void DockTooltip::applyBounds(const ui::RectF &bounds, double contentOpacity)
{
    if (!m_window)
        return;
    m_currentBounds = bounds;
    const double width = std::max(1.0, std::round(bounds.width));
    const double height = std::max(1.0, std::round(bounds.height));
    ui::PopupPlacement placement;
    placement.anchorRect = {std::round(bounds.x), std::round(bounds.y), 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    m_window->resize({width, height});
    m_window->setPopupPlacement(placement);

    ui::BubbleShape bubble;
    bubble.radius = m_radius;
    bubble.continuousCorners = true;
    bubble.arrowEdge = m_across ? ui::BubbleShape::Edge::None : ui::BubbleShape::Edge::Bottom;
    bubble.width = width;
    bubble.height = height;
    bubble.arrowPosition = m_across ? m_bubbleTarget.y - bounds.y : m_bubbleTarget.x - bounds.x;
    const ui::RectF body = bubble.bodyRect();
    if (m_label) {
        m_label->setOpacity(std::clamp(contentOpacity, 0.0, 1.0));
        m_label->setGeometry({body.x + (body.width - m_textSize.width) / 2,
                              body.y + (body.height - m_textSize.height) / 2, m_textSize.width,
                              m_textSize.height});
    }

    ShellWindow *popup =
            m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_window.get()));
    if (!popup)
        return;
    const ui::Theme &theme = ui::Theme::current();
    const render::GlassParams glass =
            componentGlass(ShellComponent::DockTooltip,
                           theme.darkMode ? popupGlass(0.17, 0.17, 0.19, 0.6) : popupGlass(1, 1, 1, 0.6),
                           theme.darkMode);
    const base::Rect region(int(std::floor(body.x)), int(std::floor(body.y)), int(std::ceil(body.width)),
                            int(std::ceil(body.height)));
    const double radius = std::min(bubble.radius, std::min(body.width, body.height) / 2);
    popup->setBackgroundBlur(region, int(std::lround(radius)), glass, bubble.path());
}

} // namespace cutefish::shell
