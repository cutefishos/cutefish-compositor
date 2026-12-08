// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "controlcenter_test_fixture.h"

TEST_F(ControlCenterTest, TheControlCentreHangsBelowTheBarAsModulesOfGlassInAFadingFrost)
{
    int changes = 0;
    base::Subscription subscription = center->panelsChanged.connect([&] { ++changes; });
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    frame();
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(1, changes);
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    ASSERT_NE(nullptr, window);
    ASSERT_NE(nullptr, window->wmWindow());
    EXPECT_TRUE(window->wmWindow()->isPopup());
    // The modules 10 from the edge and 10 below the bar, in margins where the
    // frost fades out: its spread to the left and below, up to the screen's top
    // above, behind the bar, and up to the edge.
    const base::Rect bounds = window->drawnBounds();
    EXPECT_EQ(base::Rect(1440 - kEdge - 292 - kSide, 0, kSide + 292 + kEdge, bounds.height()), bounds);
    EXPECT_EQ(ui::RectF(kSide, kTop, 292, bounds.height() - kTop - kSide), center->controlCenterPager()->frameRect());
    // The bar draws over the frost, and both over the windows.
    EXPECT_EQ(wm::StackingLayer::UnderPanel, wm::layerFor(window->wmWindow()));
    const std::vector<wm::Window *> &order = manager.windows();
    const auto at = [&](const wm::Window *w) { return std::find(order.begin(), order.end(), w) - order.begin(); };
    EXPECT_LT(at(window->wmWindow()), at(bar->wmWindow()));
    EXPECT_GT(bounds.height(), 400);
    const render::GlassParams glass = window->surface()->glass();
    EXPECT_TRUE(glass.enabled);
    EXPECT_EQ(float(kSide), glass.auraSpread);
    // The frost blurs what is behind it apart from the modules' own blur,
    // and more softly; the modules keep to theirs.
    EXPECT_EQ(float(shell::panel::kFrostSigma), glass.auraSigma);
    EXPECT_EQ(float(shell::panel::kModuleBlurSigma), glass.blurSigma);
    EXPECT_GT(glass.blurSigma, glass.auraSigma);
    EXPECT_FALSE(glass.itemsReadAura);
    // One frosted field behind all the modules, not a halo around each.
    EXPECT_TRUE(glass.auraJoined);

    // Each module is its own glass: two pills beside Now Playing, the two
    // sliders, and Do Not Disturb's pill beside two circles.
    shell::ControlCenterView *view = center->controlCenterView();
    const std::vector<render::BackdropItem> &items = window->surface()->backgroundBlurItems();
    ASSERT_EQ(8u, items.size());
    EXPECT_EQ(base::RectF(kSide, kTop, 140, 64), items[0].rect);
    EXPECT_EQ(32, items[0].radius);
    EXPECT_TRUE(items[0].circular);
    EXPECT_EQ(base::RectF(kSide, kTop + 64 + 12, 140, 64), items[1].rect);
    EXPECT_EQ(base::RectF(kSide + 152, kTop, 140, 140), items[2].rect);
    EXPECT_EQ(shell::panel::kMediaRadius, items[2].radius);
    // Continuous corners as the theme's; only the pills and circles round off.
    EXPECT_FALSE(items[2].circular);
    EXPECT_EQ(base::RectF(kSide, kTop + 152, 292, 64), items[3].rect);
    EXPECT_EQ(base::RectF(kSide, kTop + 152 + 76, 292, 64), items[4].rect);
    EXPECT_EQ(base::RectF(kSide, kTop + 152 + 2 * 76, 140, 64), items[5].rect);
    for (size_t i = 5; i < 8; ++i) {
        if (i > 5)
            EXPECT_EQ(base::RectF(kSide + 152 + (i - 6) * 76.0, kTop + 152 + 2 * 76, 64, 64), items[i].rect) << i;
        EXPECT_EQ(32, items[i].radius);
        EXPECT_TRUE(items[i].circular);
    }
    EXPECT_EQ(kTop + 152 + 2 * 76 + 64 + kSide, bounds.height());
    // Each made for its own shape.
    for (const render::BackdropItem &item : items) {
        ASSERT_TRUE(item.glass);
        EXPECT_EQ(shell::shellGlass(shell::GlassRole::Module, {item.rect.width(), item.rect.height()}), *item.glass);
        EXPECT_EQ(1.0f, item.opacity);
    }
    EXPECT_EQ(view->wirelessCard()->mapToWindow({0, 0}).x, items[0].rect.x());

    key(KEY_ESC);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(2, changes);

    center->openPanel(Panel::ControlCenter, bar.get(), base::Rect(200, 0, 40, kMenuBar));
    frames(std::chrono::milliseconds(500));
    frame();
    EXPECT_EQ(203 - kSide, center->popupWindow(Panel::ControlCenter)->drawnBounds().x());
    click(700, 600);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));

    // Near the left edge the margin stops at the screen's edge.
    center->openPanel(Panel::ControlCenter, bar.get(), base::Rect(0, 0, 40, kMenuBar));
    frames(std::chrono::milliseconds(500));
    frame();
    EXPECT_EQ(base::Rect(0, 0, kEdge + 292 + kSide, bounds.height()), center->popupWindow(Panel::ControlCenter)->drawnBounds());
    EXPECT_EQ(kEdge, center->controlCenterPager()->frameRect().x);

    // A press in the margin, beside the modules, closes it as one outside does.
    click(kEdge + 292 + 10, 100);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
}

