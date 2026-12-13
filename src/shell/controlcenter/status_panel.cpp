// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/status_panel.h"

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/tiles.h"
#include "ui/animation.h"
#include "ui/icon.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/path.h"
#include "ui/progress_bar.h"
#include "ui/scroll_view.h"
#include "ui/switch.h"
#include "ui/theme.h"
#include "ui/window.h"

using cutefish::i18n::tr;
using cutefish::i18n::trNoop;

namespace cutefish::shell {

using namespace status_panel;

static constexpr double kTitleFontSize = 10.5 * 4 / 3;
static constexpr double kRowSpacing = 12;
static constexpr double kFooterGap = 14;
static constexpr ui::Color kLightArtwork = ui::Color::rgb(0x383838);
static constexpr ui::Color kWhite = ui::Color::rgb(0xFFFFFF);

double status_panel::descent(const ui::Label *label)
{
    return label->sizeHint().height - label->baselineOffset();
}

double status_panel::windowScale(const ui::View *view)
{
    const ui::Window *window = view->window();
    return window && window->scale() > 0 ? window->scale() : 1;
}

static double panelRowRadius(const ui::View *view)
{
    for (const ui::View *ancestor = view; ancestor; ancestor = ancestor->parent()) {
        if (const auto *panel = dynamic_cast<const StatusPanelView *>(ancestor))
            return panel->rowRadius();
    }
    return kBackgroundRadius;
}

static bool insideRect(const ui::RectF &rect, const ui::PointF &point)
{
    return point.x >= 0 && point.y >= 0 && point.x < rect.width && point.y < rect.height;
}

static ui::Color rowColor(const ui::View *row, bool pressed, bool hovered)
{
    const ui::Color surface = panel::statusSurfaceColor(row);
    if (pressed)
        return panel::on(surface, 0.14);
    return hovered ? panel::on(surface, 0.08) : ui::Color {0, 0, 0, 0};
}

PanelRow::PanelRow()
{
    m_glyph = addChild<ui::Icon>(std::string(), kGlyphSize);
    m_artwork = addChild<SvgIcon>();
    m_artwork->setVisible(false);
    m_label = addChild<ui::Label>();
    m_label->setElide(ui::Label::Elide::Right);
    m_detail = addChild<ui::Label>();
    m_detail->setVisible(false);
    m_busy = addChild<ui::BusyIndicator>();
    m_busy->setRunning(false);
    m_busy->setVisible(false);
    m_lock = addChild<ui::Icon>("lock", kGlyphSize);
    m_lock->setVisible(false);
    m_trailing = addChild<ui::Label>();
    m_trailing->setVisible(false);
    setTracksHover(true);
}

PanelRow::~PanelRow() = default;

void PanelRow::setGlyph(std::string name)
{
    m_glyph->setIconName(std::move(name));
    m_glyph->setVisible(true);
    m_artwork->setVisible(false);
}

void PanelRow::setArtwork(std::string file)
{
    m_artwork->setFile(std::move(file));
    m_artwork->setVisible(true);
    m_glyph->setVisible(false);
}

void PanelRow::setText(std::string text)
{
    if (text != m_label->text()) {
        m_label->setText(std::move(text));
        requestLayout();
    }
}

void PanelRow::setDetail(std::string detail)
{
    m_detail->setVisible(!detail.empty());
    m_detail->setText(std::move(detail));
    requestLayout();
}

void PanelRow::setActive(bool active)
{
    if (active == m_active)
        return;
    m_active = active;
    requestLayout();
    requestPaint();
}

void PanelRow::setBold(bool bold)
{
    m_label->setWeight(bold ? kDemiBold : 400);
}

void PanelRow::setBusy(bool busy)
{
    if (busy == m_busy->isVisible())
        return;
    m_busy->setVisible(busy);
    m_busy->setRunning(busy);
    requestLayout();
}

void PanelRow::setLocked(bool locked)
{
    if (locked == m_lock->isVisible())
        return;
    m_lock->setVisible(locked);
    requestLayout();
}

void PanelRow::setTrailingText(std::string text)
{
    if (text == m_trailing->text() && m_trailing->isVisible() == !text.empty())
        return;
    m_trailing->setVisible(!text.empty());
    m_trailing->setText(std::move(text));
    requestLayout();
}

void PanelRow::setRowEnabled(bool enabled)
{
    if (enabled == m_rowEnabled)
        return;
    m_rowEnabled = enabled;
    if (!enabled)
        m_pressed = false;
    m_label->setOpacity(enabled ? 1 : 0.6);
    requestPaint();
}

double PanelRow::contentHeight() const
{
    double text = m_label->sizeHint().height;
    if (m_detail->isVisible())
        text += 3 + m_detail->sizeHint().height;
    return std::max(kBadgeSize, text);
}

double PanelRow::heightForWidth(double) const
{
    return std::max(kMinimumRowHeight, contentHeight() + 8);
}

void PanelRow::layout()
{
    const ui::Theme &theme = panel::palette(this);
    const bool white = theme.darkMode || m_active;
    m_label->setColor(panel::ink(this));
    const ui::Color ink = m_active ? panel::moduleOnGlyphColor(this) : white ? kWhite : kLightArtwork;
    m_glyph->setColor(ink);
    m_artwork->setTint(ink);
    m_lock->setColor(panel::secondaryTextColor(this));
    m_detail->setColor(panel::secondaryTextColor(this));
    m_trailing->setColor(panel::secondaryTextColor(this));

    const double inset = kRowMargin - kBackgroundMargin + kRowInset;
    const double height = geometry().height;
    const ui::RectF badge {inset, (height - kBadgeSize) / 2, kBadgeSize, kBadgeSize};
    const ui::RectF glyph {badge.x + (kBadgeSize - kGlyphSize) / 2, badge.y + (kBadgeSize - kGlyphSize) / 2,
                           kGlyphSize, kGlyphSize};
    m_glyph->setGeometry(glyph);
    m_artwork->setGeometry(glyph);

    double right = geometry().width - inset;
    if (m_trailing->isVisible()) {
        const ui::SizeF size = m_trailing->sizeHint();
        m_trailing->setGeometry({right - size.width, (height - size.height) / 2, size.width, size.height});
        right -= size.width + kRowSpacing;
    }
    if (m_lock->isVisible()) {
        m_lock->setGeometry({right - kGlyphSize, (height - kGlyphSize) / 2, kGlyphSize, kGlyphSize});
        right -= kGlyphSize + kRowSpacing;
    }
    if (m_busy->isVisible()) {
        m_busy->setGeometry({right - 18, (height - 18) / 2, 18, 18});
        right -= 18 + kRowSpacing;
    }
    const double x = badge.x + kBadgeSize + kRowSpacing;
    const double width = std::max(0.0, right - x);
    const double labelHeight = m_label->sizeHint().height;
    if (m_detail->isVisible()) {
        const double detailHeight = m_detail->sizeHint().height;
        const double top = (height - labelHeight - 3 - detailHeight) / 2;
        m_label->setGeometry({x, top, width, labelHeight});
        m_detail->setGeometry({x, top + labelHeight + 3, width, detailHeight});
    } else {
        m_label->setGeometry({x, (height - labelHeight) / 2, width, labelHeight});
    }
}

void PanelRow::paint(ui::Painter &painter)
{
    const bool enabled = m_rowEnabled && isEnabled();
    const ui::Color background = rowColor(this, enabled && m_pressed, enabled && isHovered());
    if (background.a > 0)
        painter.fillRoundedRect(localRect(), kBackgroundRadius, background);
    const ui::Color surface = panel::statusSurfaceColor(this);
    const ui::Color badge = m_active ? panel::moduleOnColor(this)
                                     : panel::on(surface, panel::isDark(surface) ? 0.16 : 0.12);
    const double inset = kRowMargin - kBackgroundMargin + kRowInset;
    const ui::RectF slot {inset, (geometry().height - kBadgeSize) / 2, kBadgeSize, kBadgeSize};
    const ui::RectF plate = panel::parityPlate(slot, kGlyphSize, painter.scale());
    painter.fillRoundedRect(plate, plate.width / 2, badge);
}

void PanelRow::hoverChanged()
{
    requestPaint();
}

void PanelRow::pointerPress(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_rowEnabled)
        return;
    m_pressed = true;
    requestPaint();
}

