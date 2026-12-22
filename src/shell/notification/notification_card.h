// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_NOTIFICATION_NOTIFICATION_CARD_H_
#define CUTEFISH_SHELL_NOTIFICATION_NOTIFICATION_CARD_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "shell/notification/notification.h"
#include "ui/label.h"
#include "ui/view.h"

namespace cutefish::ui {
class ImageView;
class ThemeIcon;
} // namespace cutefish::ui

namespace cutefish::shell {

class ClearButton;
class Tween;

class NotificationCard : public ui::View
{
public:
    static constexpr double kPaddingH = 14;
    static constexpr double kPaddingV = 12;
    static constexpr double kIconSize = 38;
    static constexpr double kIconGap = 11;
    static constexpr double kThumbnailSize = 40;
    static constexpr double kActionHeight = 30;
    static constexpr double kActionSpacing = 8;
    // How far the close button sticks out past the card's left and top edges.
    static constexpr double kCloseOverhangX = 9;
    static constexpr double kCloseOverhangY = 4;
    static constexpr int kMaxActions = 3;

    explicit NotificationCard(ui::Window *window);
    ~NotificationCard() override;

    void setNotification(const Notification &notification);
    const Notification &notification() const { return m_notification; }
    // Empty shows none.
    void setTimeText(const std::string &text);
    void setMoreText(const std::string &text);
    void setDetailed(bool detailed);
    bool isDetailed() const { return m_detailed; }
    void setConfirmClose(bool confirm);
    void setSurfaceColor(ui::Color color);

    // Button fill for rest (0), hover (1) and press (2).
    ui::Color controlTint(int state) const;
    void disarmUnless(ui::PointF windowPoint);
    ClearButton *closeButton() const { return m_close; }
    // The close button is not a child, so the card's own hover ends over it.
    bool isHoveredWithClose() const;
    // Moves the close button into host, which must reach past the card's corner
    // so the part outside the card still receives the pointer. origin is the
    // card's top-left in the host's coordinates.
    void setCloseHost(ui::View *host, ui::PointF origin);
    void setCloseOrigin(ui::PointF origin);
    // In the card's coordinates.
    std::vector<ui::RectF> actionRects() const;

    double implicitHeight(double width) const;
    double heightForWidth(double width) const override { return implicitHeight(width); }
    bool showsThumbnail() const;

    std::function<void()> onClicked;
    std::function<void(const std::string &)> onLinkClicked;
    std::function<void()> onCloseClicked;
    std::function<void(const std::string &key)> onActionClicked;
    std::function<void()> onHoveredChanged;
    // The close button appeared, vanished or changed width.
    std::function<void()> onCloseChanged;
    std::function<void()> onImplicitHeightChanged;

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent &event) override;
    void pointerRelease(const ui::PointerEvent &event) override;
    void hoverChanged() override;
    void layout() override;
    void paint(ui::Painter &painter) override;

private:
    class ActionButton;

    struct Geometry {
        double textX = 0;
        double textWidth = 0;
        double titleY = -1;
        double titleHeight = 0;
        double appNameY = -1;
        double bodyWidth = 0;
        double bodyY = -1;
        double bodyHeight = 0;
        double progressY = -1;
        double moreY = -1;
        double iconY = 0;
        double contentBottom = 0;
        double thumbnailX = 0;
        double thumbnailY = 0;
        double actionsY = -1;
        double height = 0;
    };

    Geometry computeGeometry(double width) const;
    bool showsSubtitle() const;
    void updateClose();
    void scheduleCloseUpdate();
    void placeClose();
    void heightMayHaveChanged();
    void updateBody();
    ui::Color secondaryTextColor() const;

    Notification m_notification;
    std::string m_timeText;
    std::string m_moreText;
    bool m_detailed = false;
    bool m_pressed = false;
    ui::Color m_surface;
    bool m_thumbnailFailed = false;
    bool m_thumbnailReady = false;

    ui::ThemeIcon *m_themeIcon = nullptr;
    ui::ImageView *m_fileIcon = nullptr;
    ui::Label *m_appName = nullptr;
    ui::Label *m_when = nullptr;
    ClearButton *m_close = nullptr;
    ui::PointF m_closeOrigin;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    ui::Label *m_title = nullptr;
    ui::Label *m_body = nullptr;
    ui::Label *m_more = nullptr;
    ui::ImageView *m_thumbnail = nullptr;
    std::vector<ActionButton *> m_actions;
    std::unique_ptr<Tween> m_progress;
    double m_lastHeight = -1;
    std::string m_bodyText;
    uint64_t m_bodyTheme = 0;
};

// The body markup subset: <b>, <strong>, <i>, <em>, <u>, <a href>, <br>, <p>
// and character references; other tags are dropped.
std::vector<ui::Label::Span> styledTextSpans(const std::string &markup, ui::Color linkColor);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_NOTIFICATION_NOTIFICATION_CARD_H_
