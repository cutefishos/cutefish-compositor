// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_SHELL_CONTROLCENTER_MEDIA_PANEL_H_
#define CUTEFISH_SHELL_CONTROLCENTER_MEDIA_PANEL_H_

#include <memory>

#include "shell/controlcenter/control_center_services.h"
#include "shell/controlcenter/status_panel.h"

namespace cutefish::ui {
class Animation;
class ImageView;
class Label;
} // namespace cutefish::ui

namespace cutefish::shell {

class IconButton;
class PositionBar;
class SvgIcon;
class CoverFrame;

// The media card opened out: a title bar with the way back, the cover large
// (it grows while the track plays and shrinks when it is paused), the title
// and the artist, the place reached with the times at its two ends, and the
// three transport buttons. It comes in from below and leaves downwards.
class MediaPanel : public StatusPanelView
{
public:
    explicit MediaPanel(ControlCenterServices &services);
    ~MediaPanel() override;

    void refresh() override;
    void retranslate() override;
    void opened() override;

    // The place reached, as a bar that can be pressed or dragged.
    ui::View *positionBar() const;

protected:
    double bodyHeight() const override;
    void layoutBody(double top) override;
    double bodyInkInset() const override { return 0; }

private:
    void tick();
    void animateCover(double target);
    void fadeArt();

    // True once the constructor has made every child below.
    bool built() const { return m_next != nullptr; }

    MediaState m_state;
    SvgIcon *m_cover = nullptr;
    ui::ImageView *m_art = nullptr;
    CoverFrame *m_frame = nullptr;
    ui::Label *m_title = nullptr;
    ui::Label *m_artist = nullptr;
    PositionBar *m_bar = nullptr;
    ui::Label *m_elapsed = nullptr;
    ui::Label *m_total = nullptr;
    IconButton *m_previous = nullptr;
    IconButton *m_play = nullptr;
    IconButton *m_next = nullptr;
    std::unique_ptr<ui::Animation> m_clock;
    std::unique_ptr<ui::Animation> m_grow;
    std::unique_ptr<ui::Animation> m_fade;
    double m_coverScale = 0.82;
    double m_coverFrom = 0.82;
    double m_coverTarget = 0.82;
    bool m_artReady = false;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_MEDIA_PANEL_H_
