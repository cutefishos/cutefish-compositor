// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/app_menus_view.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <pwd.h>
#include <unistd.h>

#include "core/main_loop.h"
#include "cutefish/accounts/account_picture.h"
#include "cutefish/accounts/user_account.h"
#include "shell/shell.h"
#include "shell/menubar/bar_item.h"
#include "shell/menubar/menu_bar.h"
#include "ui/image_view.h"
#include "ui/menu.h"
#include "ui/painter.h"
#include "ui/window.h"

namespace cutefish::shell {

namespace {
// The pointer travels this far held before it is a drag, not a click.
constexpr double kDragSlop = 4;
// The width over which the menus fade out at an end.
constexpr double kFade = 56;
} // namespace

// One entry of the bar: the user's avatar, or a title in the bar's text.
// Spaced like the status items on the right; the user's entry reaches the
// screen edge and mirrors the clock there.
class AppMenusView::Entry final : public BarItem
{
public:
    Entry(BarContext *bar, const AppMenusModel::Row &row)
        : BarItem(bar)
        , m_row(row)
    {
        if (row.kind == AppMenusModel::Kind::User) {
            setInsets(BarContext::kEdgeMargin - (BarContext::kItemGap - BarContext::kHighlightGap) / 2,
                      BarContext::kHighlightGap / 2);
            setGlyphWidth(BarContext::kIconSize);
            m_disc = addChild<Disc>();
            m_avatar = addChild<ui::ImageView>();
            m_avatar->setFillMode(ui::ImageView::FillMode::Stretch);
            m_avatar->setMipmap(true);
            m_avatar->setCornerRadius(BarContext::kIconSize / 2);
            m_avatar->setRendering(ui::ImageView::Rendering::MaskedLayer);
            m_avatar->onStatusChanged = [this](ui::ImageView::Status status) {
                m_disc->setVisible(status != ui::ImageView::Status::Ready);
            };
        } else {
            setInsets(BarContext::kHighlightGap / 2, BarContext::kHighlightGap / 2);
            m_label = addChild<BarLabel>();
            m_label->setText(row.title);
        }
        updateLook();
    }

    const AppMenusModel::Row &row() const { return m_row; }

    double preferredWidth() const
    {
        if (m_avatar)
            return BarContext::kItemGap / 2 + BarContext::kEdgeMargin + BarContext::kIconSize
                    + BarContext::kSmallSpacing * 2;
        return BarContext::kItemGap + m_label->sizeHint().width + BarContext::kSmallSpacing * 2;
    }

    void setAvatar(const std::string &file, ui::Color color)
    {
        if (!m_avatar)
            return;
        m_disc->setColor(color);
        m_avatar->setSource(file);
        m_disc->setVisible(m_avatar->status() != ui::ImageView::Status::Ready);
    }

    void updateLook()
    {
        if (m_label) {
            if (m_row.kind == AppMenusModel::Kind::Application)
                m_label->setWeight(bar()->lightContents() ? 600 : 500);
            m_label->setTextColor(bar()->menuTextColor());
            m_label->setDropShadow(bar()->lightContents());
        }
        barChanged();
    }

protected:
    void layout() override
    {
        if (m_avatar) {
            m_disc->setGeometry(centred({BarContext::kIconSize, BarContext::kIconSize}));
            m_avatar->setGeometry(centred({BarContext::kIconSize, BarContext::kIconSize}));
        }
        if (m_label)
            m_label->setGeometry(centred(m_label->sizeHint()));
    }

private:
    class Disc final : public ui::View
    {
    public:
        void setColor(ui::Color color)
        {
            if (color == m_color)
                return;
            m_color = color;
            requestPaint();
        }

    protected:
        void paint(ui::Painter &painter) override { painter.fillEllipse(localRect(), m_color); }

    private:
        ui::Color m_color;
    };

