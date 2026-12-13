// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/notification/notification_centre.h"

#include <algorithm>
#include <map>

#include "base/i18n.h"
#include "core/main_loop.h"
#include "render/renderer.h"
#include "shell/notification/notification_card.h"
#include "shell/notification/notification_controls.h"
#include "shell/notification/notification_models.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "toolkit/compositor_colors.h"
#include "ui/application.h"
#include "ui/embedded_window.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/scroll_view.h"
#include "ui/theme.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

static ui::Color cardInkColor()
{
    return ui::color(toolkit::CompositorColor::NotificationBannerSurface);
}

static render::GlassParams floatingGlass()
{
    const bool dark = ui::Theme::current().darkMode;
    render::GlassParams glass = notificationGlass(dark);
    glass.auraSpread = float(NotificationCentre::kAuraSpread);
    if (dark) {
        glass.auraTint[0] = 0.04f;
        glass.auraTint[1] = 0.04f;
        glass.auraTint[2] = 0.06f;
        glass.auraTint[3] = 0.14f;
    } else {
        glass.auraTint[0] = 1.0f;
        glass.auraTint[1] = 1.0f;
        glass.auraTint[2] = 1.0f;
        glass.auraTint[3] = 0.08f;
    }
    return glass;
}

static base::RectF viewWindowRect(const ui::View *view)
{
    const ui::RectF local = view->localRect();
    const ui::PointF origin = view->mapToWindow({0, 0});
    return base::RectF(origin.x, origin.y, local.width, local.height);
}

class NotificationCentre::EmptyCard : public ui::View
{
public:
    explicit EmptyCard(std::string text)
    {
        m_label = addChild<ui::Label>(std::move(text));
        m_label->setWeight(500);
        m_label->setElide(ui::Label::Elide::None);
    }

    void setText(std::string text)
    {
        m_label->setText(std::move(text));
        requestLayout();
    }

    ui::RectF visualRect() const override { return cardShadowReach(localRect(), 1.0); }

protected:
    void layout() override
    {
        m_label->setFontSize(ui::Theme::current().fontPointSize * 4 / 3);
        m_label->setColor(ui::color(toolkit::CompositorColor::NotificationCentreEmptyText));
        const ui::SizeF size = m_label->sizeHint();
        m_label->setGeometry({(geometry().width - size.width) / 2, (geometry().height - size.height) / 2,
                              size.width, size.height});
    }

    void paint(ui::Painter &painter) override
    {
        paintCardShadow(painter, localRect(), kRadius, ui::themeCorners(), 1.0);
    }

private:
    ui::Label *m_label = nullptr;
};

class NotificationCentre::List : public ui::View
{
public:
    List(NotificationCentre *centre, ui::Window *window)
        : m_centre(centre)
        , m_bottom(window)
    {
        m_bottom.onChanged = [this] {
            if (parent())
                parent()->requestLayout();
            requestLayout();
            m_centre->invalidateBackdrop();
        };
    }

    void setTargetBottom(double bottom) { m_bottom.setTarget(bottom, m_centre->m_motion); }
    double bottom() const { return m_bottom.value(); }

    double heightForWidth(double) const override { return m_bottom.value() + kShadowPad; }
    ui::SizeF sizeHint() const override { return {0, heightForWidth(0)}; }

private:
    NotificationCentre *m_centre;
    Tween m_bottom;
};

class NotificationCentre::Content : public ui::View
{
public:
    explicit Content(NotificationCentre *centre)
        : m_centre(centre)
    {
    }

protected:
    void layout() override
    {
        const double width = geometry().width;
        const double top = kMargin;
        ClearButton *clear = m_centre->m_clear;
        const double clearWidth = clear->currentWidth();
        const double clearX = kCardX + kCardWidth - clearWidth;
        clear->setGeometry({clearX, top, clearWidth, clear->buttonHeight()});

        GlassPill *title = m_centre->m_titlePill;
        const double maxTitleWidth = std::max(0.0, clearX - 8.0 - kCardX);
        title->setGeometry({kCardX, top, title->preferredWidth(maxTitleWidth), kPillHeight});

        const double scrollTop = top + kPillHeight;
        const ui::RectF list {0, scrollTop, width, std::max(0.0, geometry().height - kPanelMargin - scrollTop)};
        m_centre->m_scroll->setGeometry(list);

        m_centre->m_empty->setGeometry({kCardX, top, double(kCardWidth), kEmptyHeight});
        m_centre->invalidateBackdrop();
    }

