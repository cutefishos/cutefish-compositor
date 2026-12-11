// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include "shell/menubar/about_dialog.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>

#include "base/event_loop.h"
#include "base/i18n.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "shell/menubar/computer_info.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_window.h"
#include "ui/dialog_window.h"
#include "ui/embedded_window.h"
#include "ui/image_view.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window_controls.h"
#include "ui/window_header.h"
#include "wm/shell_surface.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace {

constexpr double kMargin = 20;
// The box Settings shows the logo at; the same raster, so the same
// crispness.
constexpr double kLogoWidth = 140;
constexpr double kLogoHeight = 72;
// The title bar: no title, only the close control, as a toolkit dialog has it:
// the same room above it, before it and under it (window_controls::
// kDialogCloseInset, 10). The header keeps a control in a 32 px slot, 5 around
// its 22 px, which the margin makes up.
constexpr double kHeaderHeight = ui::window_controls::kDialogHeaderHeight;
constexpr double kHeaderMargin = ui::window_controls::kDialogCloseInset - 5;
// As Settings' About page lays its brand out: the wordmark and the system's
// name, metrics::s apart, under the logo. The title bar stands in for the
// space above the logo.
constexpr double kTopMargin = 0;
// Between the logo and the wordmark, and the wordmark and the name.
constexpr double kBrandGap = 8;
// The wordmark under the logo, as big as Settings writes it, 22 pt.
constexpr double kWordmarkSize = 22 * 4 / 3;
constexpr double kWordmarkWeight = 700;
// The small space between the system's name and the facts.
constexpr double kSectionGap = 16;
constexpr double kRowGap = 5;
// The labels end and the values begin at the middle, this far apart.
constexpr double kColumnGap = 12;
constexpr double kButtonGap = 20;
constexpr double kBottomMargin = 20;
constexpr double kNameSize = 12;
constexpr double kNameWeight = 500;
constexpr double kValueWeight = 500;
constexpr double kDetailSize = 12;
constexpr double kTextSize = 13;
constexpr double kDragDistance = 10;
// No line widens the window past this; it wraps instead.
constexpr double kMaxLineWidth = 240;

// The window's controls without a title: the close control alone, a dot or a
// plate as Settings' "Colored Window Button" says. The toolkit's own move is
// the embedded window's no-op, so a press on the bar moves the window here.
class Header final : public ui::WindowHeader
{
public:
    explicit Header(double height)
        : ui::WindowHeader(height)
    {
        setMinimizeVisible(false);
        setMaximizeVisible(false);
        setButtonMargin(kHeaderMargin);
    }

    std::function<void()> onMove;

protected:
    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button == ui::MouseButton::Left && onMove)
            onMove();
    }
};

} // namespace

class AboutDialog::Frame final : public ui::View
{
public:
    // The two-column facts; the device name sits centred over them.
    static constexpr size_t kRows = 4;

    explicit Frame(AboutDialog *dialog)
        : m_dialog(dialog)
    {
        m_header = addChild<Header>(kHeaderHeight);
        m_header->onMove = [this] { moveWindow(); };
        m_logo = addChild<ui::ImageView>(shellDataFile("about/logo.svg"));
        m_logo->setFillMode(ui::ImageView::FillMode::PreserveAspectFit);
        m_logo->setSourceSize({kLogoWidth, kLogoHeight});
        m_wordmark = addChild<ui::Label>("Cutefish");
        m_wordmark->setFontSize(kWordmarkSize);
        m_wordmark->setWeight(int(kWordmarkWeight));
        m_wordmark->setColor(ui::Color::rgb(0x3385FF));
        m_wordmark->setTextAlignment(ui::Label::TextAlignment::Center);
        m_distro = addChild<ui::Label>();
        m_distro->setFontSize(kNameSize);
        m_distro->setWeight(int(kNameWeight));
        m_distro->setTextAlignment(ui::Label::TextAlignment::Center);
        m_distro->setWrap(true);
        m_nameKey = addChild<ui::Label>();
        m_nameKey->setFontSize(kDetailSize);
        m_nameKey->setTextAlignment(ui::Label::TextAlignment::Center);
        m_nameValue = addChild<ui::Label>();
        m_nameValue->setFontSize(kTextSize);
        m_nameValue->setWeight(int(kValueWeight));
        m_nameValue->setTextAlignment(ui::Label::TextAlignment::Center);
        m_nameValue->setWrap(true);
        for (Row &row : m_rows) {
            row.key = addChild<ui::Label>();
            row.key->setFontSize(kTextSize);
            row.key->setTextAlignment(ui::Label::TextAlignment::Right);
            row.value = addChild<ui::Label>();
            row.value->setFontSize(kTextSize);
            row.value->setWeight(int(kValueWeight));
            row.value->setWrap(true);
            row.detail2 = addChild<ui::Label>();
            row.detail2->setFontSize(kDetailSize);
            row.detail2->setWrap(true);
            row.detail2->setVisible(false);
        }
        m_more = addChild<ui::DialogButton>(tr("More Info..."));
        m_more->onClicked = [this] { m_dialog->m_shell->openSettings({"-m", "about"}); };
    }

