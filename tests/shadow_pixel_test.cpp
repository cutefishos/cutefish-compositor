// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <utility>
#include <vector>

#include "compositor/compositor.h"
#include "compositor/shm_pool.h"
#include "compositor/surface.h"
#include "decoration/decoration.h"
#include "decoration/decoration_theme.h"
#include "decoration/shadow.h"
#include "decoration/shadow_node.h"
#include "render/egl_renderer.h"
#include "render/rounded_shape.h"
#include "scene/scene.h"
#include "scene/window_animation.h"
#include "shm_test_util.h"
#include "ui/bitmap.h"
#include "ui/path.h"
#include "wm/shadow_controller.h"
#include "wm/shadow_types.h"
#include "wm/shell_surface.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/wm_shadow_controller_delegate.h"

#include "egl_test_util.h"

using namespace cutefish;
using namespace cutefish::decoration;

namespace {

class ShadowPixelTest : public testing::Test
{
protected:
    static constexpr int width = 900;
    static constexpr int height = 650;
    std::unique_ptr<render::EglRenderer> renderer;
    std::unique_ptr<render::EglRenderTarget> target;

    virtual int alphaSize() const { return 8; }

    void SetUp() override
    {
        renderer = render::EglRendererTestAccess::create(alphaSize());
        ASSERT_TRUE(renderer);
        const EGLint attributes[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
        const EGLSurface surface =
                eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
        ASSERT_NE(surface, EGL_NO_SURFACE);
        target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface, nullptr,
                                                           base::Size(width, height));
        ASSERT_TRUE(renderer->beginFrame(target.get()));
    }

    void TearDown() override
    {
        if (renderer) {
            renderer->clearTextureCache();
            renderer->releaseTarget(target.get());
        }
        target.reset();
        renderer.reset();
    }

    std::vector<uint8_t> pixels()
    {
        std::vector<uint8_t> result(width * height * 4);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, result.data());
        EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
        return result;
    }

    int channel(const std::vector<uint8_t> &image, int x, int y, int c = 0)
    {
        return image[((height - 1 - y) * width + x) * 4 + c];
    }

    // Read back top-down, one texel to a pixel.
    ui::Bitmap readBack(render::Texture *texture, const base::Size &size)
    {
        return renderer->renderToImage(size, [&] {
            renderer->drawTexture(texture, base::Rect(size), 1);
        });
    }

    ui::Bitmap shadowImage(const ShadowGeometry &geometry)
    {
        const auto texture = geometry.render(*renderer);
        return texture ? readBack(texture.get(), geometry.rasterSize()) : ui::Bitmap();
    }
};

ui::Path arrowedPopup(const base::Size &size)
{
    const double body = size.height() - 9;
    ui::Path path;
    path.addRoundedRect(ui::RectF {0, 0, double(size.width()), body}, 10, 10);
    ui::Path arrow;
    arrow.moveTo(size.width() / 2.0 - 10, body - 1);
    arrow.lineTo(size.width() / 2.0 + 10, body - 1);
    arrow.lineTo(size.width() / 2.0, size.height());
    arrow.close();
    return path.united(arrow);
}

TEST_F(ShadowPixelTest, SlicesSampleTheRenderedSourceAtBothScalesAndTinySizes)
{
    Metrics metrics;
    for (int scale : {1, 2}) {
        for (const base::Size size :
             {base::Size(1, 1), base::Size(2, 31), base::Size(41, 3), base::Size(73, 91),
              base::Size(600, 400)}) {
            SCOPED_TRACE(::testing::Message()
                         << size.width() << 'x' << size.height() << '@' << scale);
            ShadowGeometry geometry(size, WindowVisualStyle::radiusFor(size),
                                    metrics.shadow(true), scale);
            const ui::Bitmap image = shadowImage(geometry);
            ASSERT_EQ(image.size(), geometry.rasterSize());
            renderer->clear({0, 0, 0, 0});
            const base::Point origin(100, 100);
            paintShadow(*renderer, geometry, origin);
            const auto actual = pixels();
            for (int i = 0; i < 9; ++i) {
                const base::Rect destination = geometry.targets()[i];
                const base::Rect source = geometry.sources()[i];
                for (int y = 0; y < destination.height(); ++y) {
                    for (int x = 0; x < destination.width(); ++x) {
                        int expected = 0;
                        if (i != 4 && !source.isEmpty()) {
                            const double u = source.x()
                                    + (x + 0.5) * source.width() / destination.width() - 0.5;
                            const double v = source.y()
                                    + (y + 0.5) * source.height() / destination.height() - 0.5;
                            const int x0 = std::clamp(int(std::floor(u)), source.left(),
                                                      source.right() - 1);
                            const int x1 = std::clamp(int(std::floor(u)) + 1, source.left(),
                                                      source.right() - 1);
                            const int y0 = std::clamp(int(std::floor(v)), source.top(),
                                                      source.bottom() - 1);
                            const int y1 = std::clamp(int(std::floor(v)) + 1, source.top(),
                                                      source.bottom() - 1);
                            const auto alpha = [&](int px, int py) {
                                return image.alpha(px, py);
                            };
                            const double fx = u - std::floor(u), fy = v - std::floor(v);
                            expected = std::lround(
                                    (1 - fy) * ((1 - fx) * alpha(x0, y0) + fx * alpha(x1, y0))
                                    + fy * ((1 - fx) * alpha(x0, y1) + fx * alpha(x1, y1)));
                        }
                        const int px = origin.x() + destination.x() + x;
                        const int py = origin.y() + destination.y() + y;
                        ASSERT_NEAR(channel(actual, px, py, 3), expected, 1) << px << ',' << py;
                        ASSERT_EQ(channel(actual, px, py), 0);
                    }
                }
            }
        }
    }
}

TEST_F(ShadowPixelTest, RoundedNodeWarmAndFreshShadowPixelsMatchThroughStyleAndScaleChanges)
{
    struct RestoreCorners {
        bool previous = render::continuousCorners();
        ~RestoreCorners() { render::setContinuousCorners(previous); }
    } restore;
    render::setContinuousCorners(true);
    Theme theme;
    ShadowNode node(&theme);
    base::Rect content(115, 104, 180, 126);
    base::Point surfaceOrigin(3, 11);
    node.setSurfaceOrigin(surfaceOrigin);
    node.setOpacity(0.65f);
    node.update(content, wm::ShadowElevation::Dock, Corners::all(), 10);

    const auto check = [&](double scale) {
        renderer->setRasterScale(scale);
        renderer->clear({0, 0, 0, 0});
        node.render(*renderer);
        const auto first = pixels();
        // Confirm that the comparison contains an actual shadow.
        bool anyAlpha = false;
        for (size_t i = 3; i < first.size(); i += 4)
            anyAlpha |= first[i] != 0;
        EXPECT_TRUE(anyAlpha);
        renderer->clear({0, 0, 0, 0});
        node.render(*renderer);
        EXPECT_EQ(pixels(), first);

        // Independent fresh geometry and a fresh renderer asset. This
        // catches a stale key/geometry even if both warm draws matched.
        renderer->clearTextureCache();
        renderer->clear({0, 0, 0, 0});
        const ShadowGeometry fresh(content.size(), node.radius(), theme.metrics().shadowFor(node.elevation()),
                                   int(std::ceil(scale)), node.corners(), node.silhouette());
        const auto bounds = node.absoluteGeometry();
        const base::PointF surface(bounds.origin() + surfaceOrigin);
        paintShadow(*renderer, fresh, bounds.origin() + base::Point(node.margins().left(), node.margins().top()),
                    node.opacity(), renderer->pixelAligned(surface) - surface);
        EXPECT_EQ(pixels(), first);
    };

    check(1.0);
    check(1.25);
    check(1.0);
    Look look;
    look.style.dock.shadow = 0.8;
    theme.setLook(look); // No node update.
    check(1.25);
    theme.setContinuousCorners(false);
    check(1.25);
    // Invalidate position/snap and geometry, including a different scale.
    content = base::Rect(108, 96, 164, 104);
    surfaceOrigin = base::Point(7, -5);
    node.setSurfaceOrigin(surfaceOrigin);
    node.update(content, wm::ShadowElevation::Active, Corners::top(), 15);
    check(1.5);
    node.releaseRenderResources();
    check(1.5);
}

