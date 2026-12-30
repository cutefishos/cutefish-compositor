// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <GLES3/gl3.h>
#include <gtest/gtest.h>

#include "egl_test_util.h"
#include "render/damage.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "base/geometry.h"
#include "ui/bitmap.h"

using namespace cutefish;

namespace cutefish::render {
class EglRenderTargetTestAccess {
public:
    static void poison(EglRenderTarget &target) { target.m_requiresRecreation = true; }
};
} // namespace cutefish::render

namespace {
EGLSurface rejectedBinding = EGL_NO_SURFACE;
unsigned rejectedBindCount = 0;

struct RejectBinding {
    explicit RejectBinding(EGLSurface surface)
    {
        rejectedBinding = surface;
        rejectedBindCount = 0;
    }
    ~RejectBinding() { rejectedBinding = EGL_NO_SURFACE; }
};
} // namespace

extern "C" EGLBoolean EGLAPIENTRY __real_eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
extern "C" EGLBoolean EGLAPIENTRY __wrap_eglMakeCurrent(EGLDisplay display, EGLSurface draw,
                                                        EGLSurface read, EGLContext context)
{
    if (rejectedBinding != EGL_NO_SURFACE && (draw == rejectedBinding || read == rejectedBinding)) {
        ++rejectedBindCount;
        return EGL_FALSE;
    }
    return __real_eglMakeCurrent(display, draw, read, context);
}

TEST(DamagePixels, RetiringAnUnusableTargetDoesNotRebindItsSurface)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size {20, 20};
    auto old = render::EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), size);
    ASSERT_TRUE(old);
    renderer->setOutputContext({"test", base::Rect(size), size, 1});
    ASSERT_TRUE(renderer->beginFrame(old.get()));
    renderer->cancelFrame();
    const EGLSurface oldSurface = old->eglSurface();
    ASSERT_EQ(eglGetCurrentSurface(EGL_DRAW), oldSurface);
    render::EglRenderTargetTestAccess::poison(*old);
    {
        RejectBinding reject(oldSurface);
        EXPECT_FALSE(renderer->beginFrame(old.get()));
        // Texture upload must not need the unusable window.
        const uint8_t pixel[4] = {255, 0, 0, 255};
        auto texture = renderer->createTexture({1, 1}, pixel);
        EXPECT_TRUE(texture);
        renderer->releaseTarget(old.get());
        EXPECT_NE(eglGetCurrentSurface(EGL_DRAW), oldSurface);
        EXPECT_NE(eglGetCurrentSurface(EGL_READ), oldSurface);
        EXPECT_EQ(rejectedBindCount, 0u);
        old.reset();
    }
    auto next = render::EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), size);
    ASSERT_TRUE(next);
    ASSERT_TRUE(renderer->beginFrame(next.get()));
    renderer->clear({0, 1, 0, 1});
    uint8_t pixel[4] {};
    glReadPixels(10, 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    EXPECT_EQ(pixel[0], 0);
    EXPECT_EQ(pixel[1], 255);
    EXPECT_EQ(pixel[2], 0);
    EXPECT_EQ(pixel[3], 255);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    EXPECT_TRUE(renderer->endFrame());
    renderer->releaseTarget(next.get());
}