TEST_F(ControlCenterTest, TheModulesWearOneMaterialInEitherAppearance)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const render::GlassParams light = window->surface()->glass();
    const render::GlassParams lightPill = *window->surface()->backgroundBlurItems().front().glass;
    // The frost is a soft blur under a faint black shade, in either mode.
    EXPECT_EQ(0.0f, light.auraTint[0]);
    EXPECT_FLOAT_EQ(float(shell::panel::kFrostShade), light.auraTint[3]);
    // The modules' glass is the desktop's dark grey, denser and more saturated.
    const render::GlassParams desktop = shell::wireGlass(render::glassMaterial({140, 64}, render::GlassStyle::Regular, true));
    EXPECT_EQ(desktop.tintRed, lightPill.tintRed);
    EXPECT_GT(lightPill.tintAlpha, desktop.tintAlpha);
    EXPECT_LT(lightPill.tintAlpha, 0.4f);
    EXPECT_GT(lightPill.saturation, desktop.saturation);

    ui::Theme::setCurrent(ui::Theme::dark());
    test::runFor(std::chrono::milliseconds(5));
    frame();
    // The appearance leaves the Control Center's glass alone.
    const render::GlassParams dark = window->surface()->glass();
    EXPECT_EQ(light, dark);
    const render::GlassParams darkPill = *window->surface()->backgroundBlurItems().front().glass;
    EXPECT_EQ(lightPill, darkPill);
    EXPECT_TRUE(center->controlCenterView()->darkModeCard()->isChecked());
    ui::Theme::setCurrent(ui::Theme::light());
    test::runFor(std::chrono::milliseconds(5));
}

// The curves themselves are GlassPresence's (glass_presence_test); here,
// that the window wears them and stays until they have run.
TEST_F(ControlCenterTest, ItComesAndGoesAsGlass)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    ASSERT_NE(nullptr, view);
    EXPECT_LT(view->presence().value, 1);
    frames(std::chrono::milliseconds(60));
    // Partway in: the modules and the frost behind them at the presence's
    // share, the panel still landing.
    const shell::GlassPresence presence = view->presence();
    ASSERT_GT(presence.value, 0);
    ASSERT_LT(presence.value, 1);
    const shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const render::BackdropItem first = window->surface()->backgroundBlurItems().front();
    ASSERT_TRUE(first.glass);
    EXPECT_EQ(shell::presentItem(first, shell::shellGlass(shell::GlassRole::Module, {140, 64}), presence).glass, first.glass);
    EXPECT_EQ(shell::presentSurface(shell::panel::moduleBackdrop(), presence), window->surface()->glass());
    EXPECT_GT(first.rect.width(), 140);
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(1, view->presence().value);
    EXPECT_EQ(shell::panel::moduleBackdrop(), window->surface()->glass());

    // Closed at once for everyone else, the window kept while it goes.
    key(KEY_ESC);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(nullptr, center->controlCenterView());
    frames(std::chrono::milliseconds(80));
    EXPECT_GT(view->presence().value, 0);
    EXPECT_LT(view->presence().value, 1);
    EXPECT_FALSE(view->presence().opening);

    // Opening again ends the going at once.
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(1, center->controlCenterView()->presence().value);
}

TEST_F(ControlCenterTest, APressOnAnotherWindowLetsItGoAsGlass)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    shell::ControlCenterView *view = center->controlCenterView();
    ui::Window *popup = center->popup(Panel::ControlCenter);
    ASSERT_NE(nullptr, popup);

    // The press breaks the grab; the window stays up while it goes.
    click(100, 500);
    frames(std::chrono::milliseconds(80));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_FALSE(popup->isHidden());
    EXPECT_GT(view->presence().value, 0);
    EXPECT_LT(view->presence().value, 1);
}

