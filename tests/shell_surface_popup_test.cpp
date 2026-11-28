// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "shell_surface_test_fixture.h"

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

} // namespace

TEST_F(ShellSurfaceTest, APopupIsPlacedRelativeToItsParentWindowGeometry)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(200, 150, 400, 300));

    Recorder *recorder = nullptr;
    ShellSurface *popup = makeShell(&recorder);
    ASSERT_TRUE(popup->setPopup(parent, base::Rect(20, 40, 100, 80)));
    popup->configurePopup();
    ASSERT_EQ(1u, recorder->popupConfigures.size());
    EXPECT_EQ(base::Rect(20, 40, 100, 80), recorder->popupConfigures.front());
    ASSERT_TRUE(popup->acknowledgeConfigure(recorder->serials.back()));

    attach(popup->rootSurface(), base::Size(100, 80));
    popup->rootSurface()->commit();

    ASSERT_NE(nullptr, popup->window());
    EXPECT_TRUE(popup->window()->isPopup());
    EXPECT_EQ(parent->window(), popup->window()->transientParent());
    EXPECT_EQ(parent->window(), popup->ownerWindow());
    EXPECT_EQ(base::Point(220, 190), surfacePosition(popup));
    EXPECT_EQ(popup->window(), manager.windowForSurface(popup->rootSurface()));
}

TEST_F(ShellSurfaceTest, FractionalOutputKeepsPopupCoordinatesAndIndependentViewport)
{
    compositor.setOutputScale(*compositor::OutputScale::parse("1.5"));
    manager.setOutputBounds(base::Rect(0, 0, 1280, 720));
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(200, 150, 400, 300));

    Recorder *recorder = nullptr;
    ShellSurface *popup = makeShell(&recorder);
    ASSERT_TRUE(popup->setPopup(parent, base::Rect(20, 40, 100, 80)));
    popup->configurePopup();
    ASSERT_EQ(1u, recorder->popupConfigures.size());
    EXPECT_EQ(base::Rect(20, 40, 100, 80), recorder->popupConfigures.front());
    ASSERT_TRUE(popup->acknowledgeConfigure(recorder->serials.back()));

    attach(popup->rootSurface(), base::Size(150, 120));
    popup->rootSurface()->setViewport(base::Size(100, 80));
    popup->rootSurface()->commit();

    EXPECT_EQ(popup->rootSurface()->preferredScale(), 180u);
    EXPECT_EQ(popup->rootSurface()->contentSize(), base::Size(100, 80));
    ASSERT_NE(nullptr, popup->window());
    EXPECT_TRUE(popup->window()->isPopup());
    EXPECT_EQ(parent->window(), popup->window()->transientParent());
    EXPECT_EQ(parent->window(), popup->ownerWindow());
    EXPECT_EQ(base::Point(220, 190), surfacePosition(popup));
    EXPECT_EQ(popup->window(), manager.windowForSurface(popup->rootSurface()));
}

TEST_F(ShellSurfaceTest, APopupFollowsItsParentWhenTheWindowMoves)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(200, 150, 400, 300));

    Recorder *recorder = nullptr;
    ShellSurface *popup = makeShell(&recorder);
    ASSERT_TRUE(popup->setPopup(parent, base::Rect(20, 40, 100, 80)));
    attach(popup->rootSurface(), base::Size(100, 80));
    popup->rootSurface()->commit();
    ASSERT_EQ(base::Point(220, 190), surfacePosition(popup));

    parent->window()->setBounds(base::Rect(300, 250, 400, 300));

    EXPECT_EQ(base::Point(320, 290), surfacePosition(popup));
}

TEST_F(ShellSurfaceTest, ANestedPopupAccumulatesItsParentsOffsets)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(100, 100, 400, 300));

    ShellSurface *menu = makeShell();
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();

    ShellSurface *submenu = makeShell();
    ASSERT_TRUE(submenu->setPopup(menu, base::Rect(5, 7, 60, 40)));
    attach(submenu->rootSurface(), base::Size(60, 40));
    submenu->rootSurface()->commit();

    EXPECT_EQ(base::Point(115, 127), surfacePosition(submenu));
    EXPECT_EQ(parent->window(), submenu->ownerWindow());
}

