// Copyright 2026 Sacha Grandcolas
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/launchpad/launchpad_folder_view.h"

#include <algorithm>
#include <cmath>
#include <set>

#include "base/strings.h"
#include "core/main_loop.h"
#include "shell/common/application_badges.h"
#include "shell/launchpad/launchpad_cell.h"
#include "shell/launchpad/launchpad_model.h"
#include "shell/launchpad/launchpad_page_indicator.h"
#include "shell/launchpad/launchpad_view.h"
#include "shell/launchpad/launchpad_wallpaper.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/text_field.h"
#include "ui/window.h"

namespace cutefish::shell {

static constexpr ui::Color kWhite {255, 255, 255, 255};
static constexpr ui::Color kDimmer {0, 0, 0, 38};
static constexpr ui::Color kPanelTint = kWhite.withAlpha(0.16);
static constexpr double kNameScale = 2.0;
static constexpr std::chrono::milliseconds kSlideDuration {300};
static constexpr double kFlickThreshold = 10;
static constexpr double kFlickVelocity = 400;

static int jsRound(double value)
{
    return int(std::floor(value + 0.5));
}

static ui::Color panelBackdrop(ui::Color wallpaper)
{
    const auto channel = [](uint8_t value) {
        const double dimmed = value * (1 - kDimmer.a / 255.0);
        return uint8_t(std::lround(std::lerp(dimmed, 255.0, kPanelTint.a / 255.0)));
    };
    return {channel(wallpaper.r), channel(wallpaper.g), channel(wallpaper.b), 255};
}

class LaunchpadFolderView::NameField final : public ui::TextField
{
public:
    explicit NameField(LaunchpadFolderView *owner)
        : m_owner(owner)
    {
        setFrameVisible(false);
        setHorizontallyCentered(true);
        setTextColor(kWhite);
        setSelectByMouse(true);
        setMaximumLength(64);
    }

    std::string original;

protected:
    void focusIn(ui::FocusReason reason) override
    {
        ui::TextField::focusIn(reason);
        m_owner->select({});
    }

    void focusOut() override
    {
        ui::TextField::focusOut();
        m_owner->commitName();
    }
    bool keyPress(const ui::KeyEvent &event) override
    {
        switch (event.key) {
        case ui::key::Escape:
            setText(original);
            m_owner->dismiss();
            return true;
        case ui::key::Return:
        case ui::key::KeypadEnter:
            m_owner->commitName();
            m_owner->m_view->setFocus();
            return true;
        default:
            return ui::TextField::keyPress(event);
        }
    }

private:
    LaunchpadFolderView *m_owner;
};

class LaunchpadFolderView::Panel final : public ui::View
{
public:
    explicit Panel(LaunchpadFolderView *owner)
        : m_owner(owner)
    {
        setName("launchpad-folder-panel");
    }

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent &event) override
    {
        if (m_owner->m_name->hasFocus())
            m_owner->m_view->setFocus();
        if (event.button == ui::MouseButton::Left)
            m_owner->panelPressed(event.position);
    }
    void pointerMove(const ui::PointerEvent &event) override { m_owner->panelMoved(event.position); }
    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (event.button == ui::MouseButton::Left)
            m_owner->panelReleased(event.position);
    }

    void paint(ui::Painter &painter) override
    {
        painter.drawRoundedRect(localRect(),
                                {double(jsRound(m_owner->m_metrics.iconSize * 0.3)), 0, ui::Corners::Continuous},
                                kPanelTint);
    }

private:
    LaunchpadFolderView *m_owner;
};