    void paint(ui::Painter &painter) override
    {
        const uint64_t generation = ui::Theme::generation();
        if (generation != m_theme) {
            m_theme = generation;
            for (Row *row : m_centre->m_rows)
                row->card()->setSurfaceColor(cardInkColor());
        }
        m_centre->syncBackdrop();
        if (m_centre->m_backdropOpaque)
            m_centre->paintSolidSteps(painter);
    }

private:
    NotificationCentre *m_centre;
    uint64_t m_theme = 0;
};

NotificationCentre::NotificationCentre(Shell *shell, NotificationHistory &history, NotificationBanners &banners)
    : m_shell(shell)
    , m_history(history)
    , m_banners(banners)
    , m_motionTimer(core::mainLoop())
    , m_removalTimer(core::mainLoop())
    , m_timeTimer(core::mainLoop())
{
    m_motionTimer.setSingleShot(true);
    m_motionTimer.onTimeout = [this] { m_motion = false; };
    m_removalTimer.setSingleShot(true);
    m_removalTimer.setInterval(kRemovalDelay);
    m_removalTimer.onTimeout = [this] { commitRemovals(); };
    m_timeTimer.setInterval(std::chrono::minutes(1));
    m_timeTimer.onTimeout = [this] { m_history.updateTime(); };

    m_subscriptions.push_back(history.rowsInserted.connect([this](int first, int count) { insertRows(first, count); }));
    m_subscriptions.push_back(history.rowsRemoved.connect([this](int first, int count) { removeRows(first, count); }));
    m_subscriptions.push_back(history.rowMoved.connect([this](int from, int to) { moveRow(from, to); }));
    m_subscriptions.push_back(history.dataChanged.connect([this](int first, int last) { updateRows(first, last); }));
    m_subscriptions.push_back(history.modelReset.connect([this] { resetRows(); }));
    m_subscriptions.push_back(shell->windowManager()->outputsChanged.connect([this] {
        if (!m_open || !m_parent)
            return;
        const Placement placement = placementFor(m_parent, m_placedGeometry.topLeft());
        if (placement.geometry.size() != m_geometry.size()) {
            m_geometry = placement.geometry;
            m_window->resize({double(m_geometry.width()), double(m_geometry.height())});
        }
    }));
    m_subscriptions.push_back(ui::Application::instance()->languageChanged.connect([this] { retranslate(); }));
}

NotificationCentre::~NotificationCentre()
{
    *m_alive = false;
    m_subscriptions.clear();
    if (m_open)
        m_banners.setBannersSuppressed(false);
    destroyWindow();
}

ShellWindow *NotificationCentre::shellWindow() const
{
    if (!m_window || !m_open)
        return nullptr;
    return m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_window.get()));
}

NotificationCentre::Placement NotificationCentre::placementFor(ShellWindow *parent, const base::Point &position) const
{
    Placement placement;
    placement.parent = parent;
    const Shell::Output *output = m_shell->output(parent ? parent->outputName() : std::string());
    if (!output)
        return placement;
    const base::Rect screen = output->bounds;
    const base::Rect area = m_shell->workArea(*output);
    int cardX = position.x();
    if (cardX + kCardWidth + kMargin > screen.x() + screen.width())
        cardX = screen.x() + screen.width() - kCardWidth - kMargin;
    cardX = std::max(cardX, screen.x() + kShadowPad);
    placement.geometry = base::Rect(cardX - kShadowPad, area.y(), kWidth, area.height());
    return placement;
}

void NotificationCentre::toggle(ShellWindow *parent, const base::Point &position)
{
    if (m_open)
        close();
    else
        open(parent, position);
}

void NotificationCentre::open(ShellWindow *parent, const base::Point &position)
{
    if (!parent || !parent->window() || !parent->isShown())
        return;
    const Placement placement = placementFor(parent, position);
    if (placement.geometry.isEmpty())
        return;
    if (m_open) {
        if (placement.parent == m_parent && placement.geometry == m_geometry)
            return;
        close();
    }
    // A popup's place is fixed when it is made: another place takes a new one.
    if (!m_window || placement.parent != m_parent || placement.geometry != m_geometry)
        build(placement);
    m_placedGeometry = base::Rect(position, base::Size(1, 1));

    m_open = true;
    m_banners.setBannersSuppressed(true);
    m_history.updateTime();
    m_scroll->setScrollPosition({0, 0});
    m_window->show();
    relayout();
    invalidateBackdrop();
    m_timeTimer.start();
    openChanged();
}

