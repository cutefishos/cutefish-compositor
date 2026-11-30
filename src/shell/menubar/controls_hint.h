// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <memory>
#include <vector>

namespace cutefish::ui {
class Label;
class Window;
} // namespace cutefish::ui

namespace cutefish::shell {

class MenuBarWindow;
class Shell;

// The one-time reminder under the bar's left corner, shown the first time the
// bar is brought over a fullscreen window: where the window's three buttons
// are. A glass bubble as the dock's tooltip, its arrow pointing up at the
// corner.
class ControlsHint
{
public:
    ControlsHint(MenuBarWindow *bar, Shell *shell);
    ~ControlsHint();

    void show();
    void hide();
    bool isShown() const;

    // Whether the reminder has been given before, and the note that it has.
    static bool alreadyGiven();
    static void markGiven();

private:
    MenuBarWindow *m_bar;
    Shell *m_shell;
    std::unique_ptr<ui::Window> m_window;
    std::vector<ui::Label *> m_labels;
};

} // namespace cutefish::shell