LaunchpadFolderView::LaunchpadFolderView(LaunchpadView *view, LaunchpadModel &model, ApplicationBadges &badges,
                                         LaunchpadWallpaper &wallpaper)
    : m_view(view)
    , m_model(model)
    , m_badges(badges)
    , m_wallpaper(wallpaper)
    , m_wheelReset(core::mainLoop())
{
    setName("launchpad-folder");
    // Layered, so the folder goes above the pages' own layers.
    setLayered(true);
    setVisible(false);
    m_wallpaperChanged = m_wallpaper.changed.connect([this] {
        const ui::Color backdrop = panelBackdrop(m_wallpaper.backdropColor());
        for (const auto &[id, cell] : m_cells)
            cell->setBackdrop(backdrop);
        requestPaint();
    });
    m_panel = addChild<Panel>(this);
    m_name = addChild<NameField>(this);
    m_grid = m_panel->addChild<ui::View>();
    m_grid->setClipsChildren(true);
    m_indicator = addChild<LaunchpadPageIndicator>();
    m_indicator->onPick = [this](int page) { goToPage(page); };
    m_wheelReset.setSingleShot(true);
    m_wheelReset.setInterval(std::chrono::milliseconds(250));
    m_wheelReset.onTimeout = [this] { m_wheelAccumulated = 0; };
}

LaunchpadFolderView::~LaunchpadFolderView()
{
    *m_alive = false;
    m_scroller.reset();
}

void LaunchpadFolderView::setMetrics(const LaunchpadMetrics &metrics)
{
    if (metrics == m_metrics)
        return;
    m_metrics = metrics;
    if (m_currentPage >= pageTotal())
        setCurrentPage(pageTotal() - 1, false);
    if (selectedIndex() < 0)
        select({});
    m_name->setFontSize(nameFontSize());
    m_indicator->setDotSize(metrics.indicatorDotSize);
    for (const auto &[id, cell] : m_cells)
        cell->setMetrics(metrics);
    requestLayout();
}

void LaunchpadFolderView::open(const std::string &folder, bool animate, ui::RectF from)
{
    if (!m_folder.empty())
        close();
    m_folder = folder;
    m_detached = false;
    m_from = from;
    resetPages();
    setVisible(true);
    sync();
    setProgress(0);
    m_fade.start(animate ? window() : nullptr, 0, 1, kOpenDuration, easing::outCubic,
                 [this](double value) { setProgress(value); });
}

void LaunchpadFolderView::dismiss()
{
    if (!isOpen())
        return;
    const bool focused = m_name->hasFocus();
    commitName();
    m_closing = true;
    setEnabled(false);
    if (focused)
        m_view->setFocus();
    const int serial = ++m_closeSerial;
    std::weak_ptr<bool> alive = m_alive;
    m_fade.start(window(), m_progress, 0, kCloseDuration, easing::outCubic, [this, alive, serial](double value) {
        setProgress(value);
        if (value > 0)
            return;
        // Not from within the animation's own update.
        core::mainLoop()->post([this, alive, serial] {
            if (!alive.expired() && m_closing && serial == m_closeSerial)
                close();
        });
    });
}

void LaunchpadFolderView::setProgress(double progress)
{
    m_progress = progress;
    setOpacity(progress);
    const ui::RectF panel = panelRect();
    if (panel.width <= 0)
        return;
    const double start = m_from.width > 0 ? m_from.width / panel.width : 0.9;
    ui::PointF translation;
    if (m_from.width > 0) {
        translation = {(m_from.x + m_from.width / 2 - (panel.x + panel.width / 2)) * (1 - progress),
                       (m_from.y + m_from.height / 2 - (panel.y + panel.height / 2)) * (1 - progress)};
    }
    m_panel->setTransform({translation, start + (1 - start) * progress});
}

void LaunchpadFolderView::close()
{
    if (m_folder.empty())
        return;
    const bool focused = m_name->hasFocus();
    commitName();
    m_folder.clear();
    m_detached = false;
    m_selectedId.clear();
    m_order.clear();
    for (const auto &[id, cell] : m_cells)
        retire(cell->parent()->takeChild(cell));
    m_cells.clear();
    m_fade.stop();
    resetPages();
    m_closing = false;
    setEnabled(true);
    m_from = {};
    setProgress(1);
    setVisible(false);
    if (focused)
        m_view->setFocus();
}

void LaunchpadFolderView::detach()
{
    if (m_folder.empty())
        return;
    commitName();
    m_detached = true;
    setVisible(false);
}