TEST_F(ShadowPixelTest, AShadowStretchedFromANearbySizeStaysCloseToTheExactOne)
{
    Metrics metrics;
    const base::Point origin(100, 100);
    for (int scale : {1, 2}) {
        for (const auto &[size, near] : {std::pair {base::Size(120, 135), base::Size(120, 150)},
                                         std::pair {base::Size(90, 60), base::Size(100, 66)}}) {
            SCOPED_TRACE(::testing::Message()
                         << size.width() << 'x' << size.height() << '@' << scale);
            const ShadowGeometry exact(size, 10, metrics.shadow(true), scale);
            renderer->clear({0, 0, 0, 0});
            paintShadow(*renderer, exact, origin);
            const auto expected = pixels();
            renderer->clear({0, 0, 0, 0});
            paintStretchedShadow(*renderer, exact, base::Rect(origin, size));
            EXPECT_EQ(pixels(), expected);

            renderer->clear({0, 0, 0, 0});
            const ShadowGeometry nearby(near, 10, metrics.shadow(true), scale);
            paintStretchedShadow(*renderer, nearby, base::Rect(origin, size));
            const auto actual = pixels();
            int worst = 0;
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    if (!base::Rect(origin, size).contains(base::Point(x, y)))
                        worst = std::max(worst, std::abs(channel(actual, x, y, 3)
                                                         - channel(expected, x, y, 3)));
                }
            }
            EXPECT_LE(worst, 5);
        }
    }
}

TEST_F(ShadowPixelTest, ActualWindowSceneClearsOldCoverageAndPreservesTranslucentInterior)
{
    scene::Scene scene;
    scene.setSize({width, height});
    scene.setBackground({1, 1, 1, 1});
    compositor::Compositor compositor(scene.root());
    decoration::Theme theme;
    decoration::DecorationProvider provider(&theme);
    wm::WindowManager manager(&compositor, nullptr);
    manager.setFrameProvider(&provider);
    manager.setOutputBounds({0, 0, width, height});
    decoration::ShadowProvider shadowProvider(&theme);
    wm::WmShadowControllerDelegate shadowDelegate;
    wm::ShadowController shadowController(&manager, &shadowProvider, &shadowDelegate);
    auto surface = compositor.createSurface();
    auto *window =
            manager.createWindow(surface.get(), {.requestedSize = {300, 200}, .decorated = true});
    window->setBounds({100, 100, 302, 231});
    window->setVisible(true);
    window->activate();
    auto tint = std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 0.5f});
    tint->setGeometry({1, 30, 300, 200});
    window->node()->addChild(std::move(tint));
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    const auto active = pixels();
    EXPECT_LT(channel(active, 250, 341), 250);
    EXPECT_EQ(channel(active, 250, 200), 255);
    EXPECT_NEAR(channel(active, 250, 200, 1), 127, 1);
    window->setBounds(window->bounds().translated(400, 0));
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    auto moved = pixels();
    EXPECT_EQ(channel(moved, 250, 341), 255);
    EXPECT_LT(channel(moved, 650, 341), 250);
    window->minimize();
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    auto hidden = pixels();
    EXPECT_EQ(channel(hidden, 650, 341), 255);
    window->restore();
    window->activate();
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    EXPECT_LT(channel(pixels(), 650, 341), 250);
    manager.destroyWindow(window);
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    auto removed = pixels();
    EXPECT_EQ(channel(removed, 650, 341), 255);
    theme.clearTextures();
}

} // namespace

TEST_F(ShadowPixelTest, RendererRetiresGpuTexturesWithCacheAndOutputTarget)
{
    const ShadowStyle style {{{1, {}, 0.2f}, {0, {}, 0.1f}}};
    ShadowGeometry geometry({300, 200}, 0, style);
    paintShadow(*renderer, geometry, {100, 100});
    std::vector<GLuint> names;
    for (const auto &texture : renderer->cachedTextureSet(geometry.key(), [] {
             return render::Renderer::TextureSet {};
         })) {
        if (texture) {
            const GLuint name = static_cast<render::GlTexture *>(texture.get())->name();
            names.push_back(name);
            EXPECT_TRUE(glIsTexture(name));
        }
    }
    ASSERT_EQ(names.size(), 1u);
    for (int i = 1; i <= 16; ++i) {
        auto variant = style;
        variant[0].offset = {i, 0};
        paintShadow(*renderer, ShadowGeometry({300, 200}, 0, variant), {100, 100});
    }
    EXPECT_EQ(renderer->textureCacheSize(), render::Renderer::textureCacheLimit);
    for (GLuint name : names)
        EXPECT_FALSE(glIsTexture(name));
    renderer->releaseTarget(target.get());
    EXPECT_EQ(renderer->textureCacheSize(), 0u);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    const auto misses = renderer->textureCacheMisses();
    paintShadow(*renderer, geometry, {100, 100});
    EXPECT_EQ(renderer->textureCacheMisses(), misses + 1);
    EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
}

