// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/notification/notification_centre.h"

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "core/main_loop.h"
#include "shell/notification/notification_card.h"
#include "shell/notification/notification_controls.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "toolkit/compositor_colors.h"

using cutefish::i18n::tr;
using cutefish::i18n::trn;

namespace cutefish::shell {

static ui::Color cardColor()
{
    return ui::color(toolkit::CompositorColor::NotificationCentreCard);
}

static ui::Color cardInkColor()
{
    return ui::Theme::current().secondBackground;
}

static double smallSpacing()
{
    return ui::Theme::current().smallSpacing;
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

class NotificationCentre::Row::Content : public ui::View
{
public:
    explicit Content(Row *row)
        : m_row(row)
    {
    }

protected:
    void paint(ui::Painter &painter) override
    {
        const double width = geometry().width;
        const double frame = m_row->frameHeight();
        const ui::RoundedShape shape {kRadius, 0, ui::themeCorners()};
        for (int index = 0; index < 2; ++index) {
            const double opacity = m_row->peekOpacity(index);
            if (opacity <= 0)
                continue;
            const int level = index + 1;
            const double x = level * ui::Theme::current().largeSpacing;
            const ui::RectF strip {x, frame + index * kPeekStep, width - x * 2, kPeekStep};
            painter.save();
            painter.multiplyOpacity(opacity);
            painter.clip(strip);
            painter.drawRoundedRect({strip.x, strip.bottom() - frame, strip.width, frame}, shape, cardColor());
            painter.restore();
        }
    }

private:
    Row *m_row;
};

class CardFrame : public ui::View
{
public:
    CardFrame() { setClipsChildren(true); }

protected:
    void paint(ui::Painter &painter) override
    {
        painter.drawRoundedRect(localRect(), {NotificationCentre::kRadius, 0, ui::themeCorners()}, cardColor());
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
    m_card->setSurfaceColor(cardInkColor());
    for (auto &peek : m_peeks) {
        peek = std::make_unique<Tween>(window);
        peek->onChanged = [this] { m_content->requestPaint(); };
        peek->snap(0);
    }
    m_opacity.snap(1);
    m_scale.snap(1);

    m_y.onChanged = [this] { place(); };
    m_contentY.onChanged = [this] { placeContent(); };
    m_opacity.onChanged = [this] { placeContent(); };
    m_scale.onChanged = [this] { placeContent(); };
    m_frameHeight.onChanged = [this] { placeContent(); };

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

static constexpr double kCardWidth = NotificationCentre::kWidth - NotificationCentre::kInset * 2;

double NotificationCentre::Row::contentHeight() const
{
    return m_card->implicitHeight(kCardWidth) + peekCount() * kPeekStep;
}

double NotificationCentre::Row::targetHeight() const
{
    return isOccupying() ? contentHeight() + smallSpacing() * 1.5 : 0;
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
        m_peeks[index]->setTarget(index < peekCount() ? 1 - level * 0.3 : 0, animated);
    }
    m_frameHeight.setTarget(m_card->implicitHeight(kCardWidth), animated);
    m_card->setConfirmClose(isStacked());
    m_card->setMoreText(isStacked() ? moreText(stackCount) : "");
    setEnabled(shown);
    place();
}

void NotificationCentre::Row::startGoneTimer()
{
    m_goneTimer.start();
}

void NotificationCentre::Row::disarmUnless(ui::PointF windowPoint)
{
    m_card->disarmUnless(windowPoint);
}

void NotificationCentre::Row::place()
{
    setGeometry({0, pixelAligned(m_y), double(kWidth), targetHeight()});
    placeContent();
}

void NotificationCentre::Row::placeContent()
{
    const double width = kCardWidth;
    const double height = m_card->implicitHeight(width) + peekCount() * kPeekStep;
    m_content->setGeometry({kInset, pixelAligned(m_contentY), width, height});
    m_content->setOpacity(m_opacity.value());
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
    m_content->requestPaint();
}

NotificationCentre::GroupHeader::GroupHeader(NotificationCentre *centre, ui::Window *window, std::string groupKey)
    : m_centre(centre)
    , m_groupKey(std::move(groupKey))
    , m_y(window)
    , m_opacity(window)
{
    m_label = addChild<ui::Label>();
    m_label->setWeight(600);
    m_showLess = addChild<PillButton>(tr("Show Less"));
    m_showLess->onClicked = [this] { m_centre->setExpanded(m_groupKey, false); };
    m_clear = addChild<ClearButton>(window, ClearButton::Kind::Clear);
    m_clear->onClicked = [this] { m_centre->dismissGroup(m_groupKey); };
    m_clear->onWidthChanged = [this] { requestLayout(); };

    m_opacity.snap(0);
    m_y.onChanged = [this] { place(); };
    m_opacity.onChanged = [this] { place(); };
    setVisible(false);
    setEnabled(false);
}

NotificationCentre::GroupHeader::~GroupHeader() = default;

void NotificationCentre::GroupHeader::setAppName(const std::string &name)
{
    m_label->setText(name);
}

void NotificationCentre::GroupHeader::retranslate()
{
    m_showLess->setText(tr("Show Less"));
    requestLayout();
}

double NotificationCentre::GroupHeader::targetHeight() const
{
    return kGroupHeaderHeight + smallSpacing() * 1.5;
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

void NotificationCentre::GroupHeader::disarmUnless(ui::PointF windowPoint)
{
    m_clear->disarmUnless(windowPoint);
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
}

void NotificationCentre::GroupHeader::layout()
{
    const double width = geometry().width;
    const double spacing = smallSpacing();
    const double clearWidth = m_clear->currentWidth();
    const double clearX = width - kInset - clearWidth;
    m_clear->setGeometry({clearX, 0, clearWidth, m_clear->buttonHeight()});
    const double pillWidth = m_showLess->preferredWidth();
    const double pillX = clearX - spacing - pillWidth;
    m_showLess->setGeometry({pillX, 0, pillWidth, 26});
    const double left = kInset + spacing;
    const ui::SizeF size = m_label->sizeHint();
    m_label->setGeometry({left, (kGroupHeaderHeight - size.height) / 2, std::max(0.0, pillX - spacing - left),
                          size.height});
}

} // namespace cutefish::shell