void LaunchpadFolderView::sync()
{
    if (m_folder.empty() || m_detached)
        return;
    const LaunchpadItem *folder = m_model.visibleItem(m_folder);
    if (!folder || !folder->isFolder()) {
        close();
        return;
    }
    if (!m_name->hasFocus()) {
        m_name->setText(folder->name);
        m_name->original = folder->name;
    }

    std::set<std::string> present;
    m_order.clear();
    const bool animate = m_view->animatesReorder();
    const ui::Color backdrop = panelBackdrop(m_wallpaper.backdropColor());
    for (size_t i = 0; i < folder->children.size(); ++i) {
        const LaunchpadItem &item = folder->children[i];
        present.insert(item.id);
        m_order.push_back(item.id);
        LaunchpadCell *cell = this->cell(item.id);
        const bool placed = cell != nullptr;
        if (!cell) {
            cell = m_grid->addChild<LaunchpadCell>(m_view, item.id);
            m_cells[item.id] = cell;
        }
        cell->setItem(item);
        cell->setCount(m_badges.count(item.id));
        cell->setMetrics(m_metrics);
        cell->setBackdrop(backdrop);
        cell->setSlot(0, int(i));
        cell->setDragging(item.id == m_view->draggedId());
        cell->moveTo(slotPosition(int(i)), animate && placed);
    }
    for (auto it = m_cells.begin(); it != m_cells.end();) {
        if (present.count(it->first)) {
            ++it;
            continue;
        }
        retire(it->second->parent()->takeChild(it->second));
        it = m_cells.erase(it);
    }
    if (m_currentPage >= pageTotal()) {
        m_slide.stop();
        m_currentPage = pageTotal() - 1;
        setContentX(m_currentPage * panelRect().width);
    }
    if (selectedIndex() < 0)
        select({});
    m_indicator->setDots(pageTotal(), m_currentPage, m_view->animatesReorder());
    requestLayout();
    requestPaint();
}

void LaunchpadFolderView::select(const std::string &id)
{
    if (id == m_selectedId)
        return;
    if (LaunchpadCell *previous = cell(m_selectedId))
        previous->setSelected(false);
    m_selectedId = id;
    if (LaunchpadCell *current = cell(m_selectedId))
        current->setSelected(true);
}

int LaunchpadFolderView::selectedIndex() const
{
    if (m_selectedId.empty())
        return -1;
    const auto it = std::find(m_order.begin(), m_order.end(), m_selectedId);
    const int index = int(it - m_order.begin());
    return it != m_order.end() && index / pageSize() == m_currentPage ? index : -1;
}

void LaunchpadFolderView::moveSelection(LaunchpadDirection direction)
{
    if (!isOpen() || m_name->hasFocus())
        return;
    const int next = moveLaunchpadSelection(selectedIndex(), m_currentPage, int(m_order.size()), columns(),
                                            pageSize(), direction);
    if (next < 0)
        return;
    goToPage(next / pageSize());
    select(m_order[size_t(next)]);
}

void LaunchpadFolderView::launchSelected()
{
    if (!isOpen() || m_name->hasFocus() || selectedIndex() < 0)
        return;
    const std::string id = m_selectedId;
    m_model.launch(id);
}

void LaunchpadFolderView::editName()
{
    if (!isOpen())
        return;
    m_name->setFocus();
    m_name->selectAll();
}

ui::TextField *LaunchpadFolderView::nameField() const
{
    return m_name;
}

void LaunchpadFolderView::commitName()
{
    if (m_folder.empty())
        return;
    const std::string name(base::strings::trimmed(m_name->text()));
    if (name.empty()) {
        m_name->setText(m_name->original);
        return;
    }
    m_name->original = name;
    m_model.renameFolder(m_folder, name);
}

LaunchpadCell *LaunchpadFolderView::cell(const std::string &id) const
{
    const auto it = m_cells.find(id);
    return it != m_cells.end() ? it->second : nullptr;
}

int LaunchpadFolderView::columns() const
{
    return std::clamp(m_metrics.columns, 1, kMaximumColumns);
}

