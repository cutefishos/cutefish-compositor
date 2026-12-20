// SPDX-License-Identifier: BSD-3-Clause

#pragma once

namespace cutefish::wayland {
class InputMethodManager;
}

namespace cutefish::shell {

class Shell;
class MenuBarWindow;

void installKeyboardPanel(Shell *shell, MenuBarWindow *bar, wayland::InputMethodManager *inputMethod);

} // namespace cutefish::shell
