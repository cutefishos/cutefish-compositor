// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_TOOLKIT_CLOSE_BUTTON_STYLE_H_
#define CUTEFISH_TOOLKIT_CLOSE_BUTTON_STYLE_H_

namespace cutefish::toolkit {

// The look of the round close button on notification cards; desk previews share its border.
struct CloseButtonColor {
    double red;
    double green;
    double blue;
    double alpha;
};

// Over the button's own glass, which supplies the base colour.
constexpr CloseButtonColor closeButtonFill(bool dark, bool pressed, bool raised)
{
    if (pressed)
        return dark ? CloseButtonColor {0, 0, 0, 0.18} : CloseButtonColor {0, 0, 0, 0.10};
    if (raised)
        return dark ? CloseButtonColor {1, 1, 1, 0.20} : CloseButtonColor {1, 1, 1, 0.55};
    return dark ? CloseButtonColor {1, 1, 1, 0.10} : CloseButtonColor {1, 1, 1, 0.30};
}

// One device pixel wide.
constexpr CloseButtonColor closeButtonBorder(bool dark)
{
    return dark ? CloseButtonColor {1, 1, 1, 0.12} : CloseButtonColor {0, 0, 0, 0.07};
}

constexpr double kCloseButtonBlurSigma = 14;
constexpr double kCloseButtonGlassAlpha = 0.6;

} // namespace cutefish::toolkit

#endif // CUTEFISH_TOOLKIT_CLOSE_BUTTON_STYLE_H_
