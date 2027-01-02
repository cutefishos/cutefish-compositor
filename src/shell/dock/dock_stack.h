// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_STACK_H_
#define CUTEFISH_SHELL_DOCK_DOCK_STACK_H_

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "shell/dock/dock_folders.h"
#include "shell/dock/dock_stack_layout.h"
#include "ui/bubble_shape.h"
#include "ui/geometry.h"
#include "ui/image.h"
#include "ui/path.h"

namespace cutefish::ui {
class Animation;
class ScrollView;
class View;
class Window;
} // namespace cutefish::ui

namespace cutefish::shell {

class DockWindow;
class FolderThumbnails;
class Shell;
class ShellWindow;

// A folder's entries over the dock: fanned out of its icon in a bending
// column, or in a grid on a bubble of glass that grows out of it. A click
// opens an entry; a press anywhere else, or Escape, sends them back.
class DockStack
{
public:
    static constexpr std::chrono::milliseconds kFanOpen {230};
    static constexpr std::chrono::milliseconds kFanClose {140};
    static constexpr std::chrono::milliseconds kGridOpen {220};
    static constexpr std::chrono::milliseconds kGridClose {140};
    // The grid starts this small, at its arrow's tip.
    static constexpr double kGridStartScale = 0.1;

    // In the dock window's coordinates.
    struct Anchor {
        // The folder's icon as drawn.
        ui::RectF icon;
        // The side of the dock the entries rise from.
        double farSide = 0;
    };

    // One thing shown: an entry, or last the way into the folder itself.
    struct Entry {
        std::string name;
        std::string path;
        std::string iconName;
        bool directory = false;
        bool opener = false;
        double modified = 0;
        std::shared_ptr<const ui::Image> image;
    };

    DockStack(DockWindow *dock, Shell *shell, FolderThumbnails *thumbnails);
    ~DockStack();

    DockStack(const DockStack &) = delete;
    DockStack &operator=(const DockStack &) = delete;

    // `view` is the fan or the grid.
    void open(const DockFolder &folder, DockFolder::View view, const Anchor &anchor);
    void close(bool animate = true);
    // The folder may have changed while its entries are shown. They keep their way
    // out, their scrolling and their selection.
    void update(const DockFolder &folder);

    bool isOpen() const { return m_window != nullptr && !m_closing; }
    bool isClosing() const { return m_closing; }
    const std::string &path() const { return m_path; }
    DockFolder::View view() const { return m_view; }
    // 0 while gone, 1 once out.
    double progress() const { return m_progress; }
    ui::Window *window() const { return m_window.get(); }
    // The entries shown, then the one that opens the folder itself. In a fan
    // the first is the nearest to the dock.
    const std::vector<Entry> &entries() const { return m_entries; }
    // Where an entry rests, in the popup's coordinates.
    ui::RectF bounds(size_t index) const;
    // A fan's row as it rests, clockwise in degrees.
    double angle(size_t index) const;
    bool isMirrored() const { return m_mirrored; }
    int selected() const { return m_selected; }
    // How far a grid is scrolled.
    double scrolled() const;
    // The glass under a fan's names, in the popup's coordinates.
    const ui::Path &fanGlass() const { return m_fanGlass; }
    // Whether a press sent this folder's entries away a moment ago.
    bool wasJustDismissed(const std::string &path) const;
    // Pictures arrived for some entries.
    void picturesChanged();

    void activate(size_t index);
    void select(int index);
    // Not the way into the folder: that would carry the folder itself off.
    bool canDrag(size_t index) const;
    // Carries an entry away as a file, from the view whose press holds it.
    void drag(size_t index, ui::View *from);
    bool isDragging() const { return m_dragging; }

    std::function<void(const std::string &path)> onClosed;

private:
    class Cell;
    class Content;
    class Fan;

    void build(const DockFolder &folder);
    void buildFan(const DockFolder &folder, const ui::RectF &available);
    void buildGrid(const DockFolder &folder, const ui::RectF &available);
    bool showsSame(const std::vector<FolderEntry> &entries) const;
    void findPictures();
    void animate(double to, std::chrono::milliseconds duration);
    void apply();
    void applyFan();
    void applyGrid();
    void applyGlass(double scale);
    void present();
    void destroy();
    void closeSoon();
    void gone();
    ShellWindow *popup() const;

    DockWindow *m_dock;
    Shell *m_shell;
    FolderThumbnails *m_thumbnails;
    std::unique_ptr<ui::Window> m_window;
    std::unique_ptr<ui::Animation> m_animation;
    ui::View *m_content = nullptr;
    Fan *m_fan = nullptr;
    ui::View *m_body = nullptr;
    ui::ScrollView *m_scroll = nullptr;
    std::vector<Entry> m_entries;
    // What they were made from.
    std::vector<FolderEntry> m_listed;
    std::vector<Cell *> m_cells;
    FanLayout m_fanLayout;
    // How large a fan's icons are while piled on the dock icon.
    double m_fanStart = FanLayout::kIconSize;
    GridLayout m_gridLayout;
    ui::Path m_fanGlass;
    bool m_fanGlassShown = false;
    std::string m_path;
    DockFolder::View m_view = DockFolder::View::Fan;
    Anchor m_anchor;
    // The dock icon's centre for a fan, the arrow's tip for a grid, in the
    // popup's coordinates.
    ui::PointF m_origin;
    ui::BubbleShape m_bubble;
    bool m_mirrored = false;
    bool m_closing = false;
    bool m_dragging = false;
    double m_progress = 0;
    double m_from = 0;
    double m_to = 0;
    int m_selected = -1;
    std::string m_dismissedPath;
    std::chrono::steady_clock::time_point m_dismissedAt;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_STACK_H_