TEST_F(ShadowPixelTest, ActiveInactiveAndTransientOverlapUseWindowStacking)
{
    scene::Scene scene;
    scene.setSize({width, height});
    scene.setBackground({0.88f, 0.90f, 0.94f, 1});
    compositor::Compositor compositor(scene.root());
    decoration::Theme theme;
    decoration::DecorationProvider provider(&theme);
    wm::WindowManager manager(&compositor, nullptr);
    manager.setFrameProvider(&provider);
    manager.setOutputBounds({0, 0, width, height});
    decoration::ShadowProvider shadowProvider(&theme);
    wm::WmShadowControllerDelegate shadowDelegate;
    wm::ShadowController shadowController(&manager, &shadowProvider, &shadowDelegate);
    auto lowerSurface = compositor.createSurface();
    auto upperSurface = compositor.createSurface();
    auto *lower = manager.createWindow(
            lowerSurface.get(),
            {.requestedSize = {600, 440}, .title = "Inactive window", .decorated = true});
    auto *upper = manager.createWindow(
            upperSurface.get(),
            {.requestedSize = {300, 200}, .title = "Active window", .decorated = true});
    lower->setBounds({80, 80, 602, 471});
    upper->setBounds({240, 180, 302, 231});
    const auto addContent = [](wm::Window *window, const render::Color &color) {
        auto node = std::make_unique<scene::ColorNode>(color);
        node->setGeometry(window->contentBounds().translated(-window->bounds().topLeft()));
        window->node()->addChild(std::move(node));
    };
    addContent(lower, {1, 0.94f, 0.88f, 1});
    addContent(upper, {0.92f, 0.96f, 1, 1});
    ASSERT_TRUE(upper->setTransientParent(lower));
    upper->activate();
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    auto image = pixels();
    EXPECT_LT(channel(image, 390, 421), 250);
    EXPECT_EQ(channel(image, 390, 280, 2), 255);
    EXPECT_NEAR(channel(image, 150, 280), 255, 1);
    lower->activate();
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    const auto parentRaised = pixels();
    EXPECT_EQ(manager.windows().back(), upper);
    EXPECT_EQ(channel(parentRaised, 390, 280, 2), 255);
    EXPECT_LT(channel(parentRaised, 390, 421), 250);
    EXPECT_GT(channel(parentRaised, 390, 421), channel(image, 390, 421));

    ASSERT_TRUE(upper->setTransientParent(nullptr));
    manager.raise(lower);
    scene.render(*renderer);
    const auto unrelatedParentRaised = pixels();
    EXPECT_EQ(manager.windows().back(), lower);
    EXPECT_NEAR(channel(unrelatedParentRaised, 390, 280, 2), 224, 1);
    EXPECT_EQ(channel(unrelatedParentRaised, 390, 421), 255);
    manager.raise(upper);
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    auto inactive = pixels();
    EXPECT_EQ(channel(inactive, 390, 280, 2), 255);
    EXPECT_GT(channel(inactive, 390, 421), channel(image, 390, 421));
    upper->activate();
    for (auto *node : compositor.surfaceContainer()->children()) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(node))
            animation->finish();
    }
    scene.render(*renderer);
    image = pixels();
    const char *artifact = std::getenv("CUTEFISH_SHADOW_TEST_IMAGE");
    if (artifact && *artifact) {
        const ui::Bitmap bottomUp = ui::Bitmap::copyOf(image.data(), width, height, width * 4,
                                                       ui::Bitmap::Format::Rgba8888Premultiplied);
        EXPECT_TRUE(bottomUp.mirrored(false, true).savePng(artifact));
    }
    manager.destroyWindow(upper);
    manager.destroyWindow(lower);
    theme.clearTextures();
}

TEST_F(ShadowPixelTest, OffscreenSnapshotPreservesOrientationAlphaAndFramebuffer)
{
    std::unique_ptr<render::Texture> snapshot;
    const base::Rect bounds(100, 80, 40, 40);
    ASSERT_TRUE(renderer->renderToTexture(snapshot, bounds, [&] {
        renderer->fillRect({100, 80, 40, 20}, {1, 0, 0, .5f});
        renderer->fillRect({100, 100, 40, 20}, {0, 0, 1, 1});
    }));
    const auto name = static_cast<render::GlTexture *>(snapshot.get())->name();
    renderer->clear({0, 0, 0, 0});
    renderer->drawTexture(snapshot.get(), bounds, 1);
    const auto image = pixels();
    EXPECT_NEAR(channel(image, 110, 90, 0), 128, 1);
    EXPECT_NEAR(channel(image, 110, 90, 3), 128, 1);
    EXPECT_EQ(channel(image, 110, 110, 2), 255);
    EXPECT_EQ(channel(image, 110, 110, 3), 255);
    EXPECT_EQ(channel(image, 10, 10, 3), 0);
    ASSERT_TRUE(renderer->renderToTexture(snapshot, bounds, [&] {
        renderer->fillRect(bounds, {0, 1, 0, 1});
    }));
    EXPECT_EQ(static_cast<render::GlTexture *>(snapshot.get())->name(), name);
    renderer->drawTexture(snapshot.get(), bounds, .5f);
    EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
    snapshot.reset();
    EXPECT_FALSE(glIsTexture(name));
}

TEST_F(ShadowPixelTest, MinimizeLandingMatchesTheExportedThumbnailPixels)
{
    for (const double scale : {1.0, 1.25, 2.0}) {
        SCOPED_TRACE(scale);
        auto context = renderer->outputContext();
        context.scale = scale;
        context.logicalViewport = base::Rect(0, 0, base::roundToInt(width / scale),
                                                     base::roundToInt(height / scale));
        context.nativeContentRect = base::Rect(0, 0, width, height);
        renderer->setOutputContext(context);

        int64_t now = 0;
        scene::WindowAnimation animation([&] {
            return now;
        });
        const base::Rect bounds(20, 20, 300, 200), slot(101, 231, 53, 35);
        animation.setGeometry(bounds);
        auto shadow = std::make_unique<scene::ColorNode>(render::Color {0, 0, 0, .4f});
        shadow->setGeometry(base::Rect(base::Point(), bounds.size()).adjusted(-8, -8, 8, 8));
        animation.addChild(std::move(shadow));

        auto visual = std::make_unique<scene::WindowVisualNode>();
        scene::WindowVisualState state;
        state.shape = {base::RectF(base::SizeF(bounds.size())), 22};
        state.clipContent = true;
        visual->setState(state);
        for (int x = 0; x < bounds.width(); ++x) {
            const render::Color color = x % 2 ? render::Color {1, .2f, 0, .6f}
                                              : render::Color {0, .3f, 1, .4f};
            auto stripe = std::make_unique<scene::ColorNode>(color);
            stripe->setGeometry({x, 0, 1, bounds.height()});
            visual->addChild(std::move(stripe));
        }
        animation.addChild(std::move(visual));
        animation.finish();
        animation.render(*renderer);
        animation.setVisible(false);
        animation.setHoldAtEnd(true);
        animation.start(scene::WindowAnimation::Type::Minimize, bounds,
                        slot);
        ui::Bitmap image;
        animation.requestSnapshot(
                [&](const ui::Bitmap &snapshot) {
                    image = snapshot;
                },
                384);
        animation.render(*renderer);
        now = scene::WindowAnimation::duration(scene::WindowAnimation::Type::Minimize,
                                               bounds, slot);
        renderer->clear({0, 0, 0, 0});
        animation.render(*renderer);
        const auto landed = pixels();
        ASSERT_EQ(image.size(), base::Size(int(std::ceil(slot.width() * scale)),
                                      int(std::ceil(slot.height() * scale))));
        ASSERT_TRUE(animation.isHolding());

        const ui::Bitmap rgba = image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
        auto thumbnail = renderer->createTexture(rgba.size(), rgba.constBits(), int(rgba.stride()),
                                                 render::PixelFormat::Rgba8888);
        renderer->clear({0, 0, 0, 0});
        renderer->drawTextureF(thumbnail.get(), base::RectF(slot), 1);
        EXPECT_EQ(landed, pixels());
        const int centerAlpha = channel(landed, base::roundToInt(slot.center().x() * scale),
                                         base::roundToInt(slot.center().y() * scale), 3);
        EXPECT_GT(centerAlpha, 0);
        EXPECT_LT(centerAlpha, 255);
        now += 100;
        renderer->clear({0, 0, 0, 0});
        animation.render(*renderer);
        EXPECT_EQ(landed, pixels());
    }
}