void NotificationCentre::close()
{
    if (!m_open)
        return;
    m_open = false;
    m_timeTimer.stop();
    if (m_window)
        m_window->hide();
    onHidden();
    m_banners.setBannersSuppressed(false);
    openChanged();
}

void NotificationCentre::onHidden()
{
    m_motion = false;
    m_motionTimer.stop();
    if (m_removalTimer.isActive()) {
        m_removalTimer.stop();
        commitRemovals();
    }
    disarmClears(std::nullopt);
    m_expanded.clear();
    for (Row *row : m_rows)
        row->setDetailed(false);
    relayout();
    pruneHeaders();
}

void NotificationCentre::retranslate()
{
    if (!m_window)
        return;
    m_titlePill->setText(tr("Notification Center"));
    m_empty->setText(tr("No Notifications"));
    for (GroupHeader *header : m_headers)
        header->retranslate();
    m_history.updateTime();
    m_content->requestLayout();
    relayout();
}

void NotificationCentre::destroyWindow()
{
    m_rows.clear();
    m_headers.clear();
    m_content = nullptr;
    m_titlePill = nullptr;
    m_clear = nullptr;
    m_scroll = nullptr;
    m_list = nullptr;
    m_empty = nullptr;
    m_window.reset();
    m_parent = nullptr;
}

void NotificationCentre::build(const Placement &placement)
{
    destroyWindow();
    m_parent = placement.parent;
    m_geometry = placement.geometry;

    const base::Rect parent = m_parent->geometry();
    ui::PopupPlacement popup;
    popup.anchorRect = {double(m_geometry.x() - parent.x()), double(m_geometry.y() - parent.y()), 1, 1};
    popup.anchor = ui::PopupAnchor::TopLeft;
    popup.gravity = ui::PopupAnchor::BottomRight;
    popup.flipX = popup.flipY = popup.slide = false;
    m_window = ui::Window::createPopup(m_parent->window(), popup, true);
    ui::Window *window = m_window.get();

    auto content = std::make_unique<Content>(this);
    m_content = content.get();
    m_titlePill = content->addChild<GlassPill>(tr("Notification Center"));
    m_clear = content->addChild<ClearButton>(window, ClearButton::Kind::Clear);
    m_clear->setFloatingGlass(true);
    m_clear->onClicked = [this] { dismissRows([](const Row &) { return true; }); };
    m_clear->onWidthChanged = [this] {
        m_content->requestLayout();
        invalidateBackdrop();
    };
    m_scroll = content->addChild<ui::ScrollView>();
    m_scroll->setElastic(false);
    m_scroll->setLayered(true);
    m_scroll->setEdgeFade(kEdgeFade, kEdgeFade);
    // The bottom fade follows the panel's rounded corners, and the scroll bar
    // stays inside the panel, clear of them.
    m_scroll->setEdgeFadeShape(kCardX - kInset, kCardX + kCardWidth + kInset, kPanelRadius);
    m_scroll->setBottomCornerRadius(kPanelRadius);
    m_scroll->setVerticalBarMargin(kPanelMargin + kBarGap);
    m_scroll->onScrolled = [this] { invalidateBackdrop(); };
    m_list = m_scroll->setContent<List>(this, window);
    m_empty = content->addChild<EmptyCard>(tr("No Notifications"));
    m_window->setContentView(std::move(content));
    m_window->resize({double(m_geometry.width()), double(m_geometry.height())});

    m_window->onCloseRequested = [this] { close(); };
    m_window->addShortcut(0, ui::key::Escape, [this] { close(); });
    m_window->onPointerPressed = [this](ui::PointF position, ui::MouseButton button) {
        if (disarmClears(position))
            return;
        if (button == ui::MouseButton::Left && !hitsFloatingElement(position))
            close();
    };

    resetRows();
}

// Whatever moves the glass also repaints the window, whose paint syncs it once
// per frame, in the commit that carries that frame.
void NotificationCentre::invalidateBackdrop()
{
    m_backdropDirty = true;
}