    const AppMenusModel::Row m_row;
    BarLabel *m_label = nullptr;
    Disc *m_disc = nullptr;
    ui::ImageView *m_avatar = nullptr;
};

AppMenusView::AppMenusView(Shell *shell, MenuBarAppMenusHost host)
    : m_host(std::move(host))
{
    setName("app-menus-view");
    MenuBar *menuBar = m_host.menuBar;
    m_model = std::make_unique<AppMenusModel>(shell, menuBar ? &menuBar->appMenuRegistrar() : nullptr,
                                              menuBar ? &menuBar->powerActions() : nullptr);

    m_subscriptions.push_back(m_model->switched.connect([this] {
        if (m_currentIndex > 0)
            close();
    }));
    m_subscriptions.push_back(m_model->rowsChanged.connect([this] { rebuildEntries(); }));
    m_subscriptions.push_back(
            m_model->activationRequested.connect([this](size_t row) { open(int(row), true); }));
    m_subscriptions.push_back(m_model->menuClosed.connect([this] { onMenuClosed(); }));

    if (const passwd *entry = getpwuid(getuid()))
        m_userColor = ui::Color::rgb(accounts::pictureColor(entry->pw_name));
    setUserIcon({});
    if (shell->bus()) {
        if (base::dbus::Connection *system = base::dbus::Connection::system(core::mainLoop())) {
            m_account = std::make_unique<accounts::UserAccount>(system);
            m_subscriptions.push_back(m_account->changed.connect([this] { setUserIcon(m_account->iconFileName()); }));
            setUserIcon(m_account->iconFileName());
        }
    }
    rebuildEntries();
}

AppMenusView::~AppMenusView()
{
    m_subscriptions.clear();
    m_switching = true;
    if (m_openMenu)
        m_openMenu->close();
    m_openMenu = nullptr;
    m_model.reset();
}

BarItem *AppMenusView::entry(size_t index) const
{
    return index < m_entries.size() ? m_entries[index] : nullptr;
}

void AppMenusView::setUserIcon(const std::string &file)
{
    m_userIcon = file;
    if (!m_entries.empty())
        m_entries.front()->setAvatar(m_userIcon, m_userColor);
}

void AppMenusView::barChanged()
{
    for (Entry *entry : m_entries)
        entry->updateLook();
    requestLayout();
}

void AppMenusView::rebuildEntries()
{
    const std::vector<AppMenusModel::Row> &rows = m_model->rows();

    size_t keep = 0;
    while (keep < m_entries.size() && keep < rows.size() && m_entries[keep]->row() == rows[keep]
           && rows[keep].kind == AppMenusModel::Kind::User)
        ++keep;
    while (m_entries.size() > keep) {
        Entry *entry = m_entries.back();
        m_entries.pop_back();
        std::shared_ptr<ui::View> retired(takeChild(entry));
        // Its own pointer handling may be what is running.
        core::mainLoop()->post([retired] {});
    }
    for (size_t i = keep; i < rows.size(); ++i) {
        Entry *entry = addChild<Entry>(m_host.bar, rows[i]);
        entry->setName(rows[i].kind == AppMenusModel::Kind::User ? "user" : "entry-" + rows[i].title);
        const int index = int(i);
        entry->onClicked = [this, index](const ui::PointerEvent &event) {
            if (event.button != ui::MouseButton::Left)
                return;
            if (m_currentIndex == index) {
                close();
            } else if (m_model->hasMenu(size_t(index))) {
                open(index);
            } else {
                close();
                m_model->trigger(size_t(index));
            }
        };
        // Held and dragged, the menus slide instead of opening.
        entry->onPressed = [this, entry](const ui::PointerEvent &event) {
            m_dragStart = entry->mapToWindow(event.position).x;
            m_dragOrigin = m_scroll;
            m_dragging = false;
        };
        entry->onPositionChanged = [this, entry](const ui::PointerEvent &event) {
            if (!entry->isPressed() || contentWidth() <= geometry().width)
                return;
            const double x = entry->mapToWindow(event.position).x;
            if (!m_dragging && std::abs(x - m_dragStart) < kDragSlop)
                return;
            if (!m_dragging) {
                m_dragging = true;
                close();
                entry->cancelPress();
            }
            setScroll(m_dragOrigin - (x - m_dragStart));
        };
        // While one menu is open, moving onto another entry switches to it.
        entry->onEntered = [this, index] {
            if (m_currentIndex != -1 && m_currentIndex != index)
                open(index);
        };
        m_entries.push_back(entry);
    }
    if (!m_entries.empty())
        m_entries.front()->setAvatar(m_userIcon, m_userColor);

    if (m_currentIndex >= 0) {
        const std::optional<size_t> row =
                m_openMenu && m_openMenu->isOpen() ? m_model->rowOf(m_openMenu) : std::nullopt;
        if (row)
            m_currentIndex = int(*row);
        else
            close();
    }
    for (size_t i = 0; i < m_entries.size(); ++i)
        m_entries[i]->setChecked(int(i) == m_currentIndex);
    requestLayout();
}

double AppMenusView::contentWidth() const
{
    double width = 0;
    for (const Entry *entry : m_entries)
        width += entry->preferredWidth();
    return width;
}

void AppMenusView::layout()
{
    const double overflow = std::max(0.0, contentWidth() - geometry().width);
    m_scroll = std::clamp(m_scroll, 0.0, overflow);
    double x = -std::round(m_scroll);
    const double height = geometry().height;
    for (Entry *entry : m_entries) {
        const double width = entry->preferredWidth();
        entry->setGeometry({x, 0, width, height});
        x += width;
    }
    updateFade();
}

void AppMenusView::setScroll(double scroll)
{
    const double overflow = std::max(0.0, contentWidth() - geometry().width);
    scroll = std::clamp(scroll, 0.0, overflow);
    if (scroll == m_scroll)
        return;
    m_scroll = scroll;
    layout();
}

bool AppMenusView::scroll(const ui::ScrollEvent &event)
{
    if (contentWidth() <= geometry().width)
        return false;
    // Sideways only; a wheel's clicks and the fingers' pixels alike.
    const double delta = event.deltaX;
    if (delta == 0)
        return std::abs(event.deltaY) > 0 ? false : true;
    if (m_currentIndex >= 0)
        close();
    setScroll(m_scroll + delta);
    return true;
}

// The ends fade where the menus run under the status area, or off the left:
// an entry's opacity follows how near its middle is to the edge.
void AppMenusView::updateFade()
{
    const double width = geometry().width;
    const bool overflowing = contentWidth() > width;
    for (Entry *entry : m_entries) {
        double opacity = 1;
        if (overflowing) {
            const double middle = entry->geometry().x + entry->geometry().width / 2;
            opacity = std::clamp((width - middle) / kFade, 0.0, 1.0);
            if (m_scroll > 0)
                opacity = std::min(opacity, std::clamp(middle / kFade, 0.0, 1.0));
        }
        entry->setOpacity(opacity);
    }
}

void AppMenusView::open(int index, bool keyboard)
{
    if (index < 0 || size_t(index) >= m_entries.size())
        return;
    Entry *entry = m_entries[size_t(index)];
    ui::Window *window = this->window();
    if (!window)
        return;
    ui::Menu *menu = m_model->menuAt(size_t(index));
    if (!menu)
        return;

    if (m_host.closePanels)
        m_host.closePanels();
    if (m_host.closeTrayMenu)
        m_host.closeTrayMenu();

    m_switching = true;
    if (m_openMenu && m_openMenu != menu)
        m_openMenu->close();
    m_switching = false;

    m_currentIndex = index;
    m_openMenu = menu;
    for (size_t i = 0; i < m_entries.size(); ++i)
        m_entries[i]->setChecked(int(i) == m_currentIndex);

    const ui::PointF at = entry->mapToWindow({entry->leftInset(), entry->geometry().height + kPopupMargin});
    menu->setAvailableGeometry(m_host.availableGeometry ? std::optional<ui::RectF>(m_host.availableGeometry())
                                                        : std::nullopt);
    menu->onNavigateLeft = [this] { step(-1); };
    menu->onNavigateRight = [this] { step(1); };
    m_switching = true;
    menu->close();
    m_switching = false;
    // `keyboard` is ignored: no row is lit until a key or the pointer picks
    // one.
    (void)keyboard;
    menu->popupAt(window, at);
    if (!menu->isOpen())
        onMenuClosed();
}

void AppMenusView::close()
{
    ui::Menu *menu = m_openMenu;
    m_currentIndex = -1;
    m_openMenu = nullptr;
    for (Entry *entry : m_entries)
        entry->setChecked(false);
    if (menu) {
        m_switching = true;
        menu->close();
        m_switching = false;
    }
}

void AppMenusView::onMenuClosed()
{
    if (m_switching)
        return;
    if (m_openMenu && m_openMenu->isOpen())
        return;
    close();
}

void AppMenusView::step(int step)
{
    const int count = int(m_entries.size());
    for (int offset = 1; offset < count; ++offset) {
        const int index = ((m_currentIndex + step * offset) % count + count) % count;
        if (m_model->hasMenu(size_t(index))) {
            open(index, true);
            return;
        }
    }
}

} // namespace cutefish::shell
