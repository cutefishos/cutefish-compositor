// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/notification/notification_centre.h"

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "core/main_loop.h"
#include "shell/shell.h"
#include "shell/common/app_launcher.h"
#include "shell/notification/notification_card.h"
#include "shell/notification/notification_controls.h"
#include "toolkit/compositor_colors.h"
#include "ui/painter.h"
#include "ui/theme.h"

using cutefish::i18n::tr;
using cutefish::i18n::trn;

namespace cutefish::shell {

static ui::Color cardInkColor()
{
    return ui::color(toolkit::CompositorColor::NotificationBannerSurface);
}

// Whole device pixels while gliding, so text draws from its cached coverage.
static double pixelAligned(const Tween &tween)
{
    if (!tween.isTicking() || !tween.window())
        return tween.value();
    const double scale = tween.window()->scale();
    return std::round(tween.value() * scale) / scale;
}

static std::string moreText(int count)
{
    return trn("{n} more notification", "{n} more notifications", count);
}

static base::RectF viewWindowRect(const ui::View *view)
{
    const ui::RectF local = view->localRect();
    const ui::PointF origin = view->mapToWindow({0, 0});
    return base::RectF(origin.x, origin.y, local.width, local.height);
}

class NotificationCentre::Row::Content : public ui::View
{
public:
    explicit Content(Row *row)
        : m_row(row)
    {
    }