void NotificationCentre::syncBackdrop()
{
    ShellWindow *window = shellWindow();
    if (!window || !m_content)
        return;
    const render::GlassParams glass = floatingGlass();
    const bool opaque = render::usesOpaqueBackdrop(glass);
    if (!m_backdropDirty && glass == m_backdropGlass && opaque == m_backdropOpaque)
        return;
    m_backdropDirty = false;
    m_backdropGlass = glass;
    m_backdropOpaque = opaque;

    std::vector<render::BackdropItem> items;
    if (m_liveCount == 0 && m_empty && m_empty->isVisible()) {
        const base::RectF rect = viewWindowRect(m_empty);
        if (!rect.isEmpty())
            items.push_back({rect, kRadius, 1.0f, false, {}});
    } else {
        // The renderer gives an aura to the first items only; the title and
        // Clear pills always show.
        if (m_titlePill && m_titlePill->isVisible()) {
            const base::RectF rect = viewWindowRect(m_titlePill);
            if (!rect.isEmpty())
                items.push_back({rect, rect.height() / 2.0, 1.0f, true, {}});
        }
        if (m_clear && m_clear->isVisible()) {
            const base::RectF rect = viewWindowRect(m_clear);
            if (!rect.isEmpty())
                items.push_back({rect, rect.height() / 2.0, 1.0f, true, {}});
        }
        const base::RectF scrollClip = viewWindowRect(m_scroll);
        if (!scrollClip.isEmpty()) {
            const size_t firstScrolled = items.size();
            for (auto it = m_rows.rbegin(); it != m_rows.rend(); ++it)
                (*it)->appendBackdrop(items, scrollClip);
            for (const GroupHeader *header : m_headers)
                header->appendBackdrop(items, scrollClip);
            // The list fades out at both edges of its viewport; the glass and
            // its halo fade with the cards the view draws over them.
            for (size_t index = firstScrolled; index < items.size(); ++index) {
                items[index].fadeTop = scrollClip.y();
                items[index].fadeBottom = scrollClip.bottom();
                items[index].fadeLength = kEdgeFade;
                items[index].fadeLeft = kCardX - kInset;
                items[index].fadeRight = kCardX + kCardWidth + kInset;
                items[index].fadeCorner = kPanelRadius;
            }
        }
    }

    m_backdropItems = items;
    if (!opaque) {
        window->setBackgroundBlurItems(items, glass);
        return;
    }
    // Reduce Transparency: one solid panel behind the cards, as the
    // notification centre had before the glass. The cards themselves are
    // painted a step lighter over it, below.
    const ui::RectF panel = panelRect();
    window->setBackgroundBlur(base::Rect(int(panel.x), int(panel.y), int(panel.width), int(panel.height)),
                              int(kPanelRadius), glass);
}

ui::RectF NotificationCentre::panelRect() const
{
    return {kCardX - kInset, double(kPanelMargin), double(kCardWidth + 2 * kInset),
            std::max(0.0, m_geometry.height() - 2.0 * kPanelMargin)};
}

void NotificationCentre::paintSolidSteps(ui::Painter &painter)
{
    const ui::PointF origin = m_content->mapToWindow({0, 0});
    const ui::Color step = panelStepColor(ui::Theme::current().darkMode);
    painter.save();
    painter.translate({-origin.x, -origin.y});
    paintCardShadow(painter, panelRect(), kPanelRadius, ui::themeCorners());
    for (const render::BackdropItem &item : m_backdropItems) {
        if (item.rect.isEmpty() || item.opacity <= 0)
            continue;
        const ui::RectF rect(item.rect.x(), item.rect.y(), item.rect.width(), item.rect.height());
        painter.save();
        if (!item.clip.isEmpty())
            painter.clip({item.clip.x(), item.clip.y(), item.clip.width(), item.clip.height()});
        painter.multiplyOpacity(item.opacity);
        const ui::Corners corners = item.circular ? ui::Corners::Circular : ui::themeCorners();
        if (item.fadeTouches(0)) {
            ui::EdgeFade fade;
            fade.top = item.fadeTop;
            fade.bottom = item.fadeBottom;
            fade.topLength = fade.bottomLength = item.fadeLength;
            fade.left = item.fadeLeft;
            fade.right = item.fadeRight;
            fade.cornerRadius = item.fadeCorner;
            painter.fillRoundedRect(rect, item.radius, step, fade, corners);
        } else {
            painter.fillRoundedRect(rect, item.radius, step, corners);
        }
        painter.restore();
    }
    painter.restore();
}

NotificationCentre::Row *NotificationCentre::makeRow(int index)
{
    auto row = std::make_unique<Row>(this, m_window.get());
    row->setNotification(m_history.notifications()[size_t(index)], m_history.createdText(index));
    Row *view = row.get();
    m_list->addChild(std::move(row));
    view->place();
    return view;
}

void NotificationCentre::insertRows(int first, int count)
{
    if (!m_window)
        return;
    for (int index = first; index < first + count; ++index)
        m_rows.insert(m_rows.begin() + index, makeRow(index));
    scheduleLayout();
}