void PanelRow::pointerRelease(const ui::PointerEvent &event)
{
    if (event.button != ui::MouseButton::Left || !m_pressed)
        return;
    m_pressed = false;
    requestPaint();
    if (insideRect(localRect(), event.position) && m_rowEnabled && onClicked)
        onClicked();
}

// The chevron that takes a detail page back to the tiles.
class BackButton final : public ui::View
{
public:
    BackButton() { setTracksHover(true); }

    std::function<void()> onClicked;

    bool acceptsPointer() const override { return true; }
    ui::SizeF sizeHint() const override { return {26, 26}; }

protected:
    void paint(ui::Painter &painter) override
    {
        const ui::RectF bounds = localRect();
        const ui::Color background = rowColor(m_pressed, isHovered());
        if (background.a > 0)
            painter.fillRoundedRect(bounds, kBackgroundRadius, background);
        const double cx = bounds.x + bounds.width / 2;
        const double cy = bounds.y + bounds.height / 2;
        ui::Path chevron;
        chevron.moveTo(cx + 3, cy - 6);
        chevron.lineTo(cx - 3, cy);
        chevron.lineTo(cx + 3, cy + 6);
        painter.strokePath(chevron, panel::secondaryTextColor(), 2);
    }

    void hoverChanged() override { requestPaint(); }

    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left)
            return;
        m_pressed = true;
        requestPaint();
    }

    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left || !m_pressed)
            return;
        m_pressed = false;
        requestPaint();
        if (insideRect(localRect(), event.position) && onClicked)
            onClicked();
    }

