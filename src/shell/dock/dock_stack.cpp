// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_stack.h"

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "base/transform.h"
#include "base/url.h"
#include "core/main_loop.h"
#include "shell/common/file_theme_icon.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_presentation.h"
#include "shell/dock/dock_stack_fan.h"
#include "shell/dock/dock_window.h"
#include "shell/dock/folder_thumbnails.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "ui/animation.h"
#include "ui/bitmap.h"
#include "ui/drag.h"
#include "ui/embedded_window.h"
#include "ui/event.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/scroll_view.h"
#include "ui/theme.h"
#include "ui/window.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace {

constexpr double kFanGap = 8;
constexpr double kFanMargin = 8;
constexpr double kGridIconSize = 64;
constexpr double kGridGap = 6;
constexpr double kGridRadius = 18;
constexpr double kScreenMargin = 8;
constexpr size_t kMostCells = 400;
constexpr std::chrono::milliseconds kDismissedFor {350};

} // namespace

// One of the grid's cells: a picture or an icon over a name.
class DockStack::Cell final : public ui::View
{
public:
    Cell(DockStack *stack, size_t index)
        : m_stack(stack)
        , m_index(index)
    {
        const Entry &entry = stack->m_entries[index];
        if (!entry.opener)
            m_icon = addChild<FileThemeIcon>(entry.iconName, kGridIconSize);
        m_name = addChild<ui::Label>(entry.name);
        m_name->setFontSize(12);
        m_name->setElide(ui::Label::Elide::Middle);
        m_name->setTextAlignment(ui::Label::TextAlignment::Center);
        pictureChanged();
    }

    void pictureChanged()
    {
        if (m_icon)
            m_icon->setVisible(!m_stack->m_entries[m_index].image);
        requestPaint();
    }

    void setSelected(bool selected)
    {
        if (selected == m_selected)
            return;
        m_selected = selected;
        requestPaint();
    }

    bool acceptsPointer() const override { return true; }

protected:
    ui::RectF iconBox() const
    {
        return {std::round((localRect().width - kGridIconSize) / 2), kGridGap, kGridIconSize, kGridIconSize};
    }

    void layout() override
    {
        const ui::RectF bounds = localRect();
        if (m_icon)
            m_icon->setGeometry(iconBox());
        const double top = kGridGap + kGridIconSize + kGridGap;
        m_name->setGeometry({2, top, bounds.width - 4, std::min(bounds.height - top, m_name->sizeHint().height)});
    }

    void paint(ui::Painter &painter) override
    {
        const ui::Theme &theme = ui::Theme::current();
        if (m_selected) {
            ui::Color fill = theme.text;
            fill.a = 30;
            painter.drawSmoothRectangle(localRect().adjusted(2, 1, -2, -1), theme.bigRadius, fill);
        }
        const Entry &entry = m_stack->m_entries[m_index];
        if (entry.opener) {
            ui::Color rim = theme.text;
            rim.a = 170;
            paintOpener(painter, iconBox().adjusted(4, 4, -4, -4), theme.text, ui::Color {0, 0, 0, 0}, rim);
        } else if (entry.image) {
            paintPicture(painter, *entry.image, iconBox());
        }
    }

    void pointerPress(const ui::PointerEvent &event) override
    {
        m_pressed = true;
        m_pressedAt = event.position;
    }

    void pointerMove(const ui::PointerEvent &event) override
    {
        if (!m_pressed || !m_stack->canDrag(m_index) || !pulled(m_pressedAt, event.position))
            return;
        m_pressed = false;
        m_stack->drag(m_index, this);
    }

    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (std::exchange(m_pressed, false) && event.button == ui::MouseButton::Left
            && localRect().contains(event.position))
            m_stack->activate(m_index);
    }

private:
    DockStack *m_stack;
    const size_t m_index;
    FileThemeIcon *m_icon = nullptr;
    ui::Label *m_name = nullptr;
    bool m_selected = false;
    bool m_pressed = false;
    ui::PointF m_pressedAt;
};

// A press on nothing sends the entries back, as one outside the popup does.
class DockStack::Content final : public ui::View
{
public:
    explicit Content(DockStack *stack)
        : m_stack(stack)
    {
    }

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent &) override { m_stack->closeSoon(); }

private:
    DockStack *m_stack;
};