void NotificationCentre::removeRows(int first, int count)
{
    if (!m_window)
        return;
    for (int index = first; index < first + count && index < int(m_rows.size()); ++index)
        m_list->takeChild(m_rows[size_t(index)]);
    m_rows.erase(m_rows.begin() + first, m_rows.begin() + std::min(int(m_rows.size()), first + count));
    scheduleLayout();
}

void NotificationCentre::moveRow(int from, int to)
{
    if (!m_window || from < 0 || from >= int(m_rows.size()) || to < 0 || to >= int(m_rows.size()))
        return;
    Row *row = m_rows[size_t(from)];
    m_rows.erase(m_rows.begin() + from);
    m_rows.insert(m_rows.begin() + to, row);
    scheduleLayout();
}

void NotificationCentre::updateRows(int first, int last)
{
    if (!m_window)
        return;
    for (int index = first; index <= last && index < int(m_rows.size()); ++index)
        m_rows[size_t(index)]->setNotification(m_history.notifications()[size_t(index)],
                                               m_history.createdText(index));
}

void NotificationCentre::resetRows()
{
    if (!m_window)
        return;
    for (Row *row : m_rows)
        m_list->takeChild(row);
    m_rows.clear();
    for (int index = 0; index < m_history.count(); ++index)
        m_rows.push_back(makeRow(index));
    scheduleLayout();
}

void NotificationCentre::scheduleLayout()
{
    if (m_layoutScheduled)
        return;
    m_layoutScheduled = true;
    core::mainLoop()->post([this, alive = m_alive] {
        if (!*alive)
            return;
        m_layoutScheduled = false;
        relayout();
    });
}

void NotificationCentre::relayout()
{
    if (!m_window)
        return;
    if (m_inLayout) {
        m_layoutDirty = true;
        return;
    }
    m_inLayout = true;
    int passes = 0;
    do {
        m_layoutDirty = false;
        layoutPass();
    } while (m_layoutDirty && ++passes < 4);
    m_inLayout = false;
    invalidateBackdrop();
}

void NotificationCentre::layoutPass()
{
    std::map<std::string, int> live;
    std::map<std::string, int> present;
    for (Row *row : m_rows) {
        if (!row->dismissing)
            ++live[row->groupKey()];
        if (!row->gone)
            ++present[row->groupKey()];
    }

    const double viewTop = m_scroll->scrollPosition().y;
    const double viewBottom = viewTop + m_scroll->geometry().height;

    double y = kListTopPad;
    std::map<std::string, bool> leads;
    std::set<std::string> headers;
    int liveTotal = 0;

    for (size_t i = 0; i < m_rows.size(); ++i) {
        Row *row = m_rows[i];
        const std::string &key = row->groupKey();
        const int count = live.count(key) ? live[key] : 0;
        const bool expanded = count > 1 && isExpanded(key);

        if (!leads.count(key)) {
            leads[key] = false;
            if (isExpanded(key) && present[key] > 1) {
                GroupHeader *header = headerFor(key);
                header->setAppName(row->notification().appName);
                if (!header->isShown() && !header->isVisible())
                    header->placed = false;
                header->moveTo(y, m_motion && header->placed);
                header->placed = true;
                header->setShown(expanded);
                headers.insert(key);
                y += header->targetHeight();
            }
        }

        const bool lead = !row->dismissing && !leads[key];
        if (lead)
            leads[key] = true;

        if (!row->dismissing) {
            row->lead = lead;
            row->groupExpanded = expanded;
            row->stackCount = lead ? count - 1 : 0;
        }
        const bool animate = m_motion && row->placed && row->isSeenWithin(viewTop, viewBottom, y);
        row->apply(animate);
        row->moveTo(y, animate);
        row->placed = true;

        y += row->targetHeight();
        if (!row->gone)
            ++liveTotal;
    }

    for (GroupHeader *header : m_headers) {
        if (!headers.count(header->groupKey()))
            header->setShown(false);
    }

    for (auto it = m_rows.rbegin(); it != m_rows.rend(); ++it)
        m_list->raiseChild(*it);
    for (GroupHeader *header : m_headers)
        m_list->raiseChild(header);

    m_list->setTargetBottom(y);
    m_scroll->requestLayout();
    m_liveCount = liveTotal;
    const bool hasItems = liveTotal > 0;
    m_titlePill->setVisible(hasItems);
    m_clear->setVisible(hasItems);
    if (!hasItems)
        m_clear->reset();
    m_scroll->setVisible(hasItems);
    m_empty->setVisible(!hasItems);
}

