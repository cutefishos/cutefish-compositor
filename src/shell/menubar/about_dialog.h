// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_SHELL_MENUBAR_ABOUT_DIALOG_H_
#define CUTEFISH_SHELL_MENUBAR_ABOUT_DIALOG_H_

#include <memory>

namespace cutefish::shell {

class Shell;
class ShellWindow;

// "About This Computer": a small window dead centre of the screen, with the
// logo, the system and what the machine is made of. "More Info..." opens
// Settings > About for the rest.
class AboutDialog
{
public:
    explicit AboutDialog(Shell *shell);
    ~AboutDialog();

    AboutDialog(const AboutDialog &) = delete;
    AboutDialog &operator=(const AboutDialog &) = delete;

    // Opens it, or brings the open one forward; the facts are read afresh.
    void open();
    // Hides it at once and lets its window go on the next loop turn.
    void close();
    bool isOpen() const;
    // A new language.
    void retranslate();

    // The window hugs its facts: it never shrinks below kMinWidth and never
    // grows past kMaxWidth, measured again whenever the facts change.
    static constexpr double kMinWidth = 280;
    static constexpr double kMaxWidth = 400;

private:
    class Frame;

    void refresh();

    Shell *m_shell;
    std::unique_ptr<ShellWindow> m_window;
    Frame *m_frame = nullptr;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_MENUBAR_ABOUT_DIALOG_H_