int LaunchpadFolderView::visibleRows() const
{
    const int rows = std::max(1, (int(m_order.size()) + columns() - 1) / columns());
    return std::clamp(rows, 1, std::max(1, m_metrics.rows - 1));
}

int LaunchpadFolderView::pageSize() const
{
    return columns() * visibleRows();
}

int LaunchpadFolderView::pageTotal() const
{
    return std::max(1, (int(m_order.size()) + pageSize() - 1) / pageSize());
}

double LaunchpadFolderView::padding() const
{
    return m_metrics.cellSpacing;
}

double LaunchpadFolderView::nameGap() const
{
    return 4 * m_metrics.cellSpacing;
}

double LaunchpadFolderView::indicatorGap() const
{
    return 3 * m_metrics.cellSpacing;
}

double LaunchpadFolderView::indicatorHeight() const
{
    return pageTotal() > 1 ? indicatorGap() + m_metrics.indicatorDotSize + LaunchpadPageIndicator::kPadding : 0;
}

int LaunchpadFolderView::nameFontSize() const
{
    return jsRound(m_metrics.labelPixelSize * kNameScale);
}

double LaunchpadFolderView::nameHeight() const
{
    return jsRound(nameFontSize() * 1.6);
}

double LaunchpadFolderView::titleHeight() const
{
    return m_name->baseline() + nameGap();
}

ui::RectF LaunchpadFolderView::panelRect() const
{
    const double width = columns() * m_metrics.cellWidth + 2 * padding();
    const double height = visibleRows() * m_metrics.cellHeight + 2 * padding();
    const base::Rect grid = m_metrics.gridArea;
    const double group = titleHeight() + height + indicatorHeight();
    return {double(grid.x() + jsRound((grid.width() - width) / 2)),
            double(grid.y() + jsRound((grid.height() - group) / 2)) + titleHeight(), width, height};
}

ui::RectF LaunchpadFolderView::gridRect() const
{
    const ui::RectF panel = m_panel->geometry();
    return {panel.x + padding(), panel.y + padding(), double(columns() * m_metrics.cellWidth),
            double(visibleRows() * m_metrics.cellHeight)};
}

ui::RectF LaunchpadFolderView::cellRect(int index) const
{
    if (index < 0)
        return {};
    const ui::RectF panel = m_panel->geometry();
    const ui::PointF slot = slotPosition(index);
    return {panel.x + slot.x, panel.y + slot.y, double(m_metrics.cellWidth), double(m_metrics.cellHeight)};
}

int LaunchpadFolderView::indexAt(ui::PointF position) const
{
    const ui::RectF grid = gridRect();
    const double x = position.x + m_contentX - m_currentPage * m_panel->geometry().width;
    if (x < grid.x || x >= grid.right() || position.y < grid.y || position.y >= grid.bottom())
        return -1;
    const int column = int((x - grid.x) / m_metrics.cellWidth);
    const int row = int((position.y - grid.y) / m_metrics.cellHeight);
    const int index = m_currentPage * pageSize() + row * columns() + column;
    return column < columns() && index < int(m_order.size()) ? index : -1;
}

int LaunchpadFolderView::edgeAt(ui::PointF position) const
{
    const ui::RectF panel = panelRect();
    if (!panel.contains(position))
        return 0;
    const double side = padding() + (m_metrics.cellWidth - m_metrics.iconSize) / 2.0;
    if (position.x < panel.x + side)
        return m_currentPage > 0 ? -1 : 0;
    if (position.x >= panel.right() - side)
        return m_currentPage < pageTotal() - 1 ? 1 : 0;
    return 0;
}

std::vector<ui::PointF> LaunchpadFolderView::indicatorDots() const
{
    std::vector<ui::PointF> dots;
    const ui::RectF bounds = m_indicator->geometry();
    for (int i = 0; i < pageTotal(); ++i) {
        const ui::RectF dot = m_indicator->dotRect(i);
        dots.push_back({bounds.x + dot.x + dot.width / 2, bounds.y + dot.y + dot.height / 2});
    }
    return dots;
}

