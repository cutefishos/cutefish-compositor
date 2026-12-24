// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/wm/desks/desk_animation_base.h and
//           desk_animation_impl.h
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#ifndef CUTEFISH_WM_DESKS_DESK_ANIMATION_H_
#define CUTEFISH_WM_DESKS_DESK_ANIMATION_H_

#include <map>
#include <optional>
#include <set>

#include "base/signal.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "wm/desks/desks_controller.h"

namespace cutefish::scene {
class Node;
class WallpaperNode;
} // namespace cutefish::scene

namespace cutefish::wm {

class Desk;

class DeskAnimationBase
{
public:
    static constexpr int kEndingScreenshotTimeoutMs = 500;

    DeskAnimationBase(DesksController *controller, int endingDesk,
                      bool isContinuousGestureAnimation);
    virtual ~DeskAnimationBase();

    int endingDeskIndex() const { return m_endingDesk; }
    // -1 unless fingers pull the strip.
    int chosenDeskIndex() const { return m_chosenDesk; }

    // Phase (1), and with it the ending desk's activation.
    void launch();

    void finishNow() { activateTargetDeskWithoutAnimation(); }

    // False when the animation cannot, and the caller has to start another.
    virtual bool replace(bool movingLeft, DesksSwitchSource source) { return false; }
    virtual bool updateSwipeAnimation(double deskDelta, double timeMs) { return false; }
    virtual bool endSwipeAnimation(double timeMs) { return false; }

protected:
    // False when there are no starting frames.
    virtual bool startNode() = 0;
    virtual void onStartingDeskScreenshotTakenInternal(int endingDesk) = 0;
    virtual void onDeskSwitchAnimationFinishedInternal() = 0;

    void takeEndingScreenshot(int desk);
    // Live strip: keeps every desk on the switch node's strip visible, each
    // offset to its slot at the strip's current position, for each frame.
    // In the overview the strip position instead slides the presented
    // items of the two desks it straddles.
    void beginLiveStrip(bool inOverview);
    // Captures one desk's windows at their real geometry before it slides
    // in, so its first visible frames blit ready textures instead of
    // waking, uploading and blurring all at once.
    void warmDesk(int deskIndex);
    // Captures the desktop icons and menu bar windows once per live
    // strip, so a copy of each can slide in with every desk but the
    // starting one instead of popping in only when the strip lands.
    void captureLiveDesktopWindows();
    // Captures the menu bar as shown on one desk: temporarily makes
    // that desk active so the app menus draw for its active window,
    // then restores. The bar picture is per-desk content.
    std::unique_ptr<render::Texture> captureMenuBarForDesk(int deskIndex, const base::Rect &bounds,
                                                           render::Renderer &renderer);
    // Whether the desk's would-be active window is fullscreen, which is
    // what hides the menu bar there (see the layout's own reading).
    bool fullscreenOnDesk(const Desk *desk, const base::Rect &output) const;
    void applyLiveStrip(double position);
    void clearLiveStrip();
    void stopScreenshotTimeout() { m_screenshotTimeout.stop(); }
    void onEndingDeskScreenshotTaken();
    void onDeskSwitchAnimationFinished();
    void activateDeskDuringAnimation(Desk *desk, bool updateWindowActivation);
    // Destroys this animation.
    void activateTargetDeskWithoutAnimation();

    DesksController *m_controller = nullptr;
    scene::DeskSwitchNode *m_node = nullptr;
    std::optional<base::Subscription> m_liveSubscription;
    std::set<int> m_liveDesks;
    bool m_overviewStrip = false;
    std::set<int> m_warmedDesks;
    // The desk the strip started on: the original wallpaper layer and the
    // desktop-icon window slide out with it, clones slide in for the rest.
    int m_liveOriginDesk = -1;
    struct LiveWallpaper {
        base::Rect geometry;
        std::map<int, scene::Node *> clones;
    };
    std::map<scene::WallpaperNode *, LiveWallpaper> m_liveWallpapers;
    struct LiveDesktopWindow {
        base::Rect bounds;
        std::unique_ptr<render::Texture> texture;
        // Per-desk pictures (the menu bar's app menus differ per desk).
        std::map<int, std::unique_ptr<render::Texture>> deskTextures;
        std::map<int, scene::Node *> clones;
    };
    std::map<Window *, LiveDesktopWindow> m_liveDesktopWindows;
    // Dock/menu-bar windows whose rise (leaving a desk where they sit
    // sunk) or sink (arriving at one) the strip is driving this frame;
    // released when the strip ends. Everywhere else the bars simply
    // stay where they are.
    std::set<Window *> m_liveShellWindows;
    int m_endingDesk = -1;
    int m_chosenDesk = -1;
    const bool m_isContinuousGestureAnimation;

private:
    void releaseNode();

    base::Timer m_screenshotTimeout;
    bool m_finished = false;
    base::WeakPtrFactory<DeskAnimationBase> m_weakFactory {this};
};

class DeskActivationAnimation : public DeskAnimationBase
{
public:
    DeskActivationAnimation(DesksController *controller, int startingDesk, int endingDesk,
                            DesksSwitchSource source, bool updateWindowActivation, bool live);

    bool replace(bool movingLeft, DesksSwitchSource source) override;
    bool updateSwipeAnimation(double deskDelta, double timeMs) override;
    bool endSwipeAnimation(double timeMs) override;

protected:
    bool startNode() override;
    void onStartingDeskScreenshotTakenInternal(int endingDesk) override;
    void onDeskSwitchAnimationFinishedInternal() override;

private:
    void prepareDeskForScreenshot(int index);

    const DesksSwitchSource m_source;
    const bool m_updateWindowActivation;
    const int m_startingDesk;
    const scene::DeskSwitchNode::Type m_type;
    const bool m_live;
};

class DeskRemovalAnimation : public DeskAnimationBase
{
public:
    DeskRemovalAnimation(DesksController *controller, int deskToRemove, int deskToActivate);

protected:
    bool startNode() override;
    void onStartingDeskScreenshotTakenInternal(int endingDesk) override;
    void onDeskSwitchAnimationFinishedInternal() override;

private:
    const int m_deskToRemove;
};

} // namespace cutefish::wm

#endif // CUTEFISH_WM_DESKS_DESK_ANIMATION_H_