TEST_F(ShellSurfaceTest, APopupRefusesAParentCycle)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    ShellSurface *menu = makeShell();
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(0, 0, 10, 10)));

    ShellSurface *other = makeShell();
    EXPECT_FALSE(other->setPopup(other, base::Rect(0, 0, 10, 10)));
}

TEST_F(ShellSurfaceTest, RepositionMovesThePopupAndConfiguresItAgain)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(100, 100, 400, 300));

    Recorder *recorder = nullptr;
    ShellSurface *popup = makeShell(&recorder);
    ASSERT_TRUE(popup->setPopup(parent, base::Rect(10, 20, 100, 80)));
    attach(popup->rootSurface(), base::Size(100, 80));
    popup->rootSurface()->commit();

    const base::Point before = surfacePosition(popup);
    popup->reposition(base::Rect(50, 60, 100, 80));

    ASSERT_EQ(1u, recorder->popupConfigures.size());
    EXPECT_EQ(base::Rect(50, 60, 100, 80), recorder->popupConfigures.back());
    EXPECT_EQ(before, surfacePosition(popup));
    ASSERT_TRUE(popup->acknowledgeConfigure(recorder->serials.back()));
    EXPECT_EQ(before, surfacePosition(popup));
    popup->rootSurface()->commit();
    EXPECT_EQ(base::Point(150, 160), surfacePosition(popup));
}

TEST_F(ShellSurfaceTest, APressOutsideAGrabbingPopupDismissesTheChainAndIsNotDelivered)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(0, 0, 400, 300));

    Recorder *menuRecorder = nullptr;
    ShellSurface *menu = makeShell(&menuRecorder);
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    menu->grab();
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();
    compositor.updateTextures(renderer);
    ASSERT_EQ(1u, manager.popupGrabs().size());

    EXPECT_FALSE(manager.onPointerButton(at(1), base::PointF(50, 60), BTN_LEFT, true));
    EXPECT_EQ(0, menuRecorder->closes);

    EXPECT_TRUE(manager.onPointerButton(at(2), base::PointF(300, 250), BTN_LEFT, true));
    EXPECT_EQ(1, menuRecorder->closes);
    EXPECT_TRUE(manager.popupGrabs().empty());
}

TEST_F(ShellSurfaceTest, APressOnAGrablessChildOfAGrabbingPopupKeepsTheChain)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(0, 0, 400, 300));

    Recorder *menuRecorder = nullptr;
    ShellSurface *menu = makeShell(&menuRecorder);
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    menu->grab();
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();

    ShellSurface *tip = makeShell();
    ASSERT_TRUE(tip->setPopup(menu, base::Rect(150, 0, 60, 40)));
    attach(tip->rootSurface(), base::Size(60, 40));
    tip->rootSurface()->commit();
    compositor.updateTextures(renderer);
    ASSERT_EQ(1u, manager.popupGrabs().size());

    EXPECT_FALSE(manager.onPointerButton(at(1), base::PointF(180, 40), BTN_LEFT, true));
    EXPECT_EQ(0, menuRecorder->closes);
    EXPECT_EQ(1u, manager.popupGrabs().size());
}

TEST_F(ShellSurfaceTest, APressOnTheCaptureInterfaceLeavesAGrabbingPopupOpen)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(0, 0, 400, 300));

    Recorder *menuRecorder = nullptr;
    ShellSurface *menu = makeShell(&menuRecorder);
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    menu->grab();
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();
    compositor.updateTextures(renderer);
    ASSERT_EQ(1u, manager.popupGrabs().size());

    ShellSurface *capture = makeMappedToplevel(base::Size(400, 300));
    capture->window()->setRole(WindowRole::Capture);
    capture->window()->setBounds(base::Rect(0, 0, 400, 300));
    compositor.updateTextures(renderer);

    EXPECT_FALSE(manager.onPointerButton(at(1), base::PointF(300, 250), BTN_LEFT, true));
    EXPECT_EQ(0, menuRecorder->closes);
    EXPECT_EQ(1u, manager.popupGrabs().size());
}

