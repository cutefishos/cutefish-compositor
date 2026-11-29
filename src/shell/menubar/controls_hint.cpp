// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/controls_hint.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "base/i18n.h"
#include "shell/menubar/menu_bar_window.h"
#include "shell/menubar/window_controls_strip.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "ui/bubble_shape.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/theme.h"
#include "ui/window.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace {

// The reminder, a line to a label.
std::vector<std::string> lines()
{
    return {tr("This window is fullscreen."),
            tr("To reach its three buttons, move the pointer"),
            tr("to the left corner here. The menu bar slides"),
            tr("aside to show them.")};
}

std::filesystem::path marker()
{
    const char *config = std::getenv("XDG_CONFIG_HOME");
    std::filesystem::path base = config && *config ? config : std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + "/.config";
    return base / "cutefish" / "fullscreen-controls-hint";
}

} // namespace

ControlsHint::ControlsHint(MenuBarWindow *bar, Shell *shell)
    : m_bar(bar)
    , m_shell(shell)
{
}

ControlsHint::~ControlsHint()
{
    m_window.reset();
}

bool ControlsHint::alreadyGiven()
{
    std::error_code error;
    return std::filesystem::exists(marker(), error);
}

void ControlsHint::markGiven()
{
    std::error_code error;
    std::filesystem::create_directories(marker().parent_path(), error);
    std::ofstream(marker()) << "1\n";
}

bool ControlsHint::isShown() const
{
    return m_window && !m_window->isHidden();
}

void ControlsHint::hide()
{
    if (m_window)
        m_window->hide();
}

void ControlsHint::show()
{
    const std::vector<std::string> text = lines();
    const ui::Theme &theme = ui::Theme::current();
    ui::Window *parent = m_bar->window()->window();

    ui::BubbleShape bubble;
    bubble.radius = theme.mediumRadius;
    bubble.continuousCorners = true;
    bubble.arrowEdge = ui::BubbleShape::Edge::Top;

    // Measured with labels of the bar's scale, as the dock's tooltip is.
    ui::Label *measure = parent->contentView()->addChild<ui::Label>();
    measure->setElide(ui::Label::Elide::None);
    measure->setVisible(false);
    double textWidth = 0;
    double lineHeight = 0;
    for (const std::string &line : text) {
        measure->setText(line);
        const ui::SizeF size = measure->sizeHint();
        textWidth = std::max(textWidth, size.width);
        lineHeight = std::max(lineHeight, size.height);
    }
    const double width = std::ceil(textWidth + theme.largeSpacing * 1.5);
    const double height = std::ceil(lineHeight * text.size() + theme.largeSpacing + bubble.arrowLength);

    // Under the bar, the arrow over the corner's chevrons.
    const double x = 6;
    const double y = MenuBarWindow::kHeight + theme.smallSpacing;
    bubble.width = width;
    bubble.height = height;
    bubble.arrowPosition = WindowControlsStrip::kHint / 2 - x + 6;
    const ui::RectF body = bubble.bodyRect();

    ui::PopupPlacement placement;
    placement.anchorRect = {x, y, 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    if (!m_window) {
        m_window = ui::Window::createPopup(parent, placement, false);
        auto content = std::make_unique<ui::View>();
        for (size_t i = 0; i < text.size(); ++i) {
            m_labels.push_back(content->addChild<ui::Label>());
            m_labels.back()->setElide(ui::Label::Elide::None);
        }
        m_window->setContentView(std::move(content));
    } else {
        m_window->setPopupPlacement(placement);
    }
    m_window->resize({width, height});
    for (size_t i = 0; i < text.size() && i < m_labels.size(); ++i) {
        m_labels[i]->setText(text[i]);
        m_labels[i]->setGeometry({body.x + (body.width - textWidth) / 2,
                                  body.y + (body.height - lineHeight * text.size()) / 2 + lineHeight * i,
                                  textWidth, lineHeight});
    }
    m_window->show();

    ShellWindow *popup = m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_window.get()));
    if (!popup)
        return;
    const render::GlassParams glass = theme.darkMode ? popupGlass(0.12, 0.12, 0.14, 0.62)
                                                     : popupGlass(0.90, 0.91, 0.94, 0.6);
    const base::Rect region(int(std::floor(body.x)), int(std::floor(body.y)), int(std::ceil(body.width)),
                            int(std::ceil(body.height)));
    const double radius = std::min(bubble.radius, std::min(body.width, body.height) / 2);
    popup->setBackgroundBlur(region, int(std::lround(radius)), glass, bubble.path());
}

} // namespace cutefish::shell