TEST_F(ShadowPixelTest, RestoreStateOnlyCommitDoesNotPaintWhiteIntoDockArea)
{
    scene::Scene scene;
    scene.setBackground({0, 0, 1, 1});
    compositor::Compositor compositor(scene.root());
    wm::WindowManager manager(&compositor, nullptr);
    manager.setOutputBounds({0, 0, width, height - 100});
    auto surface = compositor.createSurface();
    wm::ShellSurface shell(&manager, surface.get());
    uint32_t serial = 0;
    shell.setConfigureCallback([&](const wm::ShellSurface::ConfigureState &) {
        return ++serial;
    });
    const int poolSize = 8 << 20;
    const int fd = testsupport::makeMemfd(poolSize);
    ASSERT_GE(fd, 0);
    const std::vector<uint8_t> white(poolSize, 255);
    EXPECT_EQ(pwrite(fd, white.data(), white.size(), 0), poolSize);
    auto pool = compositor::ShmPool::create(fd, poolSize);
    ASSERT_TRUE(pool);
    const auto commitBuffer = [&](base::Size size) {
        auto buffer = pool->createBuffer(size, 0, size.width() * 4,
                                         render::PixelFormat::Bgrx8888,
                                         nullptr);
        surface->attach(buffer, {});
        surface->damage(base::Rect(base::Point(), size));
        surface->commit();
        compositor.updateTextures(*renderer);
    };
    shell.setToplevel();
    surface->commit();
    ASSERT_TRUE(shell.acknowledgeConfigure(serial));
    commitBuffer({400, 300});
    shell.window()->setBounds({200, 150, 400, 300});
    auto *animation = dynamic_cast<scene::WindowAnimation *>(shell.window()->node());
    ASSERT_NE(animation, nullptr);
    animation->finish();
    scene.render(*renderer);
    shell.maximize();
    ASSERT_TRUE(shell.acknowledgeConfigure(serial));
    commitBuffer({width, height - 100});
    animation->finish();
    scene.render(*renderer);
    const auto maximized = pixels();
    ASSERT_EQ(channel(maximized, width / 2, height - 120, 0), 255);
    ASSERT_EQ(channel(maximized, width / 2, height - 20, 0), 0);

    shell.unmaximize();
    ASSERT_TRUE(shell.acknowledgeConfigure(serial));
    surface->commit();
    compositor.updateTextures(*renderer);
    scene.render(*renderer);
    const auto waiting = pixels();
    for (int y = height - 90; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            ASSERT_EQ(channel(waiting, x, y, 0), 0) << x << ',' << y;
            ASSERT_EQ(channel(waiting, x, y, 2), 255) << x << ',' << y;
        }
    }
    EXPECT_EQ(shell.window()->bounds(), base::Rect(200, 150, 400, 300));
    shell.setGeometry({0, 0, 400, 300});
    commitBuffer({width, height - 100});
    scene.render(*renderer);
    const auto stale = pixels();
    EXPECT_EQ(channel(stale, width / 2, height - 20, 0), 0);
    EXPECT_EQ(channel(stale, width / 2, height - 20, 2), 255);
    EXPECT_TRUE(animation->isWaitingForBoundsContent());
    commitBuffer({400, 300});
    scene.render(*renderer);
    const auto resumed = pixels();
    EXPECT_EQ(channel(resumed, width / 2, height - 20, 0), 0);
    EXPECT_EQ(channel(resumed, width / 2, height - 20, 2), 255);
    scene.root()->releaseRenderResources();
}

TEST_F(ShadowPixelTest, BackgroundBlurMatchesGaussianAndLeavesOutsideUntouched)
{
    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    renderer->drawBackgroundBlur({300, 100, 300, 400}, 24, {300, 100, 300, 400});
    const auto actual = pixels();
    EXPECT_EQ(channel(actual, 299, 300), 0);
    EXPECT_EQ(channel(actual, 601, 300), 255);
    EXPECT_NEAR(channel(actual, 450, 300), 128, 5);
    EXPECT_NEAR(channel(actual, 420, 300), 40, 5);
    EXPECT_NEAR(channel(actual, 480, 300), 215, 5);
    EXPECT_EQ(channel(actual, 450, 99), 255);
}

render::GlassParams bareGlass()
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 0;
    glass.profile = 1;
    glass.chroma = 0;
    glass.specularIntensity = 0;
    glass.sheen = 0;
    glass.ambientOcclusion = 0;
    glass.tintAlpha = 0;
    return glass;
}

TEST_F(ShadowPixelTest, OpaqueBackdropReplacesWhatTheBlurAndGlassRead)
{
    const base::Rect bounds(300, 100, 300, 400);
    const render::Color opaque {0.2f, 0.4f, 0.6f, 1};
    render::setOpaqueBackdrop(opaque);
    render::GlassParams plain;
    plain.opacity = 0.5f;
    render::GlassParams glass = bareGlass();
    glass.tintRed = 0;
    glass.tintGreen = 0;
    glass.tintBlue = 0;
    glass.tintAlpha = 0.5;
    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds);
    renderer->drawBackgroundBlur({0, 520, 300, 100}, 24, {0, 520, 300, 100}, plain);
    renderer->drawBackgroundBlur({600, 520, 300, 100}, 24, {600, 520, 300, 100}, glass);
    const auto actual = pixels();
    render::setOpaqueBackdrop(std::nullopt);
    for (int x : {310, 445, 455, 590}) {
        EXPECT_EQ(channel(actual, x, 300, 0), 51) << x;
        EXPECT_EQ(channel(actual, x, 300, 1), 102) << x;
        EXPECT_EQ(channel(actual, x, 300, 2), 153) << x;
    }
    EXPECT_EQ(channel(actual, 299, 300), 0);
    EXPECT_EQ(channel(actual, 601, 300), 255);
    EXPECT_EQ(channel(actual, 301, 101), 0);
    EXPECT_NEAR(channel(actual, 150, 570, 2), 77, 2);
    EXPECT_NEAR(channel(actual, 750, 570, 2), 77, 2);
    EXPECT_NEAR(channel(actual, 750, 570, 0), 26, 2);

    render::GlassParams exempt;
    exempt.ignoresOpaqueBackdrop = true;
    render::setOpaqueBackdrop(opaque);
    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, exempt);
    const auto exempted = pixels();
    render::setOpaqueBackdrop(std::nullopt);
    EXPECT_NEAR(channel(exempted, 450, 300), 128, 5);

    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds);
    const auto blurred = pixels();
    EXPECT_NEAR(channel(blurred, 450, 300), 128, 5);
}