namespace {

// The grid's bubble: the folder's name over a hairline, the cells under it.
class GridBody final : public ui::View
{
public:
    bool acceptsPointer() const override { return true; }

    // The hairline under the title, there while cells are scrolled under it.
    void setLined(bool lined)
    {
        if (lined == std::exchange(m_lined, lined))
            return;
        requestPaint();
    }

protected:
    void paint(ui::Painter &painter) override
    {
        if (!m_lined)
            return;
        ui::Color line = ui::Theme::current().text;
        line.a = 28;
        painter.drawLine({0, GridLayout::kHeaderHeight}, {localRect().width, GridLayout::kHeaderHeight}, line, 1);
    }

    void pointerPress(const ui::PointerEvent &) override {}

private:
    bool m_lined = false;
};

// The grid's cells, as tall as its rows.
class GridCells final : public ui::View
{
public:
    explicit GridCells(GridLayout layout)
        : m_layout(layout)
    {
    }

    double heightForWidth(double) const override { return m_layout.rows * GridLayout::kCellHeight; }
    ui::SizeF sizeHint() const override { return {m_layout.size.width, heightForWidth(0)}; }

    // Once; the scroll view cannot scroll before it knows their height.
    std::function<void()> onLaidOut;

protected:
    void layout() override
    {
        if (const std::function<void()> laidOut = std::exchange(onLaidOut, nullptr))
            laidOut();
    }

private:
    GridLayout m_layout;
};

} // namespace

DockStack::DockStack(DockWindow *dock, Shell *shell, FolderThumbnails *thumbnails)
    : m_dock(dock)
    , m_shell(shell)
    , m_thumbnails(thumbnails)
{
}

DockStack::~DockStack()
{
    *m_alive = false;
    destroy();
}

ShellWindow *DockStack::popup() const
{
    return m_window ? m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_window.get())) : nullptr;
}

bool DockStack::wasJustDismissed(const std::string &path) const
{
    return path == m_dismissedPath && std::chrono::steady_clock::now() - m_dismissedAt < kDismissedFor;
}

void DockStack::closeSoon()
{
    // Not from inside the window's own event.
    core::mainLoop()->post([this, alive = m_alive] {
        if (*alive)
            close();
    });
}

void DockStack::destroy()
{
    if (!m_window)
        return;
    m_animation.reset();
    m_cells.clear();
    m_content = nullptr;
    m_fan = nullptr;
    m_body = nullptr;
    m_scroll = nullptr;
    m_selected = -1;
    m_fanGlass = {};
    m_fanGlassShown = false;
    m_window->hide();
    m_window.reset();
    m_entries.clear();
    m_listed.clear();
    m_dragging = false;
    m_closing = false;
    m_progress = 0;
}

void DockStack::open(const DockFolder &folder, DockFolder::View view, const Anchor &anchor)
{
    if (m_window) {
        const std::string previous = m_path;
        destroy();
        if (onClosed)
            onClosed(previous);
    }
    m_path = folder.path;
    m_view = view == DockFolder::View::Grid ? DockFolder::View::Grid : DockFolder::View::Fan;
    m_anchor = anchor;
    build(folder);
    if (!m_window)
        return;
    m_progress = 0;
    present();
    animate(1, m_view == DockFolder::View::Fan ? kFanOpen : kGridOpen);
}

void DockStack::update(const DockFolder &folder)
{
    if (!m_window || m_closing)
        return;
    if (showsSame(folder.entries)) {
        // Only the files' contents changed: a press under way goes on.
        if (folder.entries != m_listed) {
            m_listed = folder.entries;
            for (size_t i = 0; i < m_entries.size(); ++i) {
                if (!m_entries[i].opener)
                    m_entries[i].modified = m_listed[i].modified;
            }
            m_thumbnails->request({m_listed.begin(), m_listed.begin() + long(m_entries.size() - 1)});
            picturesChanged();
        }
        return;
    }
    const double progress = m_progress;
    const ui::PointF scrolled = m_scroll ? m_scroll->scrollPosition() : ui::PointF {};
    const std::string selected = m_selected >= 0 ? m_entries[size_t(m_selected)].path : std::string();
    destroy();
    build(folder);
    if (!m_window) {
        if (onClosed)
            onClosed(m_path);
        return;
    }
    m_progress = progress;
    present();
    if (m_scroll && scrolled.y > 0) {
        static_cast<GridCells *>(m_scroll->contentView())->onLaidOut = [this, scrolled] {
            m_scroll->setScrollPosition(scrolled);
        };
    }
    for (size_t i = 0; !selected.empty() && i < m_entries.size(); ++i) {
        if (m_entries[i].path == selected)
            select(int(i));
    }
    if (progress < 1) {
        const std::chrono::milliseconds whole = m_view == DockFolder::View::Fan ? kFanOpen : kGridOpen;
        animate(1, std::chrono::milliseconds(std::lround(double(whole.count()) * (1 - progress))));
    }
}