void LaunchpadFolderView::layout()
{
    m_name->setGeometry({0, 0, double(m_metrics.searchFieldWidth), nameHeight()});
    const ui::RectF panel = panelRect();
    const double nameWidth = std::min(panel.width, double(m_metrics.searchFieldWidth));
    m_panel->setGeometry(panel);
    m_name->setGeometry({panel.x + jsRound((panel.width - nameWidth) / 2), panel.y - titleHeight(), nameWidth,
                         nameHeight()});
    m_grid->setGeometry({0, 0, panel.width, panel.height});
    m_indicator->setDots(pageTotal(), m_currentPage, false);
    const ui::SizeF dots = m_indicator->implicitSize();
    m_indicator->setGeometry({panel.x + jsRound((panel.width - dots.width) / 2),
                              panel.bottom() + indicatorGap() - LaunchpadPageIndicator::kPadding, dots.width, dots.height});
    if (!m_slide.isRunning() && !m_swiping && !m_flicking)
        m_contentX = m_currentPage * panel.width;
    placeCells();
    setProgress(m_progress);
}

ui::PointF LaunchpadFolderView::slotPosition(int index) const
{
    const int page = index / pageSize();
    const int slot = index % pageSize();
    return {padding() + page * panelRect().width - m_contentX + (slot % columns()) * m_metrics.cellWidth,
            padding() + (slot / columns()) * m_metrics.cellHeight};
}

void LaunchpadFolderView::placeCells()
{
    const double width = panelRect().width;
    for (size_t i = 0; i < m_order.size(); ++i) {
        LaunchpadCell *cell = this->cell(m_order[i]);
        if (!cell)
            continue;
        const ui::PointF slot = slotPosition(int(i));
        cell->setVisible(slot.x > -m_metrics.cellWidth && slot.x < width);
        // A layout must not cut a running reorder animation short.
        cell->moveTo(slot, cell->isMoving());
    }
}

void LaunchpadFolderView::setContentX(double x)
{
    if (x == m_contentX)
        return;
    m_contentX = x;
    placeCells();
}

int LaunchpadFolderView::nearestPage() const
{
    const double width = panelRect().width;
    if (width <= 0)
        return 0;
    return std::clamp(int(std::lround(m_contentX / width)), 0, pageTotal() - 1);
}

void LaunchpadFolderView::setCurrentPage(int page, bool slide)
{
    page = std::clamp(page, 0, pageTotal() - 1);
    if (page != m_currentPage)
        select({});
    m_currentPage = page;
    m_indicator->setDots(pageTotal(), m_currentPage, slide);
    const double x = m_currentPage * panelRect().width;
    if (slide) {
        m_slide.start(window(), m_contentX, x, kSlideDuration, easing::inOutQuad,
                      [this](double value) { setContentX(value); });
    } else {
        m_slide.stop();
        setContentX(x);
    }
}

void LaunchpadFolderView::goToPage(int page)
{
    if (!isOpen() || page < 0 || page >= pageTotal() || page == m_currentPage)
        return;
    if (m_scroller)
        m_scroller->cancel(false);
    m_swiping = false;
    setCurrentPage(page, true);
}

void LaunchpadFolderView::resetPages()
{
    if (m_scroller)
        m_scroller->cancel(false);
    m_slide.stop();
    m_swiping = false;
    m_panelPressed = false;
    m_flicking = false;
    m_wheelAccumulated = 0;
    m_currentPage = 0;
    m_contentX = 0;
}

ui::Scroller::Axis LaunchpadFolderView::horizontalAxis() const
{
    const double width = panelRect().width;
    return {0, (pageTotal() - 1) * width, width, pageTotal() > 1};
}

ui::Scroller::Axis LaunchpadFolderView::verticalAxis() const
{
    return {};
}

ui::PointF LaunchpadFolderView::position() const
{
    return {m_contentX, 0};
}

void LaunchpadFolderView::applyPosition(ui::PointF position)
{
    setContentX(position.x);
}

void LaunchpadFolderView::movingChanged(bool moving)
{
    if (moving) {
        m_slide.stop();
        m_swiping = true;
    } else if (m_swiping) {
        m_swiping = false;
        setCurrentPage(nearestPage(), false);
    }
}