TEST_F(ShadowPixelTest, GlassSofteningMatchesDiscreteGaussian)
{
    const base::Rect bounds(300, 100, 300, 400);
    auto glass = bareGlass();
    glass.displacement = 0;
    for (float sigma : {0.0f, 1.2f, 2.4f, 10.0f}) {
        glass.blurSigma = sigma;
        const float effectiveSigma = std::max(sigma, 0.05f);
        double weights[61];
        double total = 0;
        for (int i = -30; i <= 30; ++i) {
            weights[i + 30] = std::exp(-double(i * i) / (2 * effectiveSigma * effectiveSigma));
            total += weights[i + 30];
        }
        for (bool horizontal : {false, true}) {
            renderer->clear({0, 0, 0, 1});
            renderer->fillRect(horizontal ? base::Rect(450, 0, 450, height)
                                          : base::Rect(0, 300, width, height - 300),
                               {1, 1, 1, 1});
            renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
            const auto actual = pixels();
            for (int offset = -32; offset <= 32; ++offset) {
                double expected = 0;
                for (int i = -30; i <= 30; ++i) {
                    const int position = offset + i;
                    const double coverage = position < -1 ? 0
                            : position == -1              ? 0.09375
                            : position == 0               ? 0.90625
                                                          : 1;
                    expected += weights[i + 30] * coverage;
                }
                EXPECT_NEAR(channel(actual, horizontal ? 450 + offset : 450,
                                    horizontal ? 300 : 300 + offset),
                            255 * expected / total, sigma > 4 ? 3 : 2)
                        << "sigma=" << sigma << " horizontal=" << horizontal
                        << " offset=" << offset;
            }
        }
    }
}

TEST_F(ShadowPixelTest, GlassRefractionReadsTheBackdropFromFurtherInside)
{
    const base::Rect bounds(300, 100, 300, 400);
    const int radius = 150;
    const auto backdrop = [&] {
        renderer->clear({0, 0, 0, 1});
        renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    };
    render::GlassParams glass = bareGlass();
    // Zero falls back to the corner radius.
    glass.bevel = 0;
    glass.depth = 200;
    glass.displacement = 0;
    backdrop();
    renderer->drawBackgroundBlur(bounds, radius, bounds, glass);
    const auto straight = pixels();
    EXPECT_EQ(channel(straight, 445, 300), 0);
    EXPECT_EQ(channel(straight, 455, 300), 255);

    glass.displacement = 80;
    backdrop();
    renderer->drawBackgroundBlur(bounds, radius, bounds, glass);
    const auto refracted = pixels();
    EXPECT_EQ(channel(refracted, 445, 300), 255);
    EXPECT_EQ(channel(refracted, 455, 300), 0);
    EXPECT_EQ(channel(refracted, 299, 300), 0);

    glass.depth = 0.05;
    backdrop();
    renderer->drawBackgroundBlur(bounds, radius, bounds, glass);
    const auto flat = pixels();
    EXPECT_EQ(channel(flat, 445, 300), 0);
    EXPECT_EQ(channel(flat, 455, 300), 255);
}