bool DockStack::showsSame(const std::vector<FolderEntry> &entries) const
{
    return std::equal(entries.begin(), entries.end(), m_listed.begin(), m_listed.end(),
                      [](const FolderEntry &a, const FolderEntry &b) {
                          return a.path == b.path && a.iconName == b.iconName && a.directory == b.directory;
                      });
}

void DockStack::present()
{
    apply();
    m_window->show();
    apply();
    // A press outside leaves the popup up for its way back.
    if (ShellWindow *window = popup())
        window->onDismissed = m_window->onCloseRequested;
}

void DockStack::close(bool animated)
{
    if (!m_window || (m_closing && animated))
        return;
    if (!animated) {
        const std::string path = m_path;
        destroy();
        if (onClosed)
            onClosed(path);
        return;
    }
    m_closing = true;
    const auto letThrough = [this] {
        if (ShellWindow *window = popup(); window && m_closing)
            window->setAcceptsInput(false);
    };
    if (!m_dragging) {
        letThrough();
    } else {
        // Only once the drag has begun, which needs the press the popup holds.
        // What is behind the popup takes the drop.
        core::mainLoop()->post([alive = m_alive, letThrough] {
            if (*alive)
                letThrough();
        });
    }
    animate(0, m_view == DockFolder::View::Fan ? kFanClose : kGridClose);
}

void DockStack::animate(double to, std::chrono::milliseconds duration)
{
    m_from = m_progress;
    m_to = to;
    if (!m_dock->applicationPresentation()->animationsEnabled()) {
        m_progress = to;
        apply();
        if (to == 0)
            gone();
        return;
    }
    m_animation = std::make_unique<ui::Animation>(m_window.get());
    m_animation->setDuration(duration);
    m_animation->setEasing(ui::Animation::Easing::Linear);
    m_animation->onUpdate = [this](double value) {
        m_progress = m_from + (m_to - m_from) * value;
        apply();
    };
    m_animation->onFinished = [this] {
        m_progress = m_to;
        apply();
        if (m_to != 0)
            return;
        // Not from inside the window's own frame.
        core::mainLoop()->post([this, alive = m_alive] {
            if (*alive && m_closing)
                gone();
        });
    };
    m_animation->start();
}

