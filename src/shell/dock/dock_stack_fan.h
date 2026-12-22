// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_STACK_FAN_H_
#define CUTEFISH_SHELL_DOCK_DOCK_STACK_FAN_H_

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "shell/common/file_theme_icon.h"
#include "shell/dock/dock_stack.h"
#include "ui/bitmap.h"
#include "ui/event.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/view.h"

namespace cutefish::shell {

// What the fan and the grid draw with. Only the stack's own sources include
// this.
namespace stack {

inline constexpr double kFanLabelWidth = 320;
inline constexpr double kPillPaddingX = 12;
inline constexpr double kPillPaddingY = 5;

// Fast away, settling in.
double eased(double t);
ui::Color faded(ui::Color color, double opacity);
// The picture whole inside `box`, on a soft shadow.
void paintPicture(ui::Painter &painter, const ui::Image &image, const ui::RectF &box);
// The way into the folder itself: an arrow in a ring.
void paintOpener(ui::Painter &painter, const ui::RectF &box, ui::Color ink, ui::Color disc, ui::Color rim);
// Whether a held pointer has gone far enough to be carrying what it pressed.
bool pulled(ui::PointF from, ui::PointF to);

// A name drawn by whoever holds it, wherever its painter is turned.
class Name final : public ui::Label
{
public:
    explicit Name(std::string text)
        : ui::Label(std::move(text))
    {
    }

    using ui::Label::paintText;
};

class KindIcon final : public FileThemeIcon
{
public:
    using FileThemeIcon::FileThemeIcon;
    using FileThemeIcon::paint;
};

} // namespace stack

using namespace stack;

// The fan: every row drawn turned about its icon, rising out of the dock icon
// as the stack opens.
class DockStack::Fan final : public ui::View
{
public:
    explicit Fan(DockStack *stack)
        : m_stack(stack)
    {
        setTracksHover(true);
    }

    // The sizes of the names' pills.
    std::vector<ui::SizeF> setEntries(const std::vector<Entry> &entries)
    {
        m_rows.clear();
        std::vector<ui::SizeF> pills;
        for (const Entry &entry : entries) {
            Row row;
            row.name = std::make_unique<Name>(entry.name);
            row.name->setWeight(500);
            row.name->setElide(ui::Label::Elide::Middle);
            const ui::SizeF text = row.name->sizeHint();
            const double width = std::ceil(std::min(text.width, kFanLabelWidth));
            row.name->setGeometry({0, 0, width, std::ceil(text.height)});
            pills.push_back({width + 2 * kPillPaddingX, std::ceil(text.height) + 2 * kPillPaddingY});
            if (!entry.opener) {
                row.icon = std::make_unique<KindIcon>(entry.iconName, FanLayout::kIconSize);
                row.icon->setGeometry({0, 0, FanLayout::kIconSize, FanLayout::kIconSize});
            }
            m_rows.push_back(std::move(row));
        }
        return pills;
    }

    int hovered() const { return m_hovered; }

    // Once the theme has the icons at `side`.
    void drawIcons(double side, double scale)
    {
        for (Row &row : m_rows) {
            if (!row.icon)
                continue;
            KindIcon icon(row.icon->iconName(), side);
            icon.setGeometry({0, 0, side, side});
            const ui::Bitmap bitmap = icon.grab(scale, {});
            if (bitmap.isNull())
                continue;
            ui::Image image(bitmap.width(), bitmap.height());
            bool any = false;
            for (int y = 0; y < bitmap.height(); ++y) {
                for (int x = 0; x < bitmap.width(); ++x) {
                    const uint32_t pixel = bitmap.pixel(x, y);
                    const uint32_t alpha = pixel >> 24;
                    if (alpha == 0)
                        continue;
                    any = true;
                    const auto plain = [alpha](uint32_t channel) { return uint8_t(std::min(255u, channel * 255 / alpha)); };
                    image.setPixel(x, y,
                                   ui::Color {plain((pixel >> 16) & 0xff), plain((pixel >> 8) & 0xff),
                                              plain(pixel & 0xff), uint8_t(alpha)});
                }
            }
            if (any)
                row.drawn = std::move(image);
        }
        requestPaint();
    }

    bool acceptsPointer() const override { return true; }

