// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_PREVIEW_H_
#define CUTEFISH_SHELL_DOCK_DOCK_PREVIEW_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "base/signal.h"
#include "base/timer.h"
#include "ui/geometry.h"

namespace cutefish::ui {
class Window;
} // namespace cutefish::ui

namespace cutefish::shell {

class DockTooltip;
class DockWindow;
class Shell;

class DockPreview
{
public:
    DockPreview(DockWindow *dock, Shell *shell, DockTooltip *tooltip);
    ~DockPreview();

    enum class SelectAction { Activate, Minimize, Close };

    bool arm(const std::string &appId, int center, int side);
    void showNow(const std::string &appId, int center, int side);
    bool leave();
    void hide();
    bool isShown() const;
    bool isAnimating() const;
    std::optional<ui::RectF> currentBounds() const;
    ui::Window *window() const { return m_popup.get(); }

private:
    class Animator;
    class Strip;

    void present();
    void refreshStates();
    void deferPage(int nextPage);
    void select(uint64_t target, SelectAction action);
    void applyBounds(const ui::RectF &bounds, double contentOpacity);

    DockWindow *m_dock;
    Shell *m_shell;
    DockTooltip *m_tooltip;
    std::string m_key;
    int m_center = 0;
    int m_side = 0;
    int m_page = 0;
    ui::RectF m_currentBounds;
    ui::RectF m_fromBounds;
    ui::RectF m_targetBounds;
    bool m_fromPreview = false;
    base::Timer m_showTimer;
    base::Timer m_dismissTimer;
    base::Timer m_actionTimer;
    base::Subscription m_removed;
    base::Subscription m_added;
    base::Subscription m_changed;
    base::Subscription m_activeChanged;
    base::Subscription m_outputs;
    std::unique_ptr<ui::Window> m_popup;
    std::unique_ptr<Animator> m_animator;
    Strip *m_strip = nullptr;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_PREVIEW_H_