private:
    bool m_pressed = false;
};

// The settings link: its text where the rows' text is, its background
// centred on the capitals and out to kBackgroundMargin from the sides.
class StatusPanelView::SettingsLink final : public ui::View
{
public:
    // Beside separate modules the link ends in an ellipsis: it opens a
    // window.
    explicit SettingsLink(std::string text)
        : m_ellipsis(panel::separateModules())
    {
        m_label = addChild<ui::Label>(shown(std::move(text)));
        setTracksHover(true);
    }

    void setText(std::string text)
    {
        m_label->setText(shown(std::move(text)));
        requestLayout();
    }

    const std::string &text() const { return m_label->text(); }

    double capHeight() const { return m_label->capHeight(); }
    // Both in the link's parent coordinates.
    double labelTop(double baseline, double scale) const { return alignedLabelTop(m_label, baseline, scale); }
    void setLabelTop(double top)
    {
        m_labelTop = top;
        placeLabel();
    }

    std::function<void()> onClicked;

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override { placeLabel(); }

    void paint(ui::Painter &painter) override
    {
        const ui::Color background = rowColor(this, m_pressed, isHovered());
        if (background.a > 0)
            painter.fillRoundedRect(localRect(), panelRowRadius(this), background);
    }

    void hoverChanged() override { requestPaint(); }

    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left)
            return;
        m_pressed = true;
        requestPaint();
    }

    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left || !m_pressed)
            return;
        m_pressed = false;
        requestPaint();
        if (insideRect(localRect(), event.position) && onClicked)
            onClicked();
    }

private:
    void placeLabel()
    {
        m_label->setColor(panel::ink(this));
        const double inset = kHorizontalPadding - kBackgroundMargin;
        m_label->setGeometry({inset, m_labelTop, geometry().width - 2 * inset, m_label->sizeHint().height});
    }

    std::string shown(std::string text) const { return m_ellipsis ? std::move(text) + "…" : text; }

    ui::Label *m_label;
    bool m_ellipsis;
    double m_labelTop = 0;
    bool m_pressed = false;
};

StatusPanelView::StatusPanelView(std::string title, std::string settingsText, std::string settingsPage,
                                 ControlCenterServices &services)
    : m_services(services)
    , m_settingsPage(std::move(settingsPage))
    , m_separate(panel::separateModules())
{
    m_clip = addChild<ui::View>();
    m_clip->setClipsChildren(true);
    m_body = m_clip->addChild<ui::View>();
    m_title = m_clip->addChild<ui::Label>(std::move(title));
    m_title->setFontSize(kTitleFontSize);
    // Beside separate modules a page's title is as heavy as theirs are.
    if (m_separate)
        m_title->setWeight(kDemiBold);
    m_title->setElide(ui::Label::Elide::Right);
    m_detail = m_clip->addChild<ui::Label>();
    m_detail->setVisible(false);
    m_link = addChild<SettingsLink>(std::move(settingsText));
    m_link->onClicked = [this] {
        if (onCloseRequested)
            onCloseRequested();
        m_services.openSettings(m_settingsPage.empty() ? std::vector<std::string>()
                                                       : std::vector<std::string> {"-m", m_settingsPage});
    };
}