TEST_F(ShadowPixelTest, GlassTintsTheBodyAndLeavesTheEdgeToTheOutline)
{
    const base::Rect bounds(300, 100, 300, 400);
    renderer->clear({0.5, 0.5, 0.5, 1});
    render::GlassParams glass = bareGlass();
    glass.tintRed = 0;
    glass.tintGreen = 0;
    glass.tintBlue = 0;
    glass.tintAlpha = 0.5;
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto tinted = pixels();
    EXPECT_NEAR(channel(tinted, 450, 300), 64, 2);
    EXPECT_EQ(channel(tinted, 450, 101), channel(tinted, 450, 300));
    EXPECT_EQ(channel(tinted, 450, 99), 128);

    glass.ambientOcclusion = 0.5;
    glass.ambientOcclusionRadius = 6;
    renderer->clear({0.5, 0.5, 0.5, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto occluded = pixels();
    EXPECT_LT(channel(occluded, 450, 101), channel(occluded, 450, 300) - 20);
    EXPECT_EQ(channel(occluded, 450, 110), channel(occluded, 450, 300));
}

TEST_F(ShadowPixelTest, GlassRimWrapsTheEdgeInADarkLineAndLightsTheTopInsideIt)
{
    const base::Rect bounds(300, 100, 300, 400);
    render::GlassParams glass = bareGlass();
    glass.rim = 1;
    renderer->clear({0.5, 0.5, 0.5, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto rimmed = pixels();
    const int body = channel(rimmed, 450, 300);
    EXPECT_NEAR(body, 128, 1);
    EXPECT_LT(channel(rimmed, 450, 100), body - 5);
    EXPECT_LT(channel(rimmed, 450, 499), body - 5);
    EXPECT_NEAR(channel(rimmed, 300, 300), 102, 3);
    EXPECT_NEAR(channel(rimmed, 599, 300), 102, 3);
    EXPECT_GT(channel(rimmed, 450, 101), 185);
    EXPECT_NEAR(channel(rimmed, 450, 498), 153, 4);
    EXPECT_GT(channel(rimmed, 450, 102), body);
    EXPECT_LT(channel(rimmed, 450, 102), 160);
    EXPECT_EQ(channel(rimmed, 450, 120), body);
    EXPECT_EQ(channel(rimmed, 301, 300), body);
    EXPECT_EQ(channel(rimmed, 450, 99), 128);
}

TEST_F(ShadowPixelTest, GlassRimCornerPutsTheLitHairlineInsideTheDarkOne)
{
    const base::Rect bounds(300, 100, 300, 400);
    render::GlassParams glass = bareGlass();
    glass.rim = 1;
    renderer->clear({0.5, 0.5, 0.5, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto rimmed = pixels();
    const int body = channel(rimmed, 450, 300);
    EXPECT_LT(channel(rimmed, 307, 107), body - 3);
    EXPECT_GT(channel(rimmed, 308, 108), body + 15);
}

TEST_F(ShadowPixelTest, GlassRimFadesOverANearlyWhiteBody)
{
    const base::Rect bounds(300, 100, 300, 400);
    render::GlassParams glass = bareGlass();
    glass.rim = 1;
    glass.tintRed = glass.tintGreen = glass.tintBlue = 0;
    glass.tintAlpha = 0.04f;
    renderer->clear({1, 1, 1, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto rimmed = pixels();
    const int body = channel(rimmed, 450, 300);
    EXPECT_NEAR(body, 245, 1);
    EXPECT_LE(channel(rimmed, 450, 102), body + 5);
    EXPECT_LE(channel(rimmed, 450, 104), body + 2);
}

TEST_F(ShadowPixelTest, GlassRimReflectionDarkensTheSidesAndLightsTheTopAndBottomEdges)
{
    const base::Rect bounds(300, 100, 300, 400);
    render::GlassParams glass = bareGlass();
    glass.rim = 1;
    glass.rimStyle = render::GlassRim::Reflection;
    renderer->clear({0.5, 0.5, 0.5, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto rimmed = pixels();
    const int body = channel(rimmed, 450, 300);
    EXPECT_NEAR(body, 128, 1);
    EXPECT_NEAR(channel(rimmed, 300, 300), 102, 3);
    EXPECT_NEAR(channel(rimmed, 599, 300), 102, 3);
    EXPECT_GT(channel(rimmed, 450, 100), 185);
    EXPECT_GT(channel(rimmed, 450, 499), 185);
    EXPECT_GT(channel(rimmed, 450, 102), body);
    EXPECT_LT(channel(rimmed, 450, 102), 160);
    EXPECT_EQ(channel(rimmed, 450, 120), body);
    EXPECT_EQ(channel(rimmed, 301, 300), body);
    EXPECT_EQ(channel(rimmed, 450, 99), 128);
}

TEST_F(ShadowPixelTest, GlassRimReflectionKeepsTheBackdropsHue)
{
    const base::Rect bounds(300, 100, 300, 400);
    render::GlassParams glass = bareGlass();
    glass.rim = 1;
    glass.rimStyle = render::GlassRim::Reflection;
    renderer->clear({0.2, 0.4, 0.1, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto rimmed = pixels();
    const int red = channel(rimmed, 450, 100, 0);
    const int green = channel(rimmed, 450, 100, 1);
    const int blue = channel(rimmed, 450, 100, 2);
    EXPECT_GT(green, channel(rimmed, 450, 300, 1) + 60);
    EXPECT_GT(green, red + 40);
    EXPECT_GT(red, blue);
}

TEST_F(ShadowPixelTest, GlassRimReflectionMirrorsWhatLiesPastTheFarEdge)
{
    const base::Rect bounds(300, 100, 300, 100);
    const auto backdrop = [&] {
        renderer->clear({0, 0, 0, 1});
        // Red along the bottom edge and past it.
        renderer->fillRect({0, 170, 900, 60}, {1, 0, 0, 1});
    };
    render::GlassParams glass = bareGlass();
    glass.rim = 1;
    glass.rimStyle = render::GlassRim::Reflection;
    backdrop();
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto mirrored = pixels();
    // The top line, over black, carries that red.
    EXPECT_GT(channel(mirrored, 450, 100, 0), channel(mirrored, 450, 100, 1) + 60);

    // A plain line has no colour but its own backdrop's.
    glass.rimStyle = render::GlassRim::Line;
    backdrop();
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto plain = pixels();
    EXPECT_EQ(channel(plain, 450, 101, 0), channel(plain, 450, 101, 1));
    EXPECT_EQ(channel(plain, 450, 100, 0), channel(plain, 450, 100, 1));
}

TEST_F(ShadowPixelTest, GlassRimReflectionLeavesTheBodyAndAnUnlitRimAlone)
{
    const base::Rect bounds(300, 100, 300, 400);
    const auto draw = [&](render::GlassRim style, float rim) {
        render::GlassParams glass = bareGlass();
        glass.rim = rim;
        glass.rimStyle = style;
        renderer->clear({0, 0, 0, 1});
        renderer->fillRect({0, 300, 900, 350}, {0.2, 0.6, 0.9, 1});
        renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
        return pixels();
    };
    // No rim, no reflection.
    EXPECT_TRUE(draw(render::GlassRim::Line, 0) == draw(render::GlassRim::Reflection, 0));
    // Past the strip along the edge the two styles draw the same glass.
    const auto line = draw(render::GlassRim::Line, 1);
    const auto reflection = draw(render::GlassRim::Reflection, 1);
    for (const int y : {130, 300, 470}) {
        for (int c = 0; c < 3; ++c)
            EXPECT_EQ(channel(line, 450, y, c), channel(reflection, 450, y, c)) << y;
    }
}

TEST_F(ShadowPixelTest, GlassSaturationScalesTheBackdropAroundItsLuma)
{
    const base::Rect bounds(300, 100, 300, 400);
    render::GlassParams glass = bareGlass();
    glass.saturation = 0;
    renderer->clear({0.25, 0.5, 0.75, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto grey = pixels();
    EXPECT_NEAR(channel(grey, 450, 300, 0), 119, 2);
    EXPECT_NEAR(channel(grey, 450, 300, 1), 119, 2);
    EXPECT_NEAR(channel(grey, 450, 300, 2), 119, 2);

    glass.saturation = 1.5;
    renderer->clear({0.25, 0.5, 0.75, 1});
    renderer->drawBackgroundBlur(bounds, 24, bounds, glass);
    const auto vivid = pixels();
    EXPECT_LT(channel(vivid, 450, 300, 0), 40);
    EXPECT_GT(channel(vivid, 450, 300, 2), 220);
    EXPECT_NEAR(channel(vivid, 450, 99, 0), 64, 1);
}

TEST_F(ShadowPixelTest, BlurInsideAnimationSnapshotReadsTheParentBackdrop)
{
    const base::Rect bounds(250, 150, 400, 350);
    const auto background = [&] {
        renderer->clear({0, 0, 0, 1});
        renderer->fillRect({450, 0, 450, height}, {1, 0, 0, 1});
        renderer->fillRect({0, 325, width, 325}, {0, 1, 0, 1});
    };
    background();
    renderer->drawBackgroundBlur(bounds, 20, bounds);
    const auto direct = pixels();
    background();
    std::unique_ptr<render::Texture> snapshot;
    ASSERT_TRUE(renderer->renderToTexture(snapshot, bounds.adjusted(-64, -64, 64, 64), [&] {
        renderer->drawBackgroundBlur(bounds, 20, bounds);
    }));
    renderer->drawTexture(snapshot.get(), bounds.adjusted(-64, -64, 64, 64), 1);
    const auto offscreen = pixels();
    for (const base::Point point :
         {base::Point(450, 250), base::Point(350, 325), base::Point(450, 325), base::Point(500, 450)}) {
        for (int c = 0; c < 4; ++c)
            EXPECT_NEAR(channel(direct, point.x(), point.y(), c),
                        channel(offscreen, point.x(), point.y(), c), 3);
    }
    EXPECT_GT(channel(offscreen, 450, 250, 0), 100);
    EXPECT_GT(channel(offscreen, 350, 325, 1), 100);
}

TEST_F(ShadowPixelTest, BlurClampsAtOutputEdgesAndRestoresScissorAndFramebuffer)
{
    renderer->clear({1, 0, 0, 1});
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, height - 100, 100, 100);
    GLint before = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &before);
    renderer->drawBackgroundBlur({-20, -20, 150, 150}, 0, {-20, -20, 150, 150});
    GLint after = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &after);
    EXPECT_EQ(before, after);
    EXPECT_TRUE(glIsEnabled(GL_SCISSOR_TEST));
    GLint scissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    EXPECT_EQ(scissor[2], 100);
    glDisable(GL_SCISSOR_TEST);
    const auto actual = pixels();
    EXPECT_EQ(channel(actual, 0, 0), 255);
    EXPECT_EQ(channel(actual, 99, 99), 255);
    renderer->fillRect({700, 500, 10, 10}, {0, 1, 0, 1});
    EXPECT_EQ(channel(pixels(), 705, 505, 1), 255);
}

TEST_F(ShadowPixelTest, BottomCornersAreShadowedOnlyWhenTheSilhouetteIsRounded)
{
    Metrics metrics;
    constexpr base::Size kWindow(400, 300);
    const int radius = WindowVisualStyle::radiusFor(kWindow);
    ASSERT_GT(radius, 2);

    const auto bottomLeftWedge = [&](const Corners &corners) {
        ShadowGeometry geometry(kWindow, radius, metrics.shadow(true), 1, corners);
        const ui::Bitmap image = shadowImage(geometry);
        const base::Point box(geometry.margins().left(),
                         geometry.margins().top() + geometry.canonicalSize().height() - 1);
        int total = 0;
        for (int i = 1; i <= 2; ++i)
            total += image.alpha(box.x() + i, box.y() - i);
        return total;
    };

    // Clients round their windows by 14 too; the compositor cannot ask them for it.
    EXPECT_EQ(metrics.cornerRadius, 14);
    EXPECT_EQ(WindowVisualStyle::radiusFor(kWindow), metrics.cornerRadius);

    EXPECT_GT(bottomLeftWedge(Corners::all()), 0);
    EXPECT_EQ(bottomLeftWedge(Corners::top()), 0);
    EXPECT_NE(ShadowGeometry(kWindow, radius, metrics.shadow(true), 1, Corners::all()).key(),
              ShadowGeometry(kWindow, radius, metrics.shadow(true), 1, Corners::top()).key());
}

TEST_F(ShadowPixelTest, AllCornerShapeAndTransparentInterior)
{
    Metrics metrics;
    EXPECT_EQ(WindowVisualStyle::radiusFor({10, 40}), 5);
    EXPECT_EQ(WindowVisualStyle::radiusFor({100, 4}), 2);
    const int radius = WindowVisualStyle::radiusFor({200, 160});
    ShadowGeometry geometry({200, 160}, radius, metrics.shadow(true));
    const ui::Bitmap image = shadowImage(geometry);
    ASSERT_EQ(image.size(), geometry.rasterSize());
    const base::Rect box(base::Point(geometry.margins().left(), geometry.margins().top()),
                    geometry.canonicalSize());
    const ui::Bitmap shape = renderer->renderToImage(image.size(), [&] {
        renderer->pushRoundedClip({base::RectF(box), double(radius)});
        renderer->fillRect(box, {1, 1, 1, 1});
        renderer->popRoundedClip();
    });
    EXPECT_GT(image.alpha(box.x(), box.y()), 0);
    EXPECT_GT(image.alpha(box.x(), box.bottom() - 1), 0);
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const uint32_t pixel = image.pixel(x, y);
            if (shape.alpha(x, y) == 255)
                ASSERT_EQ(pixel >> 24, 0u) << x << ',' << y;
            ASSERT_EQ(pixel & 0xffffff, 0u) << x << ',' << y;
        }
    }
}

TEST_F(ShadowPixelTest, ApertureCutsAreConstantForLinearFiltering)
{
    Metrics metrics;
    for (int scale : {1, 2}) {
        ShadowGeometry geometry({700, 500}, 11, metrics.shadow(true), scale);
        const ui::Bitmap image = shadowImage(geometry);
        ASSERT_EQ(image.size(), geometry.rasterSize());
        const base::Rect middle = geometry.sources()[4];
        const auto alpha = [&](int x, int y) {
            return image.alpha(x, y);
        };
        for (int y = 0; y < image.height(); ++y) {
            EXPECT_EQ(alpha(middle.left() - 1, y), alpha(middle.left(), y)) << y;
            EXPECT_EQ(alpha(middle.right() - 1, y), alpha(middle.right(), y)) << y;
        }
        for (int x = 0; x < image.width(); ++x) {
            EXPECT_EQ(alpha(x, middle.top() - 1), alpha(x, middle.top())) << x;
            EXPECT_EQ(alpha(x, middle.bottom() - 1), alpha(x, middle.bottom())) << x;
        }
    }
}

TEST_F(ShadowPixelTest, WideLobesFollowTheGaussianAcrossAStraightEdge)
{
    for (const auto &[sigma, scale] : {std::pair {24.0f, 1}, {9.0f, 2}, {3.2f, 1}, {1.5f, 2}}) {
        SCOPED_TRACE(::testing::Message() << sigma << '@' << scale);
        const ShadowStyle style {{{sigma, {}, 1.0f}}};
        ShadowGeometry geometry({400, 300}, 0, style, scale);
        const ui::Bitmap image = shadowImage(geometry);
        ASSERT_EQ(image.size(), geometry.rasterSize());
        const int edge = geometry.margins().left() * scale;
        const int middle = image.height() / 2;
        const float deviceSigma = sigma * scale;
        for (int x = std::max(0, edge - int(3 * deviceSigma)); x < edge; ++x) {
            const double expected =
                    255 * 0.5 * std::erfc((edge - x - 0.5) / (deviceSigma * std::sqrt(2.0)));
            EXPECT_NEAR(image.alpha(x, middle), expected, 3) << x;
        }
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 0; x < image.width() / 2; ++x)
                ASSERT_NEAR(image.alpha(x, y), image.alpha(image.width() - 1 - x, y),
                            2)
                        << x << ',' << y;
        }
    }
}

TEST_F(ShadowPixelTest, SilhouetteKeepsTheArrowAndItsStretchedRunsConstant)
{
    Metrics metrics;
    const base::Size size(160, 700);
    const auto style = metrics.shadowFor(wm::ShadowElevation::MenuOrTooltip);
    for (int scale : {1, 2}) {
        SCOPED_TRACE(scale);
        ShadowGeometry geometry(size, 0, style, scale, Corners::all(),
                                arrowedPopup(size));
        const ui::Bitmap image = shadowImage(geometry);
        ASSERT_EQ(image.size(), geometry.rasterSize());
        const auto alpha = [&](int x, int y) {
            return image.alpha(x, y);
        };
        const base::Rect middle = geometry.sources()[4];
        for (int x = 0; x < image.width(); ++x) {
            EXPECT_EQ(alpha(x, middle.top() - 1), alpha(x, middle.top())) << x;
            EXPECT_EQ(alpha(x, middle.bottom() - 1), alpha(x, middle.bottom())) << x;
        }
        const base::Point box(geometry.margins().left() * scale, geometry.margins().top() * scale);
        const int bottom = box.y() + geometry.canonicalSize().height() * scale;
        EXPECT_EQ(alpha(box.x() + 80 * scale, bottom - 4 * scale), 0);
        EXPECT_GT(alpha(box.x() + 80 * scale, bottom + 2 * scale),
                  alpha(box.x() + 40 * scale, bottom + 2 * scale));
    }
}

TEST_F(ShadowPixelTest, RenderingIgnoresAndKeepsTheCallersClipAndScale)
{
    Metrics metrics;
    ShadowGeometry geometry({300, 200}, 11, metrics.shadow(true), 2);
    const ui::Bitmap plain = shadowImage(geometry);
    ASSERT_FALSE(plain.isNull());

    renderer->clear({0, 0, 0, 0});
    renderer->setRasterScale(1.5);
    renderer->pushRoundedClip({base::RectF(0, 0, 10, 10), 5});
    const auto texture = geometry.render(*renderer);
    EXPECT_EQ(renderer->rasterScale(), 1.5);
    renderer->fillRect({0, 0, 40, 40}, {1, 0, 0, 1});
    renderer->popRoundedClip();
    renderer->setRasterScale(1);
    ASSERT_TRUE(texture);
    EXPECT_EQ(readBack(texture.get(), geometry.rasterSize()), plain);
    const auto actual = pixels();
    EXPECT_EQ(channel(actual, 7, 7), 255);
    EXPECT_EQ(channel(actual, 20, 20), 0);
    EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
}

namespace {

class OpaqueBlurPixelTest : public ShadowPixelTest
{
    int alphaSize() const override { return 0; }
};

} // namespace

TEST_F(OpaqueBlurPixelTest, BackgroundBlurReadsAnXrgbOutput)
{
    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    renderer->drawBackgroundBlur({300, 100, 300, 400}, 24, {300, 100, 300, 400});
    const auto actual = pixels();
    EXPECT_NEAR(channel(actual, 450, 300), 128, 5);
    EXPECT_NEAR(channel(actual, 420, 300), 40, 5);
    EXPECT_NEAR(channel(actual, 480, 300), 215, 5);
}

TEST_F(OpaqueBlurPixelTest, WindowSnapshotCombinesOpaqueOutputAndTransparentLayers)
{
    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
    const base::Rect bounds(300, 100, 300, 400);
    std::unique_ptr<render::Texture> snapshot;
    ASSERT_TRUE(renderer->renderToTexture(snapshot, bounds.adjusted(-64, -64, 64, 64), [&] {
        renderer->drawBackgroundBlur(bounds, 24, bounds);
    }));
    renderer->drawTexture(snapshot.get(), bounds.adjusted(-64, -64, 64, 64), 1);
    const auto actual = pixels();
    EXPECT_EQ(channel(actual, 299, 300), 0);
    EXPECT_EQ(channel(actual, 601, 300), 255);
    EXPECT_NEAR(channel(actual, 450, 300), 128, 5);
    EXPECT_NEAR(channel(actual, 420, 300), 40, 5);
    EXPECT_NEAR(channel(actual, 480, 300), 215, 5);
}

TEST_F(ShadowPixelTest, GlassItemsRenderContourAuraAndFloatingCards)
{
    renderer->clear({0, 0, 0, 1});
    const base::Rect bounds(200, 20, 400, 260);
    render::GlassParams glass = bareGlass();
    glass.blurSigma = 6;
    glass.tintRed = 1;
    glass.tintGreen = 1;
    glass.tintBlue = 1;
    glass.tintAlpha = 0.6f;
    glass.auraSpread = 32;
    glass.auraTint[0] = 1;
    glass.auraTint[1] = 1;
    glass.auraTint[2] = 1;
    glass.auraTint[3] = 0.25f;

    render::BackdropItem pill;
    pill.rect = base::RectF(240, 56, 120, 28);
    pill.radius = 14;
    pill.circular = true;
    pill.opacity = 1.0f;

    render::BackdropItem card;
    card.rect = base::RectF(240, 104, 320, 120);
    card.radius = 20;
    card.opacity = 1.0f;

    renderer->drawBackgroundBlurItems(bounds, {pill, card}, bounds, glass);
    const auto actual = pixels();
    // Beyond the 32px contour aura stays untouched black.
    EXPECT_EQ(channel(actual, 204, 160), 0);
    EXPECT_EQ(channel(actual, 400, 262), 0);
    // Contour aura outside the card's left edge fades smoothly from near-card to far-outer.
    const int nearLeft = channel(actual, 234, 160);
    const int midLeft = channel(actual, 224, 160);
    EXPECT_GT(nearLeft, midLeft);
    EXPECT_GT(midLeft, 0);
    EXPECT_LT(nearLeft, 70);
    // Rounded contour at outer corner: diagonal corner of the expanded bbox stays black (no right angle).
    EXPECT_EQ(channel(actual, 212, 226), 0);
    // Floating glass card and pill reach the 0.6 white glass tint.
    EXPECT_NEAR(channel(actual, 400, 160), 153, 4);
    EXPECT_NEAR(channel(actual, 300, 70), 153, 4);
    // Pill corners stay circular: bounding box corner is aura, not pill glass.
    EXPECT_LT(channel(actual, 241, 57), 80);
}

TEST_F(ShadowPixelTest, GlassItemsTakeTheirOwnMaterialOverTheSurfaces)
{
    renderer->clear({0, 0, 0, 1});
    const base::Rect bounds(200, 20, 400, 260);
    render::GlassParams glass = bareGlass();
    glass.displacement = 0;

    render::BackdropItem tinted;
    tinted.rect = base::RectF(240, 60, 100, 100);
    tinted.radius = 20;
    tinted.glass = glass;
    tinted.glass->tintRed = 1;
    tinted.glass->tintGreen = 1;
    tinted.glass->tintBlue = 1;
    tinted.glass->tintAlpha = 1;

    render::BackdropItem plain;
    plain.rect = base::RectF(400, 60, 100, 100);
    plain.radius = 20;

    renderer->drawBackgroundBlurItems(bounds, {tinted, plain}, bounds, glass);
    const auto actual = pixels();
    EXPECT_NEAR(channel(actual, 290, 110), 255, 2);
    EXPECT_NEAR(channel(actual, 450, 110), 0, 2);
}

TEST_F(ShadowPixelTest, AJoinedAuraIsOneFieldWithoutSeamsBetweenItsItems)
{
    const auto gapLight = [this](bool joined) {
        renderer->clear({0, 0, 0, 1});
        const base::Rect bounds(200, 20, 400, 260);
        render::GlassParams glass = bareGlass();
        glass.displacement = 0;
        glass.auraSpread = 32;
        glass.auraTint[0] = glass.auraTint[1] = glass.auraTint[2] = 1;
        glass.auraTint[3] = 1;
        glass.auraJoined = joined;
        render::BackdropItem left;
        left.rect = base::RectF(260, 80, 100, 100);
        left.radius = 20;
        render::BackdropItem right = left;
        right.rect = base::RectF(440, 80, 100, 100);
        renderer->drawBackgroundBlurItems(bounds, {left, right}, bounds, glass);
        const auto actual = pixels();
        // Midway between the two items, and past the group's outer edge.
        return std::pair {channel(actual, 400, 130), channel(actual, 230, 130)};
    };
    const auto [huggingGap, huggingOutside] = gapLight(false);
    const auto [joinedGap, joinedOutside] = gapLight(true);
    EXPECT_LT(huggingGap, 60);
    EXPECT_NEAR(joinedGap, 255, 2);
    // Outside the group both still fade the same way.
    EXPECT_NEAR(joinedOutside, huggingOutside, 2);
}

TEST_F(ShadowPixelTest, TheAuraOwnSigmaFrostsFartherThanTheGlassAndTheGlassReadsIt)
{
    const auto edgeLight = [this](float auraSigma) {
        renderer->clear({0, 0, 0, 1});
        renderer->fillRect({450, 0, 450, height}, {1, 1, 1, 1});
        const base::Rect bounds(250, 20, 400, 300);
        render::GlassParams glass = bareGlass();
        glass.blurSigma = 1;
        glass.displacement = 0;
        glass.auraSpread = 32;
        glass.auraSigma = auraSigma;
        render::BackdropItem item;
        item.rect = base::RectF(330, 100, 110, 60);
        item.radius = 30;
        item.circular = true;
        renderer->drawBackgroundBlurItems(bounds, {item}, bounds, glass);
        const auto actual = pixels();
        // In the aura beside the item, and inside the item, short of the edge.
        return std::pair {channel(actual, 446, 130), channel(actual, 430, 130)};
    };
    const auto [sharpAura, sharpGlass] = edgeLight(0);
    const auto [frostAura, frostGlass] = edgeLight(16);
    EXPECT_LT(sharpAura, 10);
    EXPECT_LT(sharpGlass, 10);
    EXPECT_GT(frostAura, sharpAura + 40);
    EXPECT_GT(frostGlass, sharpGlass + 25);
}