TEST_F(ShellSurfaceTest, DestroyingAPopupParentLeavesTheChainSafeToTearDown)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    ShellSurface *menu = makeShell();
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    menu->grab();
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();

    compositor::Surface *parentSurface = parent->rootSurface();
    takeSurface(parentSurface).reset();

    EXPECT_EQ(nullptr, menu->ownerWindow());
    EXPECT_TRUE(manager.windows().empty());
    shells.clear();
}

TEST_F(ShellSurfaceTest, DismissingAGrabChainSurvivesTheWholeChainBeingDestroyed)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    parent->window()->setBounds(base::Rect(0, 0, 400, 300));

    ShellSurface *menu = makeShell();
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    menu->grab();
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();

    ShellSurface *submenu = makeShell();
    ASSERT_TRUE(submenu->setPopup(menu, base::Rect(5, 5, 60, 40)));
    submenu->grab();
    attach(submenu->rootSurface(), base::Size(60, 40));
    submenu->rootSurface()->commit();
    compositor.updateTextures(renderer);
    ASSERT_EQ(2u, manager.popupGrabs().size());

    std::unique_ptr<ShellSurface> ownedMenu;
    std::unique_ptr<ShellSurface> ownedSubmenu;
    submenu->setCloseCallback([&] {
        ownedSubmenu = takeShell(submenu);
        ownedMenu = takeShell(menu);
        ownedSubmenu.reset();
        ownedMenu.reset();
    });

    EXPECT_TRUE(manager.onPointerButton(at(1), base::PointF(350, 250), BTN_LEFT, true));

    EXPECT_TRUE(manager.popupGrabs().empty());
    EXPECT_EQ(1u, manager.windows().size());
}

TEST_F(ShellSurfaceTest, AGrabbingPopupLeavesTheGrabChainWhenItUnmaps)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    ShellSurface *menu = makeShell();
    ASSERT_TRUE(menu->setPopup(parent, base::Rect(10, 20, 100, 80)));
    menu->grab();
    attach(menu->rootSurface(), base::Size(100, 80));
    menu->rootSurface()->commit();
    ASSERT_EQ(1u, manager.popupGrabs().size());

    menu->rootSurface()->attach(nullptr, {});
    menu->rootSurface()->commit();

    EXPECT_TRUE(manager.popupGrabs().empty());
}

TEST_F(ShellSurfaceTest, AClientGrabAndAShellMenuGrabDismissEachOther)
{
    const int client = 0;
    ShellSurface *application = makeMappedToplevel(base::Size(400, 300));
    ShellSurface *bar = makeMappedToplevel(base::Size(800, 30));

    ShellSurface *shellMenu = makeShell();
    ASSERT_TRUE(shellMenu->setPopup(bar, base::Rect(10, 30, 100, 80)));
    int shellMenuCloses = 0;
    shellMenu->setCloseCallback([&] {
        ++shellMenuCloses;
    });
    shellMenu->grab();
    ASSERT_EQ(1u, manager.popupGrabs().size());

    ShellSurface *clientMenu = makeShell();
    ASSERT_TRUE(clientMenu->setPopup(application, base::Rect(10, 20, 100, 80)));
    int clientMenuCloses = 0;
    clientMenu->setCloseCallback([&] {
        ++clientMenuCloses;
    });
    clientMenu->grab(&client);
    EXPECT_EQ(1, shellMenuCloses);
    ASSERT_EQ(1u, manager.popupGrabs().size());
    EXPECT_EQ(clientMenu, manager.popupGrabs().front());

    ShellSurface *nextShellMenu = makeShell();
    ASSERT_TRUE(nextShellMenu->setPopup(bar, base::Rect(120, 30, 100, 80)));
    nextShellMenu->grab();
    EXPECT_EQ(1, clientMenuCloses);
    ASSERT_EQ(1u, manager.popupGrabs().size());
    EXPECT_EQ(nextShellMenu, manager.popupGrabs().front());
}

namespace {

void unmap(ShellSurface *shell)
{
    shell->rootSurface()->attach(nullptr, {});
    shell->rootSurface()->commit();
}

} // namespace