StatusPanelView::~StatusPanelView() = default;

ui::View *StatusPanelView::settingsLink() const
{
    return m_link;
}

const std::string &StatusPanelView::settingsText() const
{
    return m_link->text();
}

void StatusPanelView::setBackHandler(std::function<void()> handler)
{
    m_onBack = std::move(handler);
    if (m_onBack && !m_back) {
        auto *button = addChild<BackButton>();
        button->onClicked = [this] {
            if (m_onBack)
                m_onBack();
        };
        m_back = button;
    }
    if (m_back)
        m_back->setVisible(bool(m_onBack));
    requestLayout();
}

void StatusPanelView::setTitles(std::string title, std::string settingsText)
{
    m_title->setText(std::move(title));
    m_link->setText(std::move(settingsText));
    requestLayout();
}

void StatusPanelView::setRowRadius(double radius)
{
    if (radius == m_rowRadius)
        return;
    m_rowRadius = radius;
    requestPaint();
}

void StatusPanelView::setTitleDetail(std::string detail)
{
    m_detail->setVisible(!detail.empty());
    m_detail->setText(std::move(detail));
    requestLayout();
}

void StatusPanelView::setAccessory(ui::View *accessory)
{
    m_accessory = accessory;
    requestLayout();
}

void StatusPanelView::setBodyVisible(bool visible)
{
    if (visible == m_bodyVisible)
        return;
    m_bodyVisible = visible;
    contentChanged();
}

void StatusPanelView::setMaximumHeight(double height)
{
    if (height == m_maximumHeight)
        return;
    m_maximumHeight = height;
    contentChanged();
}

double StatusPanelView::panelWidth() const
{
    return geometry().width > 0 ? geometry().width : kWidth;
}

double StatusPanelView::headerHeight() const
{
    const double textBaseline = kHorizontalPadding - kContentPadding + m_title->capHeight();
    return textBaseline + kHorizontalPadding - kSectionSpacing;
}

double StatusPanelView::inkInset() const
{
    return m_bodyVisible ? bodyInkInset() : headerHeight() - (kHorizontalPadding - kContentPadding + m_title->capHeight());
}

void StatusPanelView::setFooterless(bool footerless)
{
    m_footerless = footerless;
    m_link->setVisible(!footerless);
    contentChanged();
    requestPaint();
}

double StatusPanelView::footerHeight() const
{
    if (m_footerless)
        return 0;
    return kFooterGap - inkInset() + 1 + kFooterGap + m_link->capHeight() + kFooterGap - kBottomPadding;
}

double StatusPanelView::footerLineY() const
{
    return snapToDevice(footerTop() - inkInset() + kFooterGap, windowScale(this));
}

double StatusPanelView::layoutHeight() const
{
    return m_bodyVisible ? headerHeight() + kSectionSpacing + bodyHeight() : headerHeight();
}

double StatusPanelView::contentHeight() const
{
    const double height = std::ceil(kContentPadding + layoutHeight() + footerHeight() + kBottomPadding);
    return m_maximumHeight > 0 ? std::min(height, m_maximumHeight) : height;
}

double StatusPanelView::bodyMaximumHeight() const
{
    return std::floor(m_maximumHeight - kContentPadding - kBottomPadding - headerHeight() - footerHeight()
                      - kSectionSpacing);
}

double StatusPanelView::footerTop() const
{
    const double rest = std::min(kContentPadding + layoutHeight(),
                                 contentHeight() - kBottomPadding - footerHeight());
    return rest + m_shownBottom - contentHeight();
}

void StatusPanelView::setShown(bool shown)
{
    m_shown = shown;
    if (!shown) {
        if (m_tween)
            m_tween->stop();
        setShownBottom(contentHeight());
        m_reach = m_shownBottom;
    }
}

void StatusPanelView::contentChanged()
{
    animateTo(contentHeight());
    requestLayout();
}