    void retranslate() { m_more->setText(tr("More Info...")); }

    // The device name centred over the rows; under the disk's name, how
    // much of it is used, in grey.
    void setFacts(const std::string &distro, const std::string &deviceName,
                  const std::array<std::string, kRows> &keys,
                  const std::array<std::string, kRows + 1> &values, const std::string &diskDetail)
    {
        m_distro->setText(distro);
        m_nameKey->setText(deviceName);
        m_nameValue->setText(values[0]);
        for (size_t i = 0; i < m_rows.size(); ++i) {
            m_rows[i].key->setText(keys[i]);
            m_rows[i].value->setText(values[i + 1]);
        }
        Row &disk = m_rows.back();
        disk.detail2->setText(diskDetail);
        disk.detail2->setVisible(!diskDetail.empty());
        requestLayout();
    }

    // Sizes the window: the width the facts ask for, between the bounds, and
    // the height they take. Measured again whenever the facts change.
    ui::SizeF contentSize()
    {
        auto fit = [](ui::Label *label) { return std::min(label->sizeHint().width, kMaxLineWidth); };
        double content = std::max({kLogoWidth, fit(m_wordmark), fit(m_distro), fit(m_nameValue)});
        double keyWidth = 0;
        for (Row &row : m_rows) {
            keyWidth = std::max(keyWidth, fit(row.key));
            double at = fit(row.value);
            if (row.detail2->isVisible())
                at = std::max(at, fit(row.detail2));
            content = std::max(content, keyWidth + kColumnGap + at);
        }
        content = std::max(content, m_more->sizeHint().width);
        m_width = std::ceil(std::clamp(content + 2 * kMargin, AboutDialog::kMinWidth, AboutDialog::kMaxWidth));
        return {m_width, std::ceil(arrange(false))};
    }

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override { arrange(true); }

    void paint(ui::Painter &painter) override
    {
        painter.fillRect(localRect(), ui::Theme::current().secondBackground);
    }

    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button != ui::MouseButton::Left)
            return;
        m_pressed = true;
        m_pressPosition = event.position;
    }

    void pointerMove(const ui::PointerEvent &event) override
    {
        if (!m_pressed)
            return;
        if (std::hypot(event.position.x - m_pressPosition.x, event.position.y - m_pressPosition.y) < kDragDistance)
            return;
        m_pressed = false;
        moveWindow();
    }

    void pointerRelease(const ui::PointerEvent &) override { m_pressed = false; }

private:
    void moveWindow()
    {
        if (ShellWindow *window = m_dialog->m_window.get(); window && window->shellSurface())
            window->shellSurface()->startMove();
    }

    // Returns the height; places the views when `apply`.
    double arrange(bool apply)
    {
        const ui::Theme &theme = ui::Theme::current();
        const double width = m_width;
        const double inner = width - 2 * kMargin;
        if (apply) {
            for (Row &row : m_rows) {
                row.key->setColor(theme.disabledText);
                row.detail2->setColor(theme.disabledText);
            }
            m_nameKey->setColor(theme.disabledText);
        }

        if (apply)
            m_header->setGeometry({0, 0, width, kHeaderHeight});
        double y = kHeaderHeight + kTopMargin;
        if (apply)
            m_logo->setGeometry({(width - kLogoWidth) / 2, y, kLogoWidth, kLogoHeight});
        y += kLogoHeight + kBrandGap;
        const double wordmarkHeight = m_wordmark->heightForWidth(inner);
        if (apply)
            m_wordmark->setGeometry({kMargin, y, inner, wordmarkHeight});
        y += wordmarkHeight + kBrandGap;
        const double distroHeight = m_distro->heightForWidth(inner);
        if (apply)
            m_distro->setGeometry({kMargin, y, inner, distroHeight});
        y += distroHeight + kSectionGap;

        // The device name: grey label over the name, both centred.
        const double nameKeyHeight = m_nameKey->heightForWidth(inner);
        if (apply)
            m_nameKey->setGeometry({kMargin, y, inner, nameKeyHeight});
        y += nameKeyHeight + 2;
        const double nameValueHeight = m_nameValue->heightForWidth(inner);
        if (apply)
            m_nameValue->setGeometry({kMargin, y, inner, nameValueHeight});
        y += nameValueHeight + kSectionGap;

        const double keyWidth = width / 2 - kColumnGap / 2 - kMargin;
        const double valueX = width / 2 + kColumnGap / 2;
        const double valueWidth = width - kMargin - valueX;
        for (size_t i = 0; i < m_rows.size(); ++i) {
            Row &row = m_rows[i];
            if (i > 0)
                y += kRowGap;
            const double valueHeight = row.value->heightForWidth(valueWidth);
            // The grey line under the value: how much of the disk is used.
            double detailHeight = 0;
            double at = y + valueHeight;
            if (row.detail2->isVisible()) {
                const double height = row.detail2->heightForWidth(valueWidth);
                if (apply)
                    row.detail2->setGeometry({valueX, at, valueWidth, height});
                at += height;
                detailHeight += height;
            }
            if (apply) {
                row.key->setGeometry({kMargin, y, keyWidth, row.key->heightForWidth(keyWidth)});
                row.value->setGeometry({valueX, y, valueWidth, valueHeight});
            }
            y += valueHeight + detailHeight;
        }
        y += kButtonGap;
        const ui::SizeF more = m_more->sizeHint();
        if (apply)
            m_more->setGeometry({(width - more.width) / 2, y, more.width, more.height});
        return y + more.height + kBottomMargin;
    }