void LaunchpadFolderView::panelPressed(ui::PointF position)
{
    m_panelPressed = true;
    m_flicking = false;
    m_pressPosition = position;
    m_pressContentX = m_contentX;
    m_flickSamples.clear();
}

void LaunchpadFolderView::panelMoved(ui::PointF position)
{
    if (!m_panelPressed || pageTotal() < 2)
        return;
    const double dx = position.x - m_pressPosition.x;
    if (!m_flicking) {
        if (std::abs(dx) < kFlickThreshold)
            return;
        m_flicking = true;
        if (m_scroller)
            m_scroller->cancel(false);
        m_slide.stop();
        m_pressContentX = m_contentX + dx;
    }
    double x = m_pressContentX - dx;
    const double maximum = (pageTotal() - 1) * panelRect().width;
    if (x < 0)
        x /= 2;
    else if (x > maximum)
        x = maximum + (x - maximum) / 2;
    setContentX(x);
    const auto now = std::chrono::steady_clock::now();
    m_flickSamples.push_back({now, position.x});
    while (m_flickSamples.size() > 2 && now - m_flickSamples.front().first > std::chrono::milliseconds(100))
        m_flickSamples.erase(m_flickSamples.begin());
}

void LaunchpadFolderView::panelReleased(ui::PointF position)
{
    if (!m_panelPressed)
        return;
    m_panelPressed = false;
    if (!m_flicking)
        return;
    m_flicking = false;
    double velocity = 0;
    if (m_flickSamples.size() >= 2) {
        const auto &[t0, x0] = m_flickSamples.front();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (seconds > 0)
            velocity = (position.x - x0) / seconds;
    }
    int page = nearestPage();
    const int from = std::clamp(int(std::lround(m_pressContentX / std::max(1.0, panelRect().width))), 0,
                                pageTotal() - 1);
    if (std::abs(velocity) > kFlickVelocity)
        page = velocity < 0 ? from + 1 : from - 1;
    setCurrentPage(std::clamp(page, from - 1, from + 1), true);
}

void LaunchpadFolderView::handleWheel(const ui::ScrollEvent &event)
{
    const double delta = event.value120Y != 0 ? -event.value120Y : -event.value120X;
    if (delta == 0)
        return;
    m_wheelReset.start();
    if (m_slide.isRunning() || m_swiping || m_flicking) {
        m_wheelAccumulated = 0;
        return;
    }
    if ((m_wheelAccumulated > 0) != (delta > 0))
        m_wheelAccumulated = 0;
    m_wheelAccumulated += delta;
    if (std::abs(m_wheelAccumulated) < 120)
        return;
    m_wheelAccumulated = 0;
    goToPage(m_currentPage + (delta > 0 ? -1 : 1));
}

void LaunchpadFolderView::paint(ui::Painter &painter)
{
    const ui::RectF bounds = localRect();
    m_wallpaper.paint(painter, bounds);
    painter.fillRect(bounds, kDimmer);
}

void LaunchpadFolderView::pointerPress(const ui::PointerEvent &event)
{
    if (!panelRect().contains(event.position))
        dismiss();
}

bool LaunchpadFolderView::scroll(const ui::ScrollEvent &event)
{
    if (event.precise || event.stop) {
        if (!m_scroller && window()) {
            m_scroller = std::make_unique<ui::Scroller>(window(), static_cast<ui::Scroller::Target *>(this));
            m_scroller->setPaged(true);
        }
        if (m_scroller && isOpen())
            m_scroller->handleScroll(event);
        return true;
    }
    if (isOpen())
        handleWheel(event);
    return true;
}

void LaunchpadFolderView::retire(std::unique_ptr<ui::View> view)
{
    if (!view)
        return;
    m_retired.push_back(std::move(view));
    std::weak_ptr<bool> alive = m_alive;
    core::mainLoop()->post([this, alive] {
        if (!alive.expired())
            m_retired.clear();
    });
}

} // namespace cutefish::shell
