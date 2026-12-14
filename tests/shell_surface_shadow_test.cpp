// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "shell_surface_test_fixture.h"

TEST_F(ShellSurfaceTest, AGlassBodyInsideTheSurfaceCastsTheShadow)
{
    ShadowController shadows(&manager, &shadowProvider, &shadowDelegate);
    auto *banner = makeMappedToplevel(base::Size(396, 116));
    banner->window()->setRole(WindowRole::Notification);
    auto *surface = banner->rootSurface();
    surface->setBackgroundBlur(base::Rect(0, 0, 396, 116), 18);
    surface->commit();
    auto *shadow = dynamic_cast<decoration::Shadow *>(shadows.shadowForWindow(banner->window()));
    ASSERT_NE(nullptr, shadow);
    const base::Rect whole = shadow->shadowBounds();
    ASSERT_FALSE(whole.isEmpty());

    surface->setBackgroundBlur(base::Rect(8, 8, 380, 100), 18);
    surface->commit();
    EXPECT_EQ(whole.adjusted(8, 8, -8, -8), shadow->shadowBounds());
    EXPECT_EQ(18, shadow->node()->radius());
}

TEST_F(ShellSurfaceTest, PopupUsesTheSharedShadowControllerAndTransientStacking)
{
    ShadowController shadows(&manager, &shadowProvider, &shadowDelegate);
    auto *desktop = makeMappedToplevel(kOutput.size());
    desktop->window()->setRole(WindowRole::Desktop);
    auto *dock = makeMappedToplevel(base::Size(400, 60));
    dock->window()->setRole(WindowRole::Dock);
    dock->window()->setBounds(base::Rect(300, 740, 400, 60));
    Recorder *popupRecorder = nullptr;
    auto *popup = makeShell(&popupRecorder);
    ASSERT_TRUE(popup->setPopup(desktop, base::Rect(20, 30, 160, 120)));
    auto *surface = popup->rootSurface();
    surface->setBackgroundBlur(base::Rect(0, 0, 160, 120), 8);
    attach(surface, base::Size(160, 120));
    surface->commit();
    auto *window = popup->window();
    ASSERT_NE(nullptr, window);
    ASSERT_EQ(desktop->window(), window->transientParent());
    EXPECT_FALSE(window->isActive());
    surface->commit();
    EXPECT_FALSE(window->isResizable());
    window->maximize();
    window->minimize();
    EXPECT_EQ(WindowStateType::Normal, window->stateType());
    EXPECT_FALSE(manager.eventHandler()->beginMove(window, base::PointF(20, 30)));
    auto *shadow = dynamic_cast<decoration::Shadow *>(shadows.shadowForWindow(window));
    ASSERT_NE(nullptr, shadow);
    EXPECT_EQ(ShadowElevation::MenuOrTooltip, shadow->elevation());
    EXPECT_EQ(8, shadow->node()->radius());
    EXPECT_EQ(shadow->node(), window->node()->children().front());
    const base::Rect oldBounds = shadow->shadowBounds();
    popup->reposition(base::Rect(40, 60, 160, 120));
    ASSERT_TRUE(popup->acknowledgeConfigure(popupRecorder->serials.back()));
    surface->commit();
    EXPECT_EQ(oldBounds.translated(20, 30), shadow->shadowBounds());
    auto *submenu = makeShell();
    ASSERT_TRUE(submenu->setPopup(popup, base::Rect(140, 10, 100, 80)));
    attach(submenu->rootSurface(), base::Size(100, 80));
    submenu->rootSurface()->commit();
    manager.raise(desktop->window());
    const auto &order = manager.windows();
    EXPECT_LT(std::find(order.begin(), order.end(), window),
              std::find(order.begin(), order.end(), submenu->window()));
    EXPECT_LT(std::find(order.begin(), order.end(), submenu->window()),
              std::find(order.begin(), order.end(), dock->window()));
    const auto &sceneOrder = surfaceContainer->children();
    EXPECT_LT(std::find(sceneOrder.begin(), sceneOrder.end(), submenu->window()->node()),
              std::find(sceneOrder.begin(), sceneOrder.end(), dock->window()->node()));
    popup->clearRole();
    EXPECT_EQ(nullptr, popup->window());
    EXPECT_EQ(nullptr, submenu->window());
    EXPECT_FALSE(surface->node()->isVisible());
}