NotificationCentre::GroupHeader *NotificationCentre::headerFor(const std::string &key)
{
    for (GroupHeader *header : m_headers) {
        if (header->groupKey() == key)
            return header;
    }
    auto header = std::make_unique<GroupHeader>(this, m_window.get(), key);
    GroupHeader *view = header.get();
    m_list->addChild(std::move(header));
    m_headers.push_back(view);
    return view;
}

void NotificationCentre::pruneHeaders()
{
    for (auto it = m_headers.begin(); it != m_headers.end();) {
        if ((*it)->isShown()) {
            ++it;
            continue;
        }
        m_list->takeChild(*it);
        it = m_headers.erase(it);
    }
}

void NotificationCentre::setExpanded(const std::string &key, bool expanded)
{
    beginMotion();
    if (expanded)
        m_expanded.insert(key);
    else
        m_expanded.erase(key);
    relayout();
}

void NotificationCentre::beginMotion(std::chrono::milliseconds duration)
{
    m_motion = true;
    std::chrono::nanoseconds interval = duration;
    if (m_motionTimer.isActive())
        interval = std::max(interval, m_motionTimer.interval());
    m_motionTimer.start(interval);
}

void NotificationCentre::dismissRows(const std::function<bool(const Row &)> &predicate)
{
    beginMotion(kRemovalDelay + std::chrono::milliseconds(50));
    for (Row *row : m_rows) {
        if (!row->dismissing && predicate(*row)) {
            row->dismissing = true;
            row->apply(m_motion);
            row->startGoneTimer();
        }
    }
    relayout();
    m_removalTimer.start();
}

void NotificationCentre::dismissGroup(const std::string &key)
{
    dismissRows([&key](const Row &row) { return row.groupKey() == key; });
}

void NotificationCentre::toggleDetail(Row *row)
{
    beginMotion();
    row->setDetailed(!row->isDetailed());
    relayout();
}

void NotificationCentre::commitRemovals()
{
    std::vector<int> indexes;
    bool everything = true;
    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (m_rows[i]->dismissing)
            indexes.push_back(int(i));
        else
            everything = false;
    }
    if (indexes.empty())
        return;
    if (everything)
        m_history.clearAll();
    else
        m_history.remove(indexes);

    std::set<std::string> groups;
    for (Row *row : m_rows) {
        if (isExpanded(row->groupKey()))
            groups.insert(row->groupKey());
    }
    m_expanded = std::move(groups);
}

bool NotificationCentre::disarmClears(std::optional<ui::PointF> windowPoint)
{
    if (!m_window)
        return false;
    const ui::PointF point = windowPoint.value_or(ui::PointF {-1e9, -1e9});
    bool disarmed = false;
    const bool clearWasArmed = m_clear->isArmed();
    m_clear->disarmUnless(point);
    disarmed = disarmed || (clearWasArmed && !m_clear->isArmed());
    for (Row *row : m_rows)
        disarmed = row->disarmUnless(point) || disarmed;
    for (GroupHeader *header : m_headers)
        disarmed = header->disarmUnless(point) || disarmed;
    return disarmed;
}

bool NotificationCentre::hitsFloatingElement(ui::PointF windowPoint) const
{
    // The solid panel is a surface of its own, not the transparent area.
    if (m_backdropOpaque && panelRect().contains(windowPoint))
        return true;
    if (m_liveCount == 0)
        return m_empty && m_empty->isVisible()
                && m_empty->localRect().contains(m_empty->mapFromWindow(windowPoint));
    if (m_titlePill && m_titlePill->isVisible()
        && m_titlePill->localRect().contains(m_titlePill->mapFromWindow(windowPoint)))
        return true;
    if (m_clear && m_clear->isVisible()
        && m_clear->localRect().contains(m_clear->mapFromWindow(windowPoint)))
        return true;
    if (m_scroll && m_scroll->geometry().contains(windowPoint)) {
        if (m_list->heightForWidth(kWidth) > m_scroll->geometry().height && windowPoint.x >= kCardX + kCardWidth)
            return true;
        for (const GroupHeader *header : m_headers) {
            if (header->containsWindowPoint(windowPoint))
                return true;
        }
        for (const Row *row : m_rows) {
            if (row->containsWindowPoint(windowPoint))
                return true;
        }
    }
    return false;
}

} // namespace cutefish::shell