void DockStack::build(const DockFolder &folder)
{
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return;
    const base::Rect dock = m_dock->window()->geometry();
    base::Rect area = m_shell->workArea(*output);
    area.translate(-dock.x(), -dock.y());
    const ui::RectF available {double(area.x()), double(area.y()), double(area.width()), double(area.height())};

    ui::PopupPlacement placement;
    placement.anchorRect = {0, 0, 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    m_window = ui::Window::createPopup(m_dock->window()->window(), placement, true);

    m_listed = folder.entries;
    if (m_view == DockFolder::View::Fan)
        buildFan(folder, available);
    else
        buildGrid(folder, available);

    m_window->onCloseRequested = [this] {
        m_dismissedPath = m_path;
        m_dismissedAt = std::chrono::steady_clock::now();
        closeSoon();
    };
    m_window->addShortcut(ui::NoModifier, ui::key::Escape, [this] { closeSoon(); });
    const bool fan = m_view == DockFolder::View::Fan;
    const int step = fan ? 1 : std::max(1, m_gridLayout.columns);
    m_window->addShortcut(ui::NoModifier, ui::key::Up, [this, fan, step] { select(m_selected + (fan ? 1 : -step)); });
    m_window->addShortcut(ui::NoModifier, ui::key::Down, [this, fan, step] { select(m_selected + (fan ? -1 : step)); });
    if (!fan) {
        m_window->addShortcut(ui::NoModifier, ui::key::Left, [this] { select(m_selected - 1); });
        m_window->addShortcut(ui::NoModifier, ui::key::Right, [this] { select(m_selected + 1); });
    }
    m_window->addShortcut(ui::NoModifier, ui::key::Return, [this] {
        if (m_selected >= 0 && m_selected < int(m_entries.size()))
            activate(size_t(m_selected));
    });
}

void DockStack::findPictures()
{
    for (Entry &entry : m_entries) {
        if (entry.opener || entry.directory)
            continue;
        // One shown already stays until another replaces it.
        if (std::shared_ptr<const ui::Image> picture = m_thumbnails->find(entry.path, entry.modified))
            entry.image = std::move(picture);
    }
}

void DockStack::picturesChanged()
{
    if (!m_window)
        return;
    findPictures();
    if (m_fan)
        m_fan->requestPaint();
    for (Cell *cell : m_cells)
        cell->pictureChanged();
}

void DockStack::buildFan(const DockFolder &folder, const ui::RectF &available)
{
    const ui::PointF centre {m_anchor.icon.x + m_anchor.icon.width / 2, m_anchor.icon.y + m_anchor.icon.height / 2};
    m_fanStart = std::round(std::clamp(m_anchor.icon.width, FanLayout::kIconSize, 160.0));
    const double rise = centre.y - m_anchor.farSide + kFanGap;
    const int capacity = FanLayout::capacity(m_anchor.farSide - kFanGap - available.y - kScreenMargin);
    const size_t shown =
            std::min(folder.entries.size(), size_t(std::clamp(capacity - 1, 0, FanLayout::kMostEntries)));

    std::vector<FolderEntry> wanted(folder.entries.begin(), folder.entries.begin() + long(shown));
    m_thumbnails->request(wanted);
    for (const FolderEntry &entry : wanted)
        m_entries.push_back({entry.name, entry.path, entry.iconName, entry.directory, false, entry.modified, nullptr});
    const std::string more = folder.entries.size() > shown
            ? i18n::format(tr("{count} More in Files"),
                           {{"count", std::to_string(folder.entries.size() - shown)}})
            : std::string(tr("Open in Files"));
    m_entries.push_back({more, folder.path, folder.iconName, true, true, 0, nullptr});
    findPictures();

    auto fan = std::make_unique<Fan>(this);
    m_fan = fan.get();
    m_content = m_fan;
    const std::vector<ui::SizeF> pills = m_fan->setEntries(m_entries);
    m_window->setContentView(std::move(fan));

    m_fanLayout = FanLayout::make(pills, rise, false);
    m_mirrored = centre.x + m_fanLayout.bounds.right() + kFanMargin > available.right() - kScreenMargin;
    if (m_mirrored)
        m_fanLayout = FanLayout::make(pills, rise, true);

    ui::RectF bounds = m_fanLayout.bounds;
    // Room for the pile over the dock icon too.
    const double pile = m_fanStart / 2;
    const double left = std::min(bounds.x, -pile);
    const double right = std::max(bounds.right(), pile);
    bounds = {left, bounds.y, right - left, std::max(bounds.bottom(), pile) - bounds.y};
    m_origin = {std::ceil(kFanMargin - bounds.x), std::ceil(kFanMargin - bounds.y)};
    const ui::SizeF size {std::ceil(bounds.width + 2 * kFanMargin), std::ceil(bounds.height + kFanMargin)};
    m_content->setGeometry({0, 0, size.width, size.height});
    m_window->resize(size);
    ui::PopupPlacement placement;
    placement.anchorRect = {std::round(centre.x - m_origin.x), std::round(centre.y - m_origin.y), 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    m_window->setPopupPlacement(placement);

    // The names' glass, each pill turned with its row.
    m_fanGlass = {};
    for (const FanLayout::Row &row : m_fanLayout.rows) {
        ui::Path pill;
        pill.addRoundedRect(row.label, row.label.height / 2, row.label.height / 2);
        m_fanGlass.addPath(pill.transformed(
                base::AffineTransform::fromRotation(row.angle)
                * base::AffineTransform::fromTranslate(m_origin.x + row.centre.x, m_origin.y + row.centre.y)));
    }

    std::vector<std::string> names;
    for (const Entry &entry : m_entries) {
        if (!entry.opener)
            names.push_back(entry.iconName);
    }
    const double scale = m_window->scale();
    FileThemeIcon::preload(std::move(names), int(m_fanStart), scale, [this, alive = m_alive, scale] {
        if (*alive && m_fan)
            m_fan->drawIcons(m_fanStart, scale);
    });
}

void DockStack::buildGrid(const DockFolder &folder, const ui::RectF &available)
{
    const ui::Theme &theme = ui::Theme::current();
    const DockSettings::Direction direction = m_dock->dock().settings().direction();
    const ui::PointF centre {m_anchor.icon.x + m_anchor.icon.width / 2, m_anchor.icon.y + m_anchor.icon.height / 2};
    const bool bottom = direction == DockSettings::Bottom;
    const bool left = direction == DockSettings::Left;

    const size_t shown = std::min(folder.entries.size(), kMostCells);
    std::vector<FolderEntry> wanted(folder.entries.begin(), folder.entries.begin() + long(shown));
    m_thumbnails->request(wanted);
    for (const FolderEntry &entry : wanted)
        m_entries.push_back({entry.name, entry.path, entry.iconName, entry.directory, false, entry.modified, nullptr});
    const std::string more = folder.entries.size() > shown
            ? i18n::format(tr("{count} More in Files"),
                           {{"count", std::to_string(folder.entries.size() - shown)}})
            : std::string(tr("Open in Files"));
    m_entries.push_back({more, folder.path, folder.iconName, true, true, 0, nullptr});
    findPictures();

    auto content = std::make_unique<Content>(this);
    m_content = content.get();
    m_window->setContentView(std::move(content));

    m_bubble = ui::BubbleShape();
    m_bubble.radius = kGridRadius;
    m_bubble.continuousCorners = true;
    m_bubble.arrowWidth = 22;
    m_bubble.arrowLength = 10;
    m_bubble.arrowEdge = bottom ? ui::BubbleShape::Edge::Bottom
            : left              ? ui::BubbleShape::Edge::Left
                                : ui::BubbleShape::Edge::Right;

    // The tip stops short of the dock.
    const ui::PointF tip = bottom ? ui::PointF {centre.x, m_anchor.farSide - kGridGap}
            : left                ? ui::PointF {m_anchor.farSide + kGridGap, centre.y}
                                  : ui::PointF {m_anchor.farSide - kGridGap, centre.y};
    const ui::SizeF room = bottom
            ? ui::SizeF {available.width - 2 * kScreenMargin,
                         tip.y - available.y - kScreenMargin - m_bubble.arrowLength}
            : ui::SizeF {(left ? available.right() - tip.x : tip.x - available.x) - kScreenMargin
                                 - m_bubble.arrowLength,
                         available.height - 2 * kScreenMargin};
    m_gridLayout = GridLayout::make(int(m_entries.size()), room);
    const GridLayout &layout = m_gridLayout;
    m_bubble.width = layout.size.width + (bottom ? 0 : m_bubble.arrowLength);
    m_bubble.height = layout.size.height + (bottom ? m_bubble.arrowLength : 0);

    const auto within = [](double position, double size, double start, double length) {
        return std::round(
                std::max(start + kScreenMargin, std::min(position - size / 2, start + length - kScreenMargin - size)));
    };
    ui::PointF topLeft;
    if (bottom) {
        topLeft = {within(tip.x, m_bubble.width, available.x, available.width), std::round(tip.y - m_bubble.height)};
        m_bubble.arrowPosition = tip.x - topLeft.x;
        m_origin = {m_bubble.arrowPosition, m_bubble.height};
    } else {
        topLeft = {std::round(left ? tip.x : tip.x - m_bubble.width),
                   within(tip.y, m_bubble.height, available.y, available.height)};
        m_bubble.arrowPosition = tip.y - topLeft.y;
        m_origin = {left ? 0 : m_bubble.width, m_bubble.arrowPosition};
    }

    const ui::RectF body = m_bubble.bodyRect();
    m_body = m_content->addChild<GridBody>();
    m_body->setGeometry(body);
    m_body->setLayered(true);
    ui::Label *title = m_body->addChild<ui::Label>(folder.name);
    title->setFontSize(12);
    title->setElide(ui::Label::Elide::Middle);
    title->setTextAlignment(ui::Label::TextAlignment::Center);
    ui::Color quiet = theme.text;
    quiet.a = 200;
    title->setColor(quiet);
    const double titleHeight = title->sizeHint().height;
    title->setGeometry({GridLayout::kPadding, std::round((GridLayout::kHeaderHeight - titleHeight) / 2),
                        body.width - 2 * GridLayout::kPadding, titleHeight});

    m_scroll = m_body->addChild<ui::ScrollView>();
    m_scroll->setScrollDirections(false, true);
    m_scroll->onScrolled = [this, body = static_cast<GridBody *>(m_body)] {
        body->setLined(m_scroll->scrollPosition().y > 0.5);
    };
    m_scroll->setGeometry({0, GridLayout::kHeaderHeight + 1, body.width,
                           body.height - GridLayout::kHeaderHeight - 1 - GridLayout::kPadding / 2});
    GridCells *cells = m_scroll->setContent<GridCells>(layout);
    for (size_t i = 0; i < m_entries.size(); ++i) {
        Cell *cell = cells->addChild<Cell>(this, i);
        cell->setGeometry(layout.cell(int(i)));
        m_cells.push_back(cell);
    }

    const ui::SizeF size {m_bubble.width, m_bubble.height};
    m_content->setGeometry({0, 0, size.width, size.height});
    m_window->resize(size);
    ui::PopupPlacement placement;
    placement.anchorRect = {topLeft.x, topLeft.y, 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    m_window->setPopupPlacement(placement);
}

ui::RectF DockStack::bounds(size_t index) const
{
    if (index >= m_entries.size())
        return {};
    if (m_view == DockFolder::View::Fan) {
        if (index >= m_fanLayout.rows.size())
            return {};
        const ui::RectF row = m_fanLayout.rows[index].bounds();
        return {row.x + m_origin.x, row.y + m_origin.y, row.width, row.height};
    }
    const ui::RectF body = m_bubble.bodyRect();
    const ui::RectF cell = m_gridLayout.cell(int(index));
    return {cell.x + body.x, cell.y + body.y + GridLayout::kHeaderHeight + 1, cell.width, cell.height};
}

double DockStack::scrolled() const
{
    return m_scroll ? m_scroll->scrollPosition().y : 0;
}

double DockStack::angle(size_t index) const
{
    return m_view == DockFolder::View::Fan && index < m_fanLayout.rows.size() ? m_fanLayout.rows[index].angle : 0;
}

void DockStack::apply()
{
    if (!m_window)
        return;
    if (m_view == DockFolder::View::Fan)
        applyFan();
    else
        applyGrid();
}

// The rows are drawn where the progress puts them; the names' glass comes once
// they rest and goes as they leave, so no frame of the way samples it anew.
void DockStack::applyFan()
{
    if (m_fan)
        m_fan->requestPaint();
    const bool rest = m_progress >= 1 && !m_closing;
    if (rest == m_fanGlassShown)
        return;
    ShellWindow *window = popup();
    if (!window)
        return;
    m_fanGlassShown = rest;
    const render::GlassParams glass = popupGlass(0.55, 0.55, 0.55, 0.22);
    if (!rest) {
        window->setBackgroundBlur({}, 0, glass);
        return;
    }
    const ui::RectF bounds = m_fanGlass.boundingRect();
    const base::Rect region(int(std::floor(bounds.x)), int(std::floor(bounds.y)), int(std::ceil(bounds.width)) + 1,
                            int(std::ceil(bounds.height)) + 1);
    window->setBackgroundBlur(region, 0, glass, m_fanGlass);
}

// The bubble grows out of its arrow's tip, its glass with it.
void DockStack::applyGrid()
{
    if (!m_body)
        return;
    const double progress = std::clamp(m_progress, 0.0, 1.0);
    const bool rest = progress >= 1;
    const double scale = kGridStartScale + (1 - kGridStartScale) * eased(progress);
    const ui::RectF body = m_body->geometry();
    ui::Transform transform;
    if (!rest) {
        transform.scale = scale;
        transform.translation = {(1 - scale) * (m_origin.x - (body.x + body.width / 2)),
                                 (1 - scale) * (m_origin.y - (body.y + body.height / 2))};
    }
    m_body->setTransform(transform);
    m_body->setOpacity(rest ? 1 : std::min(1.0, progress / 0.5));
    applyGlass(scale);
}

void DockStack::applyGlass(double scale)
{
    ShellWindow *window = popup();
    if (!window)
        return;
    const ui::Theme &theme = ui::Theme::current();
    const render::GlassParams glass =
            theme.darkMode ? popupGlass(0.17, 0.17, 0.19, 0.6) : popupGlass(1, 1, 1, 0.6);
    if (m_progress <= 0) {
        window->setBackgroundBlur({}, 0, glass);
        return;
    }
    ui::BubbleShape bubble = m_bubble;
    bubble.width *= scale;
    bubble.height *= scale;
    bubble.radius *= scale;
    bubble.arrowPosition *= scale;
    bubble.arrowWidth *= scale;
    bubble.arrowLength *= scale;
    bubble.arrowTipRadius *= scale;
    bubble.arrowBaseRadius *= scale;
    // The tip stays where it is.
    const double dx = m_origin.x * (1 - scale);
    const double dy = m_origin.y * (1 - scale);
    const ui::RectF body = bubble.bodyRect();
    const base::Rect region(int(std::floor(body.x + dx)), int(std::floor(body.y + dy)), int(std::ceil(body.width)),
                            int(std::ceil(body.height)));
    const double radius = std::min(bubble.radius, std::min(body.width, body.height) / 2);
    window->setBackgroundBlur(region, int(std::lround(radius)), glass, bubble.path().translated(dx, dy));
}

// Out of sight. A drag out of the popup keeps it until the drag ends.
void DockStack::gone()
{
    if (!m_dragging) {
        close(false);
        return;
    }
    if (onClosed)
        onClosed(m_path);
}

namespace {

// What follows the pointer: the entry's picture or icon.
class DragFace final : public ui::View
{
public:
    DragFace(const DockStack::Entry &entry, double side)
        : m_image(entry.image)
    {
        setGeometry({0, 0, side, side});
        if (!m_image)
            addChild<FileThemeIcon>(entry.iconName, side)->setGeometry(localRect());
    }

protected:
    void paint(ui::Painter &painter) override
    {
        if (m_image)
            paintPicture(painter, *m_image, localRect().adjusted(4, 4, -4, -4));
    }

private:
    std::shared_ptr<const ui::Image> m_image;
};

} // namespace

bool DockStack::canDrag(size_t index) const
{
    return !m_closing && !m_dragging && index < m_entries.size() && !m_entries[index].opener;
}

void DockStack::drag(size_t index, ui::View *from)
{
    if (!canDrag(index))
        return;
    const Entry &entry = m_entries[index];
    constexpr double kSide = 64;
    ui::DragSource source;
    source.mimeTypes = {"text/uri-list"};
    source.data = [uri = base::url::fromLocalFile(entry.path) + "\r\n"](const std::string &) { return uri; };
    source.actions = ui::CopyAction | ui::MoveAction;
    source.iconScale = m_window->scale();
    source.icon = DragFace(entry, kSide).grab(source.iconScale, {});
    source.hotSpot = {kSide / 2, kSide / 2};
    source.onFinished = [this, alive = m_alive](ui::DropAction) {
        if (!*alive || !std::exchange(m_dragging, false))
            return;
        core::mainLoop()->post([this, alive] {
            if (*alive && m_closing && m_progress <= 0)
                close(false);
        });
    };
    m_dragging = true;
    if (!from->startDrag(std::move(source))) {
        m_dragging = false;
        return;
    }
    // The entries go back while the one taken is carried away.
    close();
}

void DockStack::activate(size_t index)
{
    if (m_closing || index >= m_entries.size())
        return;
    const Entry &entry = m_entries[index];
    DockFolders::open(entry.path, entry.directory);
    close();
}

void DockStack::select(int index)
{
    if (m_entries.empty() || m_closing)
        return;
    index = std::clamp(index, 0, int(m_entries.size()) - 1);
    if (m_selected >= 0 && m_selected < int(m_cells.size()))
        m_cells[size_t(m_selected)]->setSelected(false);
    m_selected = index;
    if (m_fan)
        m_fan->requestPaint();
    if (index < int(m_cells.size())) {
        Cell *cell = m_cells[size_t(index)];
        cell->setSelected(true);
        if (m_scroll)
            m_scroll->ensureVisible(cell->geometry());
    }
}

} // namespace cutefish::shell