TEST_F(ShellSurfaceTest, MinimizePassesOverTheDockOnlyWithItsMinimizedArea)
{
    auto *dock = makeMappedToplevel(base::Size(400, 60));
    dock->window()->setRole(WindowRole::Dock);
    dock->window()->setBounds(base::Rect(300, 740, 400, 60));
    auto *shell = makeMappedToplevel(base::Size(400, 300));
    const auto position = [this](scene::Node *node) {
        const auto &order = surfaceContainer->children();
        return std::find(order.begin(), order.end(), node) - order.begin();
    };
    manager.restackScene();
    ASSERT_LT(position(shell->window()->node()), position(dock->window()->node()));

    shell->window()->setMinimizedGeometry(base::Rect(500, 750, 40, 30));

    manager.setDockTransitionsAbovePanels(false);
    shell->minimize();
    auto *animation = dynamic_cast<scene::WindowAnimation *>(shell->window()->node());
    ASSERT_NE(nullptr, animation);
    ASSERT_TRUE(animation->drawsAbovePanels());
    EXPECT_LT(position(animation), position(dock->window()->node()));

    shell->window()->restore();
    manager.setDockTransitionsAbovePanels(true);
    shell->minimize();
    ASSERT_TRUE(animation->drawsAbovePanels());
    EXPECT_GT(position(animation), position(dock->window()->node()));
}

TEST_F(ShellSurfaceTest, MinimizeUsesTheGenieOnlyWhenTheDockAsksForIt)
{
    auto *shell = makeMappedToplevel(base::Size(400, 300));
    shell->window()->setMinimizedGeometry(base::Rect(500, 750, 40, 30));

    manager.setMinimizeEffect(scene::MinimizeEffect::Scale);
    shell->minimize();
    auto *animation = dynamic_cast<scene::WindowAnimation *>(shell->window()->node());
    ASSERT_NE(nullptr, animation);
    EXPECT_FALSE(animation->usesGenie());

    shell->window()->restore();
    manager.setMinimizeEffect(scene::MinimizeEffect::Genie);
    shell->minimize();
    EXPECT_TRUE(animation->usesGenie());
}

TEST_F(ShellSurfaceTest, PopupClientShadowSuppressesTheSharedCompositorShadow)
{
    ShadowController shadows(&manager, &shadowProvider, &shadowDelegate);
    auto *parent = makeMappedToplevel(base::Size(400, 300));
    auto *popup = makeShell();
    ASSERT_TRUE(popup->setPopup(parent, base::Rect(20, 30, 160, 120)));
    auto *surface = popup->rootSurface();
    surface->setBackgroundBlur(base::Rect(10, 10, 160, 120), 8);
    popup->setGeometry(base::Rect(10, 10, 160, 120));
    attach(surface, base::Size(180, 140));
    surface->commit();
    auto *shadow = shadows.shadowForWindow(popup->window());
    ASSERT_NE(nullptr, shadow);
    EXPECT_EQ(ShadowElevation::None, shadow->elevation());
    popup->setGeometry(base::Rect(0, 0, 180, 140));
    surface->commit();
    EXPECT_EQ(ShadowElevation::MenuOrTooltip, shadow->elevation());
    parent->window()->setVisible(false);
    EXPECT_FALSE(popup->window()->isVisible());
    EXPECT_EQ(ShadowElevation::None, shadow->elevation());
    parent->window()->setVisible(true);
    EXPECT_EQ(ShadowElevation::MenuOrTooltip, shadow->elevation());
    takeSurface(surface).reset();
    EXPECT_EQ(nullptr, popup->window());
    takeShell(popup).reset();
}