TEST(DamagePixels, PartialFramesMatchCompleteCaptureAcrossScaleAndRotation)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(100, 100);
    const EGLint attributes[] = {EGL_WIDTH, 100, EGL_HEIGHT, 100, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    for (double scale : {1.0, 1.25, 1.5, 1.75}) {
        for (uint32_t rotation = 0; rotation < 4; ++rotation) {
            scene::Scene scene;
            scene.setSize({200, 200});
            auto *moving = scene.root()->addChild(
                    std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
            auto *glass = scene.root()->addChild(
                    std::make_unique<scene::ColorNode>(render::Color {0, 1, 0, 0.5}));
            glass->setGeometry({-30, 20, 40, 40});
            render::OutputRenderContext context {"test", base::Rect(-40, 10, 100, 100), size, scale,
                                                 rotation};
            renderer->setOutputContext(context);
            ASSERT_TRUE(renderer->beginFrame(target.get()));
            scene::DamageTracker tracker;
            for (int frame = 0; frame < 12; ++frame) {
                moving->setGeometry({-35 + frame, 15 + frame, 10 + frame, 15});
                if (frame == 5)
                    moving->setVisible(false);
                if (frame == 6)
                    moving->setVisible(true);
                const auto damage = tracker.update(*scene.root(), context.logicalViewport);
                const auto physical = render::physicalDamage(damage, context, size);
                render::EglRendererTestAccess::applyRepaint(*renderer, physical);
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
                ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
                glReadPixels(0, 0, 100, 100, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
                partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
                const auto complete = renderer->captureFrame([&] {
                    scene.render(*renderer);
                });
                EXPECT_EQ(partial, complete)
                        << "scale=" << scale << " rotation=" << rotation << " frame=" << frame;
                EXPECT_TRUE(glIsEnabled(GL_SCISSOR_TEST));
            }
            renderer->cancelFrame();
        }
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, MissingBufferAgeForcesCompleteRepaint)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const EGLint attributes[] = {EGL_WIDTH, 20, EGL_HEIGHT, 20, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, base::Size(20, 20));
    renderer->setOutputContext({"test", base::Rect(0, 0, 20, 20), {20, 20}, 1});
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->prepareDamage(base::Rect(2, 2, 1, 1), {});
    renderer->clear({0, 0, 1, 1});
    uint8_t pixel[4];
    glReadPixels(19, 19, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    EXPECT_EQ(pixel[2], 255);
    renderer->cancelFrame();
    EXPECT_FALSE(glIsEnabled(GL_SCISSOR_TEST));
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, FilteredTextureDamageMatchesFullFrame)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const EGLint attributes[] = {EGL_WIDTH, 100, EGL_HEIGHT, 100, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, base::Size(100, 100));
    for (double scale : {1.25, 1.5, 1.75, 2.0}) {
        scene::Scene scene;
        scene.setSize({100, 100});
        auto *node = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        node->setGeometry({3, 5, 32, 32});
        render::OutputRenderContext context {"test", base::Rect(0, 0, 100, 100), {100, 100}, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(32 * 32 * 4, 255);
        std::shared_ptr<render::Texture> texture = renderer->createTexture({32, 32}, pixels.data());
        node->setTexture(texture);
        scene::DamageTracker tracker;
        for (int frame = 0; frame < 12; ++frame) {
            const int x = 5 + frame, y = 8;
            pixels[(y * 32 + x) * 4] = 0;
            pixels[(y * 32 + x) * 4 + 1] = 0;
            ASSERT_TRUE(renderer->updateTexture(texture.get(), pixels.data(), 128,
                                                render::PixelFormat::Rgba8888));
            node->notifyDamage(base::Rect(x, y, 1, 1));
            const auto damage = tracker.update(*scene.root(), context.logicalViewport);
            render::EglRendererTestAccess::applyRepaint(
                    *renderer, render::physicalDamage(damage, context, {100, 100}));
            renderer->clear(scene.background());
            scene.root()->render(*renderer);
            ui::Bitmap partial(100, 100, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, 100, 100, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
            partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
            const auto complete = renderer->captureFrame([&] {
                scene.render(*renderer);
            });
            EXPECT_EQ(partial, complete) << "scale=" << scale << " frame=" << frame;
        }
        renderer->cancelFrame();
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, MovingNativeDensitySurfaceLeavesNoColumnBehind)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const EGLint attributes[] = {EGL_WIDTH, 100, EGL_HEIGHT, 100, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, base::Size(100, 100));
    for (double scale : {1.25, 1.5, 1.75}) {
        for (uint32_t rotation = 0; rotation < 4; ++rotation) {
            scene::Scene scene;
            scene.setSize({100, 100});
            auto *node = static_cast<scene::SurfaceNode *>(
                    scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
            const base::Size logical(33, 25);
            const base::Size device(base::roundToInt(logical.width() * scale), base::roundToInt(logical.height() * scale));
            std::vector<uint8_t> pixels(device.width() * device.height() * 4, 255);
            render::OutputRenderContext context {"test", base::Rect(0, 0, 100, 100), {100, 100},
                                                 scale, rotation};
            renderer->setOutputContext(context);
            ASSERT_TRUE(renderer->beginFrame(target.get()));
            node->setTexture(renderer->createTexture(device, pixels.data()));
            scene::DamageTracker tracker;
            for (int frame = 0; frame < 8; ++frame) {
                node->setGeometry({base::Point(3 + frame, 5 + frame), logical});
                const auto damage = tracker.update(*scene.root(), context.logicalViewport);
                render::EglRendererTestAccess::applyRepaint(
                        *renderer, render::physicalDamage(damage, context, {100, 100}));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
                ui::Bitmap partial(100, 100, ui::Bitmap::Format::Rgba8888Premultiplied);
                glReadPixels(0, 0, 100, 100, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
                partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
                const auto complete = renderer->captureFrame([&] {
                    scene.render(*renderer);
                });
                EXPECT_EQ(partial, complete)
                        << "scale=" << scale << " rotation=" << rotation << " frame=" << frame;
            }
            renderer->cancelFrame();
        }
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, BlurInputHaloMatchesCompleteFrame)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, base::Size(400, 400));
    for (double scale : {1.0, 1.25, 1.5}) {
        scene::Scene scene;
        scene.setSize({400, 400});
        auto *moving = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
        auto *blur = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        blur->setGeometry({150, 150, 32, 32});
        blur->setBackgroundBlur({0, 0, 32, 32}, 30);
        render::OutputRenderContext context {"test", base::Rect(0, 0, 400, 400), {400, 400}, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(32 * 32 * 4, 0);
        blur->setTexture(renderer->createTexture({32, 32}, pixels.data()));
        scene::DamageTracker tracker;
        for (int frame = 0; frame < 4; ++frame) {
            moving->setGeometry({120 + frame * 10, 130, 20, 90});
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const auto physical = render::coverSamples(
                    render::physicalDamage(damage, context, {400, 400}), tracker.samples(),
                    context, {400, 400});
            if (frame)
                EXPECT_LT(physical.width() * physical.height(), 400 * 400);
            render::EglRendererTestAccess::applyRepaint(*renderer, physical);
            renderer->clear(scene.background());
            scene.root()->render(*renderer);
            ui::Bitmap partial(400, 400, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
            partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
            const auto complete = renderer->captureFrame([&] {
                scene.render(*renderer);
            });
            EXPECT_EQ(partial, complete) << "scale=" << scale << " frame=" << frame;
        }
        renderer->cancelFrame();
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, ARepaintReachingABlurRedrawsItFromAllItReads)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(400, 400);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    scene::Scene scene;
    scene.setSize(size);
    auto *strip = scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
    strip->setGeometry({160, 110, 12, 100});
    auto *blur = static_cast<scene::SurfaceNode *>(
            scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
    blur->setGeometry({150, 150, 32, 32});
    blur->setBackgroundBlur({0, 0, 32, 32}, 30);
    auto *left = scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
    auto *right = scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {0, 0, 1, 1}));
    const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, 1};
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    std::vector<uint8_t> pixels(32 * 32 * 4, 0);
    blur->setTexture(renderer->createTexture({32, 32}, pixels.data()));
    scene::DamageTracker tracker;
    for (int frame = 0; frame < 4; ++frame) {
        left->setGeometry({20, 170 + frame * 4, 10, 10});
        right->setGeometry({370, 170 - frame * 4, 10, 10});
        const auto damage = tracker.update(*scene.root(), context.logicalViewport);
        const base::Rect physical = render::physicalDamage(damage, context, size);
        const base::Rect repaint = render::coverSamples(physical, tracker.samples(), context, size);
        if (frame) {
            EXPECT_NE(repaint, physical);
            EXPECT_LT(repaint.width() * repaint.height(), size.width() * size.height());
        }
        render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
        renderer->clear(scene.background());
        scene.root()->render(*renderer);
        ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
        glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
        partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
        const auto complete = renderer->captureFrame([&] {
            scene.render(*renderer);
        });
        EXPECT_EQ(partial, complete) << "frame=" << frame;
    }
    renderer->cancelFrame();
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, AWindowSnapshotNeverBlursWhatAPartialRepaintLeftBehind)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(400, 400);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, 1};
    // On the wall clock, a frame slower than the minimize lands it and sends the landing snapshot.
    const double now = 0;
    const auto snapshot = [&](bool partial) {
        scene::Scene scene;
        scene.setSize(size);
        auto *strip = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
        strip->setGeometry({170, 60, 20, 240});
        auto *window = static_cast<scene::WindowAnimation *>(
                scene.root()->addChild(std::make_unique<scene::WindowAnimation>([&] {
                    return now;
                })));
        window->setGeometry({120, 120, 120, 120});
        window->finish();
        auto *content = static_cast<scene::SurfaceNode *>(
                window->addChild(std::make_unique<scene::SurfaceNode>()));
        content->setGeometry({0, 0, 120, 120});
        content->setBackgroundBlur({0, 0, 120, 120}, 12);
        auto *moving = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
        renderer->setOutputContext(context);
        ui::Bitmap image;
        if (!renderer->beginFrame(target.get()))
            return image;
        const std::vector<uint8_t> pixels(120 * 120 * 4, 96);
        content->setTexture(renderer->createTexture({120, 120}, pixels.data()));
        scene::DamageTracker tracker;
        const auto frame = [&] {
            const auto damage = tracker.update(*scene.root(), context.logicalViewport);
            if (partial) {
                render::EglRendererTestAccess::applyRepaint(
                        *renderer,
                        render::coverSamples(render::physicalDamage(damage, context, size),
                                             tracker.samples(), context, size));
            }
            renderer->clear(scene.background());
            scene.root()->render(*renderer);
        };
        for (int step = 0; step < 4; ++step) {
            moving->setGeometry({4 + step, 4, 10, 10});
            frame();
        }
        window->setVisible(false);
        window->start(scene::WindowAnimation::Type::Minimize, window->geometry(),
                      {300, 380, 20, 20});
        window->requestSnapshot(
                [&](const ui::Bitmap &preview) {
                    image = preview;
                },
                1000);
        frame();
        renderer->cancelFrame();
        return image;
    };
    const ui::Bitmap partial = snapshot(true);
    const ui::Bitmap complete = snapshot(false);
    ASSERT_FALSE(complete.isNull());
    EXPECT_EQ(partial, complete);
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, AWindowSnapshotDrawnByACaptureServesTheNextFrame)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(200, 200);
    const EGLint attributes[] = {EGL_WIDTH, 200, EGL_HEIGHT, 200, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, 1};
    scene::Scene scene;
    scene.setSize(size);
    auto *window = static_cast<scene::WindowAnimation *>(
            scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
    window->setGeometry({40, 40, 100, 80});
    window->finish();
    auto *content = static_cast<scene::SurfaceNode *>(
            window->addChild(std::make_unique<scene::SurfaceNode>()));
    content->setGeometry({0, 0, 100, 80});
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    std::vector<uint8_t> pixels(100 * 80 * 4, 255);
    std::shared_ptr<render::Texture> texture = renderer->createTexture({100, 80}, pixels.data());
    content->setTexture(texture);
    scene::DamageTracker tracker;
    for (int frame = 0; frame < 6; ++frame) {
        const int x = 10 + frame * 7;
        for (int y = 20; y < 30; ++y) {
            pixels[(y * 100 + x) * 4] = 0;
            pixels[(y * 100 + x) * 4 + 1] = 0;
        }
        ASSERT_TRUE(renderer->updateTexture(texture.get(), pixels.data(), 400,
                                            render::PixelFormat::Rgba8888));
        content->notifyDamage(base::Rect(x, 20, 1, 10));
        const auto captured = renderer->captureFrame([&] {
            scene.render(*renderer);
        });
        const auto damage = tracker.update(*scene.root(), context.logicalViewport);
        render::EglRendererTestAccess::applyRepaint(
                *renderer, render::physicalDamage(damage, context, size));
        renderer->clear(scene.background());
        scene.root()->render(*renderer);
        ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
        glReadPixels(0, 0, 200, 200, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
        partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
        EXPECT_EQ(partial, captured) << "frame=" << frame;
        EXPECT_EQ(partial.pixel(40 + x, 40 + 25), 0xff0000ffu) << "frame=" << frame;
    }
    renderer->cancelFrame();
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, ABlurOverChildrenBelowBlursThem)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(400, 400);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    scene::Scene scene;
    scene.setSize(size);
    auto *parent = static_cast<scene::SurfaceNode *>(
            scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
    parent->setGeometry({100, 100, 200, 160});
    auto *below = parent->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
    below->setGeometry({90, 0, 20, 160});
    parent->setChildrenBelowParent(1);
    const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, 1};
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    std::vector<uint8_t> pixels(200 * 160 * 4, 0);
    parent->setTexture(renderer->createTexture({200, 160}, pixels.data()));
    const auto frame = [&] {
        return renderer->captureFrame([&] {
            scene.render(*renderer);
        });
    };
    const auto red = [](uint32_t pixel) { return int(pixel >> 16 & 0xff); };
    const ui::Bitmap sharp = frame();
    EXPECT_EQ(red(sharp.pixel(186, 180)), 0);
    EXPECT_EQ(red(sharp.pixel(192, 180)), 255);
    parent->setSubsurfaceBlur({0, 80, 200, 80}, 12);
    const ui::Bitmap blurred = frame();
    EXPECT_GT(red(blurred.pixel(186, 220)), 20);
    EXPECT_LT(red(blurred.pixel(192, 220)), 250);
    EXPECT_EQ(blurred.pixel(186, 130), sharp.pixel(186, 130));
    EXPECT_EQ(blurred.pixel(192, 130), sharp.pixel(192, 130));
    parent->setSubsurfaceBlur({}, 0);
    EXPECT_EQ(frame(), sharp);
    renderer->cancelFrame();
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, ABlurOverChildrenBelowKeepsToItsShapeAndToSnapshots)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(400, 400);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    scene::Scene scene;
    scene.setSize(size);
    auto *parent = static_cast<scene::SurfaceNode *>(
            scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
    parent->setGeometry({100, 100, 200, 160});
    auto *below = parent->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
    below->setGeometry({90, 0, 20, 160});
    parent->setChildrenBelowParent(1);
    const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, 1};
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    std::vector<uint8_t> pixels(200 * 160 * 4, 0);
    parent->setTexture(renderer->createTexture({200, 160}, pixels.data()));
    const auto frame = [&] {
        return renderer->captureFrame([&] {
            scene.render(*renderer);
        });
    };
    const auto red = [](uint32_t pixel) { return int(pixel >> 16 & 0xff); };
    const ui::Bitmap sharp = frame();
    ui::Path shape;
    shape.addRect({0, 10, 200, 40});
    shape.addRect({0, 110, 200, 40});
    parent->setSubsurfaceBlur({0, 0, 200, 160}, 0, shape);
    const ui::Bitmap blurred = frame();
    EXPECT_GT(red(blurred.pixel(186, 130)), 20);
    EXPECT_GT(red(blurred.pixel(186, 230)), 20);
    EXPECT_EQ(blurred.pixel(186, 180), sharp.pixel(186, 180));
    EXPECT_EQ(blurred.pixel(192, 180), sharp.pixel(192, 180));

    renderer->suppressBackgroundBlur = true;
    const ui::Bitmap snapshot = frame();
    renderer->suppressBackgroundBlur = false;
    EXPECT_GT(red(snapshot.pixel(186, 130)), 20);
    EXPECT_EQ(snapshot.pixel(186, 180), sharp.pixel(186, 180));

    render::GlassParams fill;
    fill.fillMode = int(render::BackdropBlend::Color);
    fill.fillColor[0] = 1;
    fill.fillColor[3] = 1;
    parent->setSubsurfaceBlur({0, 0, 200, 160}, 0, shape, fill);
    const ui::Bitmap recoloured = frame();
    const uint32_t lit = recoloured.pixel(200, 130);
    EXPECT_GT(red(lit), int(lit >> 8 & 0xff) + 10);
    EXPECT_GT(red(lit), int(lit & 0xff) + 10);
    EXPECT_LT(red(recoloured.pixel(110, 130)), 20);
    EXPECT_EQ(recoloured.pixel(192, 180), sharp.pixel(192, 180));
    parent->setSubsurfaceBlur({}, 0);
    EXPECT_EQ(frame(), sharp);
    renderer->cancelFrame();
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, OpaqueSubsurfacePreservesTheParentsRoundedEdges)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const EGLint attributes[] = {EGL_WIDTH, 160, EGL_HEIGHT, 160, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    const base::Size size(160, 160);
    render::EglRenderTarget target(renderer->eglDisplay(), surface, nullptr, size);
    render::TargetRetirement retire {renderer.get(), &target};
    const base::Rect bounds(4, 4, 72, 72);
    for (double scale : {1.0, 1.25, 1.5, 2.0}) {
        renderer->setOutputContext({"test", base::Rect(0, 0, 80, 80), size, scale});
        ASSERT_TRUE(renderer->beginFrame(&target));
        scene::SurfaceNode parent;
        parent.setGeometry(bounds);
        auto *child = static_cast<scene::SurfaceNode *>(
                parent.addChild(std::make_unique<scene::SurfaceNode>()));
        child->setGeometry({0, 0, 72, 72});
        std::vector<uint8_t> pixels(144 * 144 * 4, 255);
        for (size_t i = 0; i < pixels.size(); i += 4) {
            pixels[i] = uint8_t(i / 4);
            pixels[i + 1] = 0;
        }
        parent.setTexture(renderer->createTexture({144, 144}, pixels.data(), 144 * 4,
                                                   render::PixelFormat::Rgba8888));
        child->setTexture(renderer->createTexture({72, 72}, pixels.data(), 72 * 4,
                                                   render::PixelFormat::Rgba8888));
        ASSERT_TRUE(parent.texture());
        ASSERT_TRUE(child->texture());
        // Prove the positive case actually omits the parent draw, not just
        // that the unoptimized fallback produces the same final pixels.
        child->setOpaque(true);
        renderer->clear({0, 1, 0, 1});
        EXPECT_TRUE(renderer->drawCoveredTexture(parent.texture(), child->texture(),
                                                  bounds, 1, {})) << scale;
        uint8_t untouched[4] {};
        glReadPixels(40, 119, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, untouched);
        EXPECT_EQ(untouched[0], 0);
        EXPECT_EQ(untouched[1], 255);
        EXPECT_EQ(untouched[2], 0);
        const auto paint = [&](bool opaque) {
            child->setOpaque(opaque);
            renderer->clear({0, 1, 0, 1});
            parent.render(*renderer);
            ui::Bitmap image(size, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, 160, 160, GL_RGBA, GL_UNSIGNED_BYTE, image.bits());
            return image;
        };
        EXPECT_EQ(paint(false), paint(true));
        renderer->pushRoundedClip({base::RectF(bounds), 10});
        child->setOpaque(true);
        renderer->clear({0, 1, 0, 1});
        EXPECT_TRUE(renderer->drawCoveredTexture(parent.texture(), child->texture(),
                                                  bounds, 1, {})) << scale;
        glReadPixels(40, 119, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, untouched);
        EXPECT_EQ(untouched[0], 0);
        EXPECT_EQ(untouched[1], 255);
        EXPECT_EQ(untouched[2], 0);
        EXPECT_EQ(paint(false), paint(true));
        child->setAlpha(0.5f);
        EXPECT_EQ(paint(false), paint(true));
        child->setAlpha(1);
        child->setPosition({1, 0});
        EXPECT_EQ(paint(false), paint(true));
        renderer->popRoundedClip();
        renderer->cancelFrame();
    }
}

TEST(DamagePixels, DisjointRepaintDoesNotTouchGapOrClipOffscreenTextureAndCapture)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(32, 32);
    const base::Rect full(base::Point(), size);
    auto target = render::EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), size);
    ASSERT_TRUE(target);
    render::TargetRetirement retirement {renderer.get(), target.get()};
    renderer->setOutputContext({"test", full, size, 1});
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->clear({1, 0, 0, 1});

    const base::Region damage {base::Rect(2, 2, 4, 5), base::Rect(25, 25, 4, 5)};
    render::EglRendererTestAccess::applyRepaintRegion(*renderer, damage);
    EXPECT_FALSE(renderer->drawsInto({14, 14, 2, 2}));
    EXPECT_TRUE(renderer->drawsInto({2, 2, 2, 2}));

    std::unique_ptr<render::Texture> texture;
    ASSERT_TRUE(renderer->renderToTexture(texture, full, [&] {
        // The offscreen pass must paint *every* pixel, even outside
        // the two tiny regions of the output now being repaired.
        renderer->clear({0, 1, 0, 1});
    }));
    ASSERT_TRUE(renderer->renderToTexture(texture, full, base::Rect(0, 0, 16, 32), [&] {
        // Its own single-rect scissor, not the output's disjoint regions.
        renderer->clear({0, 0, 1, 1});
    }));
    renderer->drawTexture(texture.get(), full, 1);
    const auto capture = renderer->captureFrame([&] {
        renderer->drawTexture(texture.get(), full, 1);
    });
    ASSERT_FALSE(capture.isNull());
    EXPECT_EQ(capture.pixel(2, 2), 0xff0000ffu);
    EXPECT_EQ(capture.pixel(15, 15), 0xff0000ffu);
    EXPECT_EQ(capture.pixel(16, 16), 0xff00ff00u);
    EXPECT_EQ(capture.pixel(30, 30), 0xff00ff00u);

    std::vector<uint8_t> pixels(32 * 32 * 4);
    glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            const auto *pixel = pixels.data() + ((31 - y) * 32 + x) * 4;
            if (!damage.contains(base::Point(x, y))) {
                EXPECT_EQ(pixel[0], 255u);
                EXPECT_EQ(pixel[1], 0u);
                EXPECT_EQ(pixel[2], 0u);
            } else {
                EXPECT_EQ(pixel[0], 0u);
                EXPECT_EQ(pixel[1], x < 16 ? 0u : 255u);
                EXPECT_EQ(pixel[2], x < 16 ? 255u : 0u);
            }
            EXPECT_EQ(pixel[3], 255u);
        }
    renderer->cancelFrame();
}