private:
    struct Row {
        ui::Label *key = nullptr;
        ui::Label *value = nullptr;
        // Grey line under the value; used by the disk row.
        ui::Label *detail2 = nullptr;
    };

    AboutDialog *m_dialog;
    Header *m_header = nullptr;
    ui::ImageView *m_logo = nullptr;
    ui::Label *m_wordmark = nullptr;
    ui::Label *m_distro = nullptr;
    ui::Label *m_nameKey = nullptr;
    ui::Label *m_nameValue = nullptr;
    ui::DialogButton *m_more = nullptr;
    std::array<Row, kRows> m_rows;
    // The width contentSize() measured, the views are arranged at.
    double m_width = AboutDialog::kMinWidth;
    bool m_pressed = false;
    ui::PointF m_pressPosition;
};

AboutDialog::AboutDialog(Shell *shell)
    : m_shell(shell)
{
}

AboutDialog::~AboutDialog() = default;

bool AboutDialog::isOpen() const
{
    return m_window && m_window->isShown();
}

void AboutDialog::open()
{
    if (!m_window) {
        m_window = std::make_unique<ShellWindow>(m_shell, wm::WindowRole::Normal);
        m_window->setDialog(true);
        m_window->setProtectedFromControl(true);
        auto frame = std::make_unique<Frame>(this);
        m_frame = frame.get();
        m_window->setContentView(std::move(frame));
        m_window->onCloseRequested = [this] { close(); };
        // The title bar's close control asks the toolkit's window, which would
        // otherwise end the whole process.
        m_window->window()->onCloseRequested = [this] { close(); };
        m_window->window()->addShortcut(ui::NoModifier, ui::key::Escape, [this] { close(); });
    }
    refresh();
    if (!m_window->isShown())
        m_window->show();
    m_window->activate();
}

void AboutDialog::close()
{
    if (!m_window)
        return;
    m_window->hide();
    // Not from inside its own event handling.
    std::shared_ptr<ShellWindow> doomed(std::move(m_window));
    m_frame = nullptr;
    core::mainLoop()->post([doomed] {});
}

void AboutDialog::retranslate()
{
    if (m_frame)
        m_frame->retranslate();
    if (isOpen())
        refresh();
}

void AboutDialog::refresh()
{
    if (!m_window || !m_frame)
        return;
    const about::DiskInfo disk = about::systemDisk();
    const std::string unknown = tr("Unknown");
    const auto orUnknown = [&](const std::string &value) { return value.empty() ? unknown : value; };

    std::array<std::string, Frame::kRows> keys = {tr("Device model"), tr("Processor"), tr("Memory"), tr("System disk")};
    // values[0] names the device, the rest are the four rows.
    std::array<std::string, Frame::kRows + 1> values = {
        orUnknown(about::hostName()),
        orUnknown(about::computerModel()),
        orUnknown(about::processorName()),
        about::memoryBytes() > 0 ? about::formatMemory(about::memoryBytes()) : unknown,
        // What the system's partition goes by.
        disk.valid ? orUnknown(disk.partition) : unknown,
    };
    // "Used" over "Size", with the partitions of the disk other than the
    // system's counted in the used.
    const std::string usage = disk.valid ? about::formatDiskSize(disk.used) + " / " + about::formatDiskSize(disk.total)
                                         : std::string();
    m_frame->setFacts(about::distroName(), tr("Device name:"), keys, values, usage);
    if (m_window->shellSurface())
        m_window->shellSurface()->setTitle(tr("About This Computer"));

    const ui::SizeF content = m_frame->contentSize();
    const base::Size size(int(content.width), int(content.height));
    m_window->setSize(size);
    // Dead centre of the main output's screen.
    const auto &outputs = m_shell->outputs();
    if (!outputs.empty()) {
        const base::Rect &screen = outputs.front().bounds;
        m_window->setPosition(base::Point(screen.x() + (screen.width() - size.width()) / 2,
                                          screen.y() + (screen.height() - size.height()) / 2));
    }
    m_frame->requestLayout();
}

} // namespace cutefish::shell