TEST_F(ControlCenterTest, AMenuBarPanelOnItsOwnFollowsTheAppearanceButInsideTheControlCenterKeepsItsPalette)
{
    ASSERT_FALSE(ui::Theme::current().darkMode);
    // On its own, from its menu bar icon: the light appearance's glass and
    // dark text.
    center->openPanel(Panel::Volume, bar.get(), item(240));
    frames(std::chrono::milliseconds(500));
    frame();
    shell::StatusPanelView *own = center->statusPanel(Panel::Volume);
    ASSERT_NE(nullptr, own);
    EXPECT_FALSE(shell::panel::dark(own));
    EXPECT_LT(shell::panel::textColor(own).r, 128);
    const render::GlassParams glass = center->popupWindow(Panel::Volume)->surface()->glass();
    // The panels' tinted glass: light, blurred, the lens kept but no edge lines.
    EXPECT_EQ(ui::Theme::current().highlight, shell::panel::levelFillColor(own));
    EXPECT_GT(glass.tintRed, 0.9f);
    EXPECT_LT(glass.tintAlpha, 0.6f);
    EXPECT_GE(glass.blurSigma, 4.0f);
    EXPECT_GT(glass.displacement, 0.0f);
    EXPECT_EQ(glass.rim, 0.0f);
    center->closePanels();
    frames(std::chrono::milliseconds(500));

    // As a page of the Control Center: its palette, white text, in either
    // appearance.
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    frame();
    center->controlCenterView()->soundSlider()->onDetail();
    frames(std::chrono::milliseconds(500));
    shell::StatusPanelView *page = center->controlCenterPager()->detailPage();
    ASSERT_NE(nullptr, page);
    EXPECT_TRUE(shell::panel::dark(page));
    EXPECT_EQ(255, shell::panel::textColor(page).r);
    // Levels and the selected choice: white here, the accent on its own.
    EXPECT_EQ(shell::panel::moduleOnColor(), shell::panel::levelFillColor(page));
}

TEST_F(ControlCenterTest, AHeldSliderKnobLiftsIntoALensOverItsTrack)
{
    center->openPanel(Panel::Volume, bar.get(), item(600));
    frames(std::chrono::milliseconds(500));
    auto *volume = static_cast<shell::VolumePanel *>(center->statusPanel(Panel::Volume));
    ASSERT_NE(nullptr, volume);
    shell::LevelSlider *slider = volume->slider();
    compositor::Surface *surface = center->popupWindow(Panel::Volume)->surface();
    EXPECT_TRUE(surface->contentGlassItems().empty());

    // Held: the knob swells into a clear lens over the panel's own content.
    const base::PointF point = centre(Panel::Volume, slider);
    press(point.x(), point.y());
    frames(std::chrono::milliseconds(300));
    EXPECT_DOUBLE_EQ(1, slider->lift());
    ASSERT_EQ(1u, surface->contentGlassItems().size());
    const render::BackdropItem lens = surface->contentGlassItems()[0];
    EXPECT_NEAR(shell::LevelSlider::kKnobHeight * shell::LevelSlider::kLiftedScale, lens.rect.height(), 0.01);
    EXPECT_TRUE(lens.circular);
    // Only the lens: no blur, no tint, whatever the glass setting.
    EXPECT_EQ(0, surface->contentGlass().blurSigma);
    EXPECT_EQ(0, surface->contentGlass().tintAlpha);
    EXPECT_EQ(1, surface->contentGlass().saturation);
    EXPECT_GT(surface->contentGlass().displacement, 0);
    // Nor does Reduce Transparency make it a solid over the track.
    render::setOpaqueBackdrop(render::Color {0.5, 0.5, 0.5, 1});
    EXPECT_FALSE(render::usesOpaqueBackdrop(shell::LevelSlider::knobGlassParams()));
    EXPECT_EQ(0, shell::LevelSlider::knobGlassParams().tintAlpha);
    render::setOpaqueBackdrop(std::nullopt);

    // Dragged, the lens follows the knob.
    move(point.x() + 40, point.y());
    frames(std::chrono::milliseconds(50));
    ASSERT_EQ(1u, surface->contentGlassItems().size());
    EXPECT_NEAR(lens.rect.x() + 40, surface->contentGlassItems()[0].rect.x(), 1);

    // Let go: back to the white knob, the lens gone.
    release();
    frames(std::chrono::milliseconds(300));
    EXPECT_DOUBLE_EQ(0, slider->lift());
    EXPECT_TRUE(surface->contentGlassItems().empty());
}

TEST_F(ControlCenterTest, ClosingLetsGoOfAHeldSlider)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    shell::LevelSlider *slider = center->controlCenterView()->soundSlider()->slider();
    const base::PointF point = centre(Panel::ControlCenter, slider);
    press(point.x(), point.y());
    frames(std::chrono::milliseconds(100));
    ASSERT_TRUE(slider->isPressed());

    center->closePanels();
    EXPECT_FALSE(slider->isPressed());
    frames(std::chrono::milliseconds(500));
    release();
}