void StatusPanelView::animateTo(double target)
{
    if (target == m_tweenTarget && (m_tween && m_tween->isRunning()))
        return;
    if (!m_shown || !window()) {
        if (m_tween)
            m_tween->stop();
        m_tweenTarget = target;
        m_reach = target;
        setShownBottom(target);
        return;
    }
    if (target == m_shownBottom) {
        m_tweenTarget = target;
        return;
    }
    if (!m_tween) {
        m_tween = std::make_unique<ui::Animation>(window());
        m_tween->setDuration(kHeightDuration);
        m_tween->setEasing(ui::Animation::Easing::Linear);
        m_tween->onUpdate = [this](double t) {
            const double eased = panel::glide(t);
            setShownBottom(m_tweenFrom + (m_tweenTarget - m_tweenFrom) * eased);
        };
        m_tween->onFinished = [this] {
            m_reach = m_tweenTarget;
            requestLayout();
        };
    }
    m_tween->stop();
    m_tweenFrom = m_shownBottom;
    m_tweenTarget = target;
    m_reach = std::max(m_tweenFrom, target);
    m_tween->start();
}

void StatusPanelView::setShownBottom(double bottom)
{
    if (bottom == m_shownBottom)
        return;
    m_shownBottom = bottom;
    requestLayout();
    requestPaint();
    if (onShownBottomChanged)
        onShownBottomChanged();
}

void StatusPanelView::layout()
{
    const double scale = windowScale(this);
    const double textBaseline = kHorizontalPadding - kContentPadding + m_title->capHeight();
    const double footer = footerTop();
    m_clip->setGeometry({0, kContentPadding, panelWidth(), std::max(0.0, footer - kContentPadding)});

    double headerX = kHorizontalPadding;
    if (m_back && m_back->isVisible()) {
        const ui::SizeF size = m_back->sizeHint();
        const double capCenter = snapToDevice(snapToDevice(textBaseline, scale) - m_title->capHeight() / 2, scale);
        m_back->setGeometry({headerX - 6, kContentPadding + capCenter - size.height / 2, size.width, size.height});
        headerX += size.width - 2;
    }
    double headerRight = panelWidth() - kHorizontalPadding;
    if (m_accessory) {
        const ui::SizeF size = m_accessory->sizeHint();
        const double capCenter = snapToDevice(snapToDevice(textBaseline, scale) - m_title->capHeight() / 2, scale);
        // In the panel's coordinates, outside the clip, which would cut its
        // top.
        m_accessory->setGeometry({headerRight - size.width, kContentPadding + capCenter - size.height / 2,
                                  size.width, size.height});
        headerRight -= size.width + kSectionSpacing;
    }
    if (m_detail->isVisible()) {
        m_detail->setColor(panel::secondaryTextColor(this));
        const double width = m_detail->sizeHint().width;
        m_detail->setGeometry({headerRight - width, alignedLabelTop(m_detail, textBaseline, scale), width,
                               m_detail->sizeHint().height});
        headerRight -= width + kSectionSpacing;
    }
    m_title->setColor(panel::ink(this));
    m_title->setGeometry({headerX, alignedLabelTop(m_title, textBaseline, scale),
                          std::max(0.0, headerRight - headerX), m_title->sizeHint().height});

    m_body->setVisible(m_bodyVisible || m_reach > contentHeight());
    m_body->setGeometry({0, 0, panelWidth(), std::max(0.0, m_maximumHeight)});
    layoutBody(headerHeight() + kSectionSpacing);

    const double baseline = footerLineY() + 1 + kFooterGap + m_link->capHeight();
    const double capCenter = baseline - m_link->capHeight() / 2;
    const double backgroundBottom = baseline + kFooterGap - kBackgroundMargin;
    const double linkTop = snapToDevice(2 * capCenter - backgroundBottom, scale);
    m_link->setGeometry({kBackgroundMargin, linkTop, panelWidth() - 2 * kBackgroundMargin, backgroundBottom - linkTop});
    m_link->setLabelTop(m_link->labelTop(baseline, scale) - linkTop);
}

void StatusPanelView::paint(ui::Painter &painter)
{
    if (!m_footerless)
        painter.fillRect({kHorizontalPadding, footerLineY(), panelWidth() - 2 * kHorizontalPadding, 1},
                     panel::textColor(this, 0.08));
}

} // namespace cutefish::shell