    // The row under `point`, once the fan is out.
    int rowAt(ui::PointF point) const
    {
        if (m_stack->m_progress < 1 || m_stack->m_closing)
            return -1;
        const ui::PointF local {point.x - m_stack->m_origin.x, point.y - m_stack->m_origin.y};
        const std::vector<FanLayout::Row> &rows = m_stack->m_fanLayout.rows;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].contains(local))
                return int(i);
        }
        return -1;
    }

protected:
    void paint(ui::Painter &painter) override
    {
        const std::vector<FanLayout::Row> &rows = m_stack->m_fanLayout.rows;
        const std::vector<Entry> &entries = m_stack->m_entries;
        const double progress = std::clamp(m_stack->m_progress, 0.0, 1.0);
        if (progress <= 0)
            return;
        const double out = eased(progress);
        // The names come once the rows are most of the way out.
        const double named = std::clamp((progress - 0.55) / 0.45, 0.0, 1.0);
        const ui::PointF origin = m_stack->m_origin;
        // Piled up they are as large as the dock icon they leave.
        const double side = m_stack->m_fanStart + (FanLayout::kIconSize - m_stack->m_fanStart) * out;
        const double half = side / 2;
        // The nearest row is drawn last, on top while they are piled up.
        for (size_t i = std::min({rows.size(), entries.size(), m_rows.size()}); i-- > 0;) {
            const FanLayout::Row &row = rows[i];
            const Entry &entry = entries[i];
            const ui::PointF centre {origin.x + row.centre.x * out, origin.y + row.centre.y * out};
            painter.save();
            painter.rotate(row.angle * out, centre);
            const ui::RectF box {centre.x - half, centre.y - half, side, side};
            if (entry.opener) {
                paintOpener(painter, box, ui::Color {255, 253, 232, 255}, ui::Color {0, 0, 0, 96}, ui::Color {0, 0, 0, 215});
            } else if (entry.image) {
                paintPicture(painter, *entry.image, box);
            } else if (!m_rows[i].drawn.isNull()) {
                painter.drawImage(m_rows[i].drawn, box);
            } else if (m_rows[i].icon) {
                painter.save();
                painter.translate({centre.x - FanLayout::kIconSize / 2, centre.y - FanLayout::kIconSize / 2});
                m_rows[i].icon->paint(painter);
                painter.restore();
            }
            if (named > 0) {
                const bool lit = int(i) == m_hovered || int(i) == m_stack->m_selected;
                const ui::RectF pill {centre.x + row.label.x, centre.y + row.label.y, row.label.width,
                                      row.label.height};
                painter.drawSmoothRectangle(pill, pill.height / 2,
                                            faded(lit ? ui::Color {0, 0, 0, 120} : ui::Color {0, 0, 0, 36}, named), 1,
                                            faded(ui::Color {255, 255, 255, 80}, named));
                m_rows[i].name->paintText(painter, {pill.x + kPillPaddingX, pill.y + kPillPaddingY},
                                          faded(ui::Color {255, 255, 255, 245}, named));
            }
            painter.restore();
        }
    }

    void hoverMove(const ui::PointerEvent &event) override { setHovered(rowAt(event.position)); }

    void hoverChanged() override
    {
        if (!isHovered())
            setHovered(-1);
    }

    void pointerPress(const ui::PointerEvent &event) override
    {
        m_pressed = rowAt(event.position);
        m_pressedAt = event.position;
        if (m_pressed < 0)
            m_stack->closeSoon();
    }

    void pointerMove(const ui::PointerEvent &event) override
    {
        if (m_pressed < 0 || !pulled(m_pressedAt, event.position))
            return;
        m_stack->drag(size_t(std::exchange(m_pressed, -1)), this);
    }

    void pointerRelease(const ui::PointerEvent &event) override
    {
        const int pressed = std::exchange(m_pressed, -1);
        if (event.button == ui::MouseButton::Left && pressed >= 0 && rowAt(event.position) == pressed)
            m_stack->activate(size_t(pressed));
    }

private:
    struct Row {
        std::unique_ptr<Name> name;
        std::unique_ptr<KindIcon> icon;
        // The icon as a picture, to draw at any size.
        ui::Image drawn;
    };

    void setHovered(int row)
    {
        if (row == m_hovered)
            return;
        m_hovered = row;
        requestPaint();
    }

    DockStack *m_stack;
    std::vector<Row> m_rows;
    int m_hovered = -1;
    int m_pressed = -1;
    ui::PointF m_pressedAt;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_STACK_FAN_H_