TEST_F(ShellSurfaceTest, AnUnmappedParentCountsAsNoParentAndIsNotRestoredLater)
{
    Recorder *recorder = nullptr;
    ShellSurface *parent = makeShell(&recorder);
    parent->setToplevel();
    ShellSurface *child = makeMappedToplevel(base::Size(200, 100));

    EXPECT_TRUE(child->setTransientParent(parent));
    EXPECT_EQ(nullptr, child->transientParent());
    EXPECT_EQ(nullptr, child->window()->transientParent());

    parent->rootSurface()->commit();
    ASSERT_TRUE(parent->acknowledgeConfigure(recorder->serials.back()));
    attach(parent->rootSurface(), base::Size(300, 200));
    parent->rootSurface()->commit();
    ASSERT_TRUE(parent->window());
    EXPECT_EQ(nullptr, child->transientParent());
    EXPECT_EQ(nullptr, child->window()->transientParent());
}

TEST_F(ShellSurfaceTest, UnmappingAParentPromotesItsChildrenForGood)
{
    ShellSurface *grandparent = makeMappedToplevel(base::Size(400, 300));
    Recorder *parentRecorder = nullptr;
    ShellSurface *parent = makeMappedToplevel(base::Size(300, 200), &parentRecorder);
    ShellSurface *child = makeMappedToplevel(base::Size(200, 100));
    ASSERT_TRUE(parent->setTransientParent(grandparent));
    ASSERT_TRUE(child->setTransientParent(parent));
    ASSERT_EQ(parent->window(), child->window()->transientParent());

    unmap(parent);
    EXPECT_EQ(grandparent, child->transientParent());
    EXPECT_EQ(grandparent->window(), child->window()->transientParent());
    EXPECT_EQ(grandparent, parent->transientParent());

    parent->rootSurface()->commit();
    ASSERT_TRUE(parent->acknowledgeConfigure(parentRecorder->serials.back()));
    attach(parent->rootSurface(), base::Size(300, 200));
    parent->rootSurface()->commit();
    ASSERT_TRUE(parent->window());
    EXPECT_EQ(grandparent->window(), parent->window()->transientParent());
    EXPECT_EQ(grandparent, child->transientParent());
    EXPECT_EQ(grandparent->window(), child->window()->transientParent());
}

TEST_F(ShellSurfaceTest, UnmappingARootParentUnparentsItsChildren)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(300, 200));
    ShellSurface *child = makeMappedToplevel(base::Size(200, 100));
    ASSERT_TRUE(child->setTransientParent(parent));

    unmap(parent);
    EXPECT_EQ(nullptr, child->transientParent());
    EXPECT_EQ(nullptr, child->window()->transientParent());
}

TEST_F(ShellSurfaceTest, DestroyingTheRoleOrTheShellLeavesNoDanglingParent)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(300, 200));
    Recorder *pendingRecorder = nullptr;
    ShellSurface *pending = makeShell(&pendingRecorder);
    pending->setToplevel();
    ASSERT_TRUE(pending->setTransientParent(parent));
    ASSERT_EQ(parent, pending->transientParent());

    parent->clearRole();
    EXPECT_EQ(nullptr, pending->transientParent());
    pending->rootSurface()->commit();
    ASSERT_TRUE(pending->acknowledgeConfigure(pendingRecorder->serials.back()));
    attach(pending->rootSurface(), base::Size(200, 100));
    pending->rootSurface()->commit();
    ASSERT_TRUE(pending->window());
    EXPECT_EQ(nullptr, pending->window()->transientParent());

    ShellSurface *doomedParent = makeMappedToplevel(base::Size(300, 200));
    ShellSurface *child = makeMappedToplevel(base::Size(200, 100));
    ASSERT_TRUE(child->setTransientParent(doomedParent));
    takeShell(doomedParent).reset();
    EXPECT_EQ(nullptr, child->transientParent());
    EXPECT_EQ(nullptr, child->window()->transientParent());

    ShellSurface *survivor = makeMappedToplevel(base::Size(300, 200));
    ShellSurface *doomedChild = makeMappedToplevel(base::Size(200, 100));
    ASSERT_TRUE(doomedChild->setTransientParent(survivor));
    takeShell(doomedChild).reset();
    unmap(survivor);
    survivor->clearRole();
}