    ui::RectF visualRect() const override { return floatingGlassVisualRect(localRect(), 1.0); }

protected:
    void paint(ui::Painter &painter) override
    {
        const double width = geometry().width;
        const double frame = m_row->frameHeight();
        if (width <= 0 || frame <= 0)
            return;
        const bool dark = ui::Theme::current().darkMode;

        // Stacked peek cards behind the lead card, back to front.
        for (int index = 1; index >= 0; --index) {
            const double opacity = m_row->peekOpacity(index);
            if (opacity <= 0.001)
                continue;
            const int level = index + 1;
            const double inset = level * 10.0;
            const double peekBottom = frame + level * kPeekStep;
            const double peekHeight = std::min(frame, 48.0);
            const double peekRadius = std::max(8.0, kRadius - level * 2.0);
            const ui::RectF peekRect {inset, peekBottom - peekHeight, std::max(0.0, width - inset * 2), peekHeight};
            const ui::RectF stripClip {-24.0, frame - 1.0, width + 48.0, peekBottom - frame + 32.0};
            painter.save();
            painter.multiplyOpacity(opacity);
            painter.clip(stripClip);
            // Faint: the shadows of the whole stack add up below it.
            paintFloatingGlassChrome(painter, peekRect, peekRadius, ui::themeCorners(), 0.75, 0.3);
            // Dark glass is dark enough: the cards lie on top of each other, so
            // shades of them would add up to a bar darker than the lead card.
            if (!dark) {
                painter.fillRoundedRect(peekRect, peekRadius, rgba(0, 0, 0, 0.035 * level),
                                        ui::themeCorners());
            }
            painter.restore();
        }

        const ui::RectF cardRect {0, 0, width, frame};
        paintFloatingGlassChrome(painter, cardRect, kRadius, ui::themeCorners(), 1.0);
        if (m_row->card()->isHoveredWithClose() && !m_row->dismissing) {
            painter.fillRoundedRect(cardRect, kRadius,
                                    dark ? rgba(1, 1, 1, 0.04) : rgba(1, 1, 1, 0.14),
                                    ui::themeCorners());
        }
    }

private:
    Row *m_row;
};

class CardFrame : public ui::View
{
public:
    CardFrame()
    {
        setClipsChildren(true);
        setChildClipRadius(NotificationCentre::kRadius);
    }
};

NotificationCentre::Row::Row(NotificationCentre *centre, ui::Window *window)
    : m_centre(centre)
    , m_y(window)
    , m_contentY(window)
    , m_opacity(window)
    , m_scale(window)
    , m_frameHeight(window)
    , m_goneTimer(core::mainLoop())
{
    m_content = addChild<Content>(this);
    m_frame = m_content->addChild<CardFrame>();
    m_card = m_frame->addChild<NotificationCard>(window);
    m_card->onLinkClicked = [shell = centre->m_shell](const std::string &uri) { shell->launcher().openUri(uri); };
    m_card->setSurfaceColor(cardInkColor());
    m_card->setCloseHost(this, {kCardX, NotificationCard::kCloseOverhangY});
    for (auto &peek : m_peeks) {
        peek = std::make_unique<Tween>(window);
        peek->onChanged = [this] {
            m_content->requestPaint();
            m_centre->invalidateBackdrop();
        };
        peek->snap(0);
    }
    m_opacity.snap(1);
    m_scale.snap(1);

    m_y.onChanged = [this] { place(); };
    m_contentY.onChanged = [this] { placeContent(); };
    m_opacity.onChanged = [this] { placeContent(); };
    m_scale.onChanged = [this] { placeContent(); };
    m_frameHeight.onChanged = [this] {
        placeContent();
        m_content->requestPaint();
    };

    m_card->onClicked = [this] {
        if (isStacked())
            m_centre->setExpanded(m_groupKey, true);
        else
            m_centre->toggleDetail(this);
    };
    m_card->onCloseClicked = [this] {
        if (isStacked())
            m_centre->dismissGroup(m_groupKey);
        else
            m_centre->dismissRows([this](const Row &row) { return &row == this; });
    };
    m_card->onHoveredChanged = [this] { m_content->requestPaint(); };
    m_card->onCloseChanged = [this] { m_centre->invalidateBackdrop(); };
    // Deferred: the layout pass writes what the target height reads.
    m_card->onImplicitHeightChanged = [this] { m_centre->scheduleLayout(); };

    m_goneTimer.setSingleShot(true);
    m_goneTimer.setInterval(kDismissFade);
    m_goneTimer.onTimeout = [this] {
        gone = true;
        m_centre->relayout();
    };
}

NotificationCentre::Row::~Row() = default;

void NotificationCentre::Row::setNotification(const Notification &notification, const std::string &timeText)
{
    m_notification = notification;
    m_groupKey = notification.groupKey();
    Notification shown = notification;
    shown.actions.clear();
    shown.value = -1;
    m_card->setNotification(shown);
    m_card->setTimeText(timeText);
}

int NotificationCentre::Row::peekCount() const
{
    return isStacked() ? std::min(stackCount, 2) : 0;
}

double NotificationCentre::Row::contentHeight() const
{
    return m_card->implicitHeight(kCardWidth) + peekCount() * kPeekStep;
}

double NotificationCentre::Row::targetHeight() const
{
    return isOccupying() ? contentHeight() + kCardGap : 0;
}

void NotificationCentre::Row::setDetailed(bool detailed)
{
    m_card->setDetailed(detailed);
}

bool NotificationCentre::Row::isDetailed() const
{
    return m_card->isDetailed();
}

void NotificationCentre::Row::moveTo(double y, bool animate)
{
    m_y.setTarget(y, animate);
    place();
}

bool NotificationCentre::Row::isSeenWithin(double top, double bottom, double y) const
{
    const double height = contentHeight();
    const auto overlaps = [top, bottom, height](double at) { return at < bottom && at + height > top; };
    if (m_opacity.value() > 0 && overlaps(m_y.value() + m_contentY.value()))
        return true;
    return (isShown() || dismissing) && overlaps(y);
}

void NotificationCentre::Row::apply(bool animated)
{
    const bool shown = isShown();

    const std::chrono::milliseconds fade = dismissing ? kDismissFade : kMotionDuration;
    m_opacity.setDuration(fade);
    m_scale.setDuration(fade);
    m_contentY.setTarget(shown || dismissing ? 0 : -contentHeight(), animated);
    m_opacity.setTarget(shown ? 1 : 0, animated);
    m_scale.setTarget(shown ? 1 : dismissing ? 0.92 : 0.94, animated);
    m_bottomOrigin = !dismissing;

    for (int index = 0; index < 2; ++index) {
        const int level = index + 1;
        m_peeks[index]->setTarget(index < peekCount() ? 1.0 - level * 0.22 : 0.0, animated);
    }
    m_frameHeight.setTarget(m_card->implicitHeight(kCardWidth), animated);
    m_card->setConfirmClose(isStacked());
    m_card->setMoreText(isStacked() ? moreText(stackCount) : "");
    setEnabled(shown);
    m_content->requestPaint();
    place();
}

void NotificationCentre::Row::startGoneTimer()
{
    m_goneTimer.start();
}

bool NotificationCentre::Row::disarmUnless(ui::PointF windowPoint)
{
    const bool wasArmed = m_card->closeButton()->isArmed();
    m_card->disarmUnless(windowPoint);
    return wasArmed && !m_card->closeButton()->isArmed();
}

bool NotificationCentre::Row::containsWindowPoint(ui::PointF windowPoint) const
{
    if (!isShown() || m_opacity.value() <= 0.001)
        return false;
    const ui::PointF local = m_frame->mapFromWindow(windowPoint);
    const ui::RectF frame = m_frame->localRect();
    return ui::RectF {frame.x, frame.y, frame.width, frame.height + peekCount() * kPeekStep}.contains(local);
}

base::RectF NotificationCentre::Row::mappedRect(const ui::RectF &localInContent) const
{
    const ui::PointF topLeft = m_content->mapToWindow({localInContent.x, localInContent.y});
    const ui::PointF bottomRight = m_content->mapToWindow({localInContent.right(), localInContent.bottom()});
    return base::RectF(topLeft.x, topLeft.y, std::max(0.0, bottomRight.x - topLeft.x),
                       std::max(0.0, bottomRight.y - topLeft.y));
}

void NotificationCentre::Row::appendBackdrop(std::vector<render::BackdropItem> &items,
                                             const base::RectF &scrollClip) const
{
    const double opacity = m_opacity.value();
    const double frame = m_frameHeight.value();
    if (opacity <= 0.001 || frame <= 0)
        return;
    const double width = m_content->geometry().width;
    const double scale = m_scale.value();
    const base::RectF leadRect = mappedRect({0, 0, width, frame});
    if (leadRect.isEmpty())
        return;

    for (int index = 1; index >= 0; --index) {
        const double peekAlpha = opacity * peekOpacity(index);
        if (peekAlpha <= 0.001)
            continue;
        const int level = index + 1;
        const double inset = level * 10.0;
        const double peekBottom = frame + level * kPeekStep;
        const double peekHeight = std::min(frame, 48.0);
        const ui::RectF localPeek {inset, peekBottom - peekHeight, std::max(0.0, width - inset * 2), peekHeight};
        const base::RectF peekRect = mappedRect(localPeek);
        if (peekRect.isEmpty())
            continue;
        base::RectF clip = scrollClip;
        if (opacity < 0.999) {
            clip = clip.intersected(
                    base::RectF(scrollClip.x(), leadRect.bottom(), scrollClip.width(),
                                std::max(0.0, scrollClip.bottom() - leadRect.bottom())));
        }
        if (clip.isEmpty() || !peekRect.intersects(clip))
            continue;
        items.push_back({peekRect, std::max(8.0, kRadius - level * 2.0) * scale, float(peekAlpha), false, clip});
    }

    if (leadRect.intersects(scrollClip))
        items.push_back({leadRect, kRadius * scale, float(opacity), false, scrollClip});

    const ui::View *close = m_card->closeButton();
    if (close->isVisible()) {
        const base::RectF closeRect = viewWindowRect(close);
        if (!closeRect.isEmpty() && closeRect.intersects(scrollClip))
            items.push_back({closeRect, closeRect.height() / 2.0, float(opacity), true, scrollClip,
                             closeButtonGlass()});
    }
}

void NotificationCentre::Row::place()
{
    // Reaches up into the gap above, so the close button's overhang is inside
    // the row without overlapping the row before it.
    static_assert(kCardGap >= NotificationCard::kCloseOverhangY);
    setGeometry({0, pixelAligned(m_y) - NotificationCard::kCloseOverhangY, double(kWidth), targetHeight()});
    placeContent();
}

void NotificationCentre::Row::placeContent()
{
    const double width = kCardWidth;
    const double height = m_card->implicitHeight(width) + peekCount() * kPeekStep;
    const double contentY = NotificationCard::kCloseOverhangY + pixelAligned(m_contentY);
    m_content->setGeometry({kCardX, contentY, width, height});
    m_content->setOpacity(m_opacity.value());
    m_card->setCloseOrigin({kCardX, contentY});
    m_card->closeButton()->setOpacity(m_opacity.value());
    const double scale = m_scale.value();
    ui::Transform transform;
    if (scale != 1) {
        transform.scale = scale;
        if (m_bottomOrigin)
            transform.translation = {0, height / 2 * (1 - scale)};
    }
    m_content->setTransform(transform);
    m_frame->setGeometry({0, 0, width, m_frameHeight.value()});
    m_card->setGeometry({0, 0, width, m_card->implicitHeight(width)});
    m_centre->invalidateBackdrop();
}

NotificationCentre::GroupHeader::GroupHeader(NotificationCentre *centre, ui::Window *window, std::string groupKey)
    : m_centre(centre)
    , m_groupKey(std::move(groupKey))
    , m_y(window)
    , m_opacity(window)
{
    m_namePill = addChild<GlassPill>("");
    m_showLess = addChild<PillButton>(tr("Show Less"));
    m_showLess->setFloatingGlass(true);
    m_showLess->onClicked = [this] { m_centre->setExpanded(m_groupKey, false); };
    m_clear = addChild<ClearButton>(window, ClearButton::Kind::Clear);
    m_clear->setFloatingGlass(true);
    m_clear->onClicked = [this] { m_centre->dismissGroup(m_groupKey); };
    m_clear->onWidthChanged = [this] {
        requestLayout();
        m_centre->invalidateBackdrop();
    };

    m_opacity.snap(0);
    m_y.onChanged = [this] { place(); };
    m_opacity.onChanged = [this] { place(); };
    setVisible(false);
    setEnabled(false);
}

NotificationCentre::GroupHeader::~GroupHeader() = default;

void NotificationCentre::GroupHeader::setAppName(const std::string &name)
{
    m_namePill->setText(name);
    requestLayout();
}

void NotificationCentre::GroupHeader::retranslate()
{
    m_showLess->setText(tr("Show Less"));
    requestLayout();
}

double NotificationCentre::GroupHeader::targetHeight() const
{
    return kPillHeight + kCardGap;
}

void NotificationCentre::GroupHeader::setShown(bool shown)
{
    m_shown = shown;
    setEnabled(shown);
    m_opacity.setTarget(shown ? 1 : 0, m_centre->m_motion);
    place();
}

void NotificationCentre::GroupHeader::moveTo(double y, bool animate)
{
    m_y.setTarget(y, animate);
    place();
}

bool NotificationCentre::GroupHeader::disarmUnless(ui::PointF windowPoint)
{
    const bool wasArmed = m_clear->isArmed();
    m_clear->disarmUnless(windowPoint);
    return wasArmed && !m_clear->isArmed();
}

bool NotificationCentre::GroupHeader::containsWindowPoint(ui::PointF windowPoint) const
{
    if (!isVisible() || m_opacity.value() <= 0.001)
        return false;
    for (const ui::View *child : std::initializer_list<const ui::View *> {m_namePill, m_showLess, m_clear}) {
        if (child->localRect().contains(child->mapFromWindow(windowPoint)))
            return true;
    }
    return false;
}

void NotificationCentre::GroupHeader::appendBackdrop(std::vector<render::BackdropItem> &items,
                                                     const base::RectF &scrollClip) const
{
    const double opacity = m_opacity.value();
    if (!isVisible() || opacity <= 0.001)
        return;
    for (const ui::View *child : std::initializer_list<const ui::View *> {m_namePill, m_showLess, m_clear}) {
        const base::RectF rect = viewWindowRect(child);
        if (rect.isEmpty() || !rect.intersects(scrollClip))
            continue;
        items.push_back({rect, rect.height() / 2.0, float(opacity), true, scrollClip});
    }
}

void NotificationCentre::GroupHeader::place()
{
    setGeometry({0, pixelAligned(m_y), double(kWidth), targetHeight()});
    setOpacity(m_opacity.value());
    const bool visible = m_shown || m_opacity.value() > 0;
    if (visible != isVisible()) {
        setVisible(visible);
        if (!visible)
            m_clear->reset();
    }
    m_centre->invalidateBackdrop();
}

void NotificationCentre::GroupHeader::layout()
{
    const double spacing = 6.0;
    const double right = kCardX + kCardWidth;
    const double clearWidth = m_clear->currentWidth();
    const double clearX = right - clearWidth;
    m_clear->setGeometry({clearX, 0, clearWidth, m_clear->buttonHeight()});
    const double pillWidth = m_showLess->preferredWidth();
    const double pillX = clearX - spacing - pillWidth;
    m_showLess->setGeometry({pillX, 0, pillWidth, kPillHeight});
    const double maxNameWidth = std::max(0.0, pillX - spacing - kCardX);
    const double nameWidth = m_namePill->preferredWidth(maxNameWidth);
    m_namePill->setGeometry({kCardX, 0, nameWidth, kPillHeight});
}

} // namespace cutefish::shell
