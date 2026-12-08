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

TEST(DamagePixels, AKeptBlurMatchesTheCompleteFrame)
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
    for (double scale : {1.0, 1.5}) {
        for (bool glassy : {false, true}) {
            scene::Scene scene;
            scene.setSize(size);
            auto *strip = scene.root()->addChild(
                    std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
            auto *blur = static_cast<scene::SurfaceNode *>(
                    scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
            blur->setGeometry({150, 150, 64, 48});
            render::GlassParams glass;
            glass.enabled = glassy;
            blur->setBackgroundBlur({0, 0, 64, 48}, 12, glass);
            auto *above = scene.root()->addChild(
                    std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
            const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size,
                                                       scale};
            renderer->setOutputContext(context);
            ASSERT_TRUE(renderer->beginFrame(target.get()));
            std::vector<uint8_t> pixels(64 * 48 * 4, 0);
            blur->setTexture(renderer->createTexture({64, 48}, pixels.data()));
            scene::DamageTracker tracker;
            const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
            const auto kept = [&](uint64_t owner) {
                return renderer->keepsBackdrop(scope, owner);
            };
            for (int frame = 0; frame < 6; ++frame) {
                strip->setGeometry({frame == 3 ? 170 : 160, 110, 12, 100});
                above->setGeometry({155 + frame * 6, 160, 8, 8});
                const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
                const base::Rect physical = render::physicalDamage(damage, context, size);
                const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept),
                                                           context, size);
                if (frame == 2 || frame == 5)
                    EXPECT_EQ(repaint, physical) << "scale=" << scale << " frame=" << frame;
                if (frame == 3 || frame == 4)
                    EXPECT_NE(repaint, physical) << "scale=" << scale << " frame=" << frame;
                render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
                {
                    const render::BackdropPass backdrops(*renderer, scope,
                                                         tracker.keptBackdrops(kept));
                    renderer->clear(scene.background());
                    scene.root()->render(*renderer);
                }
                ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
                glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
                partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
                const auto complete = renderer->captureFrame([&] {
                    scene.render(*renderer);
                });
                // Glass shading rounds one rim pixel differently in a capture.
                int worst = 0;
                for (int y = 0; y < size.height(); ++y) {
                    for (int x = 0; x < size.width(); ++x) {
                        const uint32_t p = partial.pixel(x, y), c = complete.pixel(x, y);
                        for (int shift = 0; shift < 32; shift += 8)
                            worst = std::max(worst, std::abs(int(p >> shift & 0xff) - int(c >> shift & 0xff)));
                    }
                }
                EXPECT_LE(worst, glassy ? 1 : 0)
                        << "scale=" << scale << " glass=" << glassy << " frame=" << frame;
            }
            renderer->cancelFrame();
        }
    }
    renderer->releaseTarget(target.get());
}

// As glass comes and goes over a blur it keeps, and as a held knob's
// lens moves over the surface's own content.
TEST(DamagePixels, GlassChangingOverAKeptBlurMatchesTheCompleteFrame)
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
    for (double scale : {1.0, 1.5}) {
        scene::Scene scene;
        scene.setSize(size);
        auto *strip = scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
        strip->setGeometry({160, 110, 12, 160});
        auto *panel = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        panel->setGeometry({120, 120, 160, 120});
        const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(160 * 120 * 4, 0);
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const size_t x = i / 4 % 160;
            pixels[i] = pixels[i + 3] = x % 16 < 8 ? 200 : 0;
        }
        panel->setTexture(renderer->createTexture({160, 120}, pixels.data()));
        scene::DamageTracker tracker;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        for (int frame = 0; frame < 6; ++frame) {
            render::GlassParams glass;
            glass.enabled = true;
            glass.blurSigma = 3;
            render::BackdropItem item;
            item.rect = base::RectF(10, 10, 100, 60);
            item.radius = 18;
            item.opacity = 0.5f + 0.1f * frame;
            item.glass = glass;
            item.glass->displacement = 4.0f * frame;
            item.glass->tintAlpha = 0.05f * frame;
            panel->setBackgroundBlur({10, 10, 100, 60}, 0, glass, {}, {item});
            render::GlassParams lens;
            lens.enabled = true;
            lens.blurSigma = 0;
            lens.displacement = 6;
            lens.sampleReach = 20;
            render::BackdropItem knob;
            knob.rect = base::RectF(20 + 8 * frame, 90, 24, 16);
            knob.radius = 8;
            knob.circular = true;
            panel->setContentGlass({knob}, lens);
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept), context, size);
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope, tracker.keptBackdrops(kept));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            // The panel's blur is kept, so the margin it captures is not
            // repainted for it; only the lens samples afresh.
            if (frame > 0) {
                EXPECT_FALSE(repaint.contains(base::Point(int(60 * scale), int(180 * scale))))
                        << "scale=" << scale << " frame=" << frame;
            }
            ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
            partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
            const auto complete = renderer->captureFrame([&] {
                scene.render(*renderer);
            });
            int worst = 0;
            for (int y = 0; y < size.height(); ++y) {
                for (int x = 0; x < size.width(); ++x) {
                    const uint32_t p = partial.pixel(x, y), c = complete.pixel(x, y);
                    for (int shift = 0; shift < 32; shift += 8)
                        worst = std::max(worst, std::abs(int(p >> shift & 0xff) - int(c >> shift & 0xff)));
                }
            }
            // Glass shading rounds one rim pixel differently in a capture.
            EXPECT_LE(worst, 1) << "scale=" << scale << " frame=" << frame;
        }
        renderer->cancelFrame();
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, APartlyRedoneBlurMatchesTheCompleteFrame)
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
    for (double scale : {1.0, 1.25, 1.5}) {
        for (bool glassy : {false, true}) {
            scene::Scene scene;
            scene.setSize(size);
            const auto add = [&](const render::Color &color, const base::Rect &geometry) {
                auto *node = scene.root()->addChild(std::make_unique<scene::ColorNode>(color));
                node->setGeometry(geometry);
                return node;
            };
            add({1, 0, 0, 1}, {50, 50, 40, 40});
            add({0, 1, 0, 1}, {120, 80, 70, 60});
            add({0, 0, 1, 1}, {70, 150, 60, 50});
            auto *right = add({1, 1, 1, 1}, {252, 60, 12, 30});
            auto *bottom = add({1, 1, 0, 1}, {60, 232, 30, 12});
            auto *inside = add({0, 1, 1, 1}, {186, 60, 10, 30});
            auto *blur = static_cast<scene::SurfaceNode *>(
                    scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
            blur->setGeometry({40, 40, 200, 180});
            render::GlassParams glass;
            glass.enabled = glassy;
            blur->setBackgroundBlur({0, 0, 200, 180}, 12, glass);
            const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size,
                                                       scale};
            renderer->setOutputContext(context);
            ASSERT_TRUE(renderer->beginFrame(target.get()));
            std::vector<uint8_t> pixels(200 * 180 * 4, 0);
            blur->setTexture(renderer->createTexture({200, 180}, pixels.data()));
            scene::DamageTracker tracker;
            const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
            const auto kept = [&](uint64_t owner) {
                return renderer->keepsBackdrop(scope, owner);
            };
            for (int frame = 0; frame < 9; ++frame) {
                if (frame % 3 == 0)
                    bottom->setGeometry({60 + frame * 10, 232, 30, 12});
                else if (frame % 3 == 1)
                    right->setGeometry({252, 60 + frame * 9, 12, 30});
                else
                    inside->setGeometry({186, 60 + frame * 9, 10, 30});
                const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
                const base::Rect physical = render::physicalDamage(damage, context, size);
                const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept),
                                                           context, size);
                const auto fresh = tracker.keptBackdrops(kept);
                if (frame > 1)
                    EXPECT_TRUE(fresh.size() == 1 && !fresh.front().changed.isEmpty())
                            << "scale=" << scale << " glass=" << glassy << " frame=" << frame;
                if (frame > 1 && (glassy || frame % 3 != 2))
                    EXPECT_NE(repaint, render::coverSamples(physical, tracker.samples(), context, size))
                            << "scale=" << scale << " glass=" << glassy << " frame=" << frame;
                render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
                {
                    const render::BackdropPass backdrops(*renderer, scope, fresh);
                    renderer->clear(scene.background());
                    scene.root()->render(*renderer);
                }
                ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
                glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
                partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
                const auto complete = renderer->captureFrame([&] {
                    scene.render(*renderer);
                });
                // Glass shading rounds one rim pixel differently in a capture.
                int worst = 0;
                for (int y = 0; y < size.height(); ++y) {
                    for (int x = 0; x < size.width(); ++x) {
                        const uint32_t p = partial.pixel(x, y), c = complete.pixel(x, y);
                        for (int shift = 0; shift < 32; shift += 8)
                            worst = std::max(worst, std::abs(int(p >> shift & 0xff) - int(c >> shift & 0xff)));
                    }
                }
                EXPECT_LE(worst, glassy ? 1 : 0)
                        << "scale=" << scale << " glass=" << glassy << " frame=" << frame;
            }
            renderer->cancelFrame();
        }
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, AWindowBlurRedoneInPartMatchesTheCompleteFrame)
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
    for (double scale : {1.0, 1.5}) {
        scene::Scene scene;
        scene.setSize(size);
        const auto add = [&](const render::Color &color, const base::Rect &geometry) {
            auto *node = scene.root()->addChild(std::make_unique<scene::ColorNode>(color));
            node->setGeometry(geometry);
            return node;
        };
        add({1, 0, 0, 1}, {60, 60, 40, 40});
        add({0, 0, 1, 1}, {110, 200, 60, 50});
        auto *beside = add({1, 1, 0, 1}, {256, 60, 30, 30});
        auto *window = static_cast<scene::WindowAnimation *>(
                scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
        window->setGeometry({40, 40, 200, 240});
        window->finish();
        auto *content = static_cast<scene::SurfaceNode *>(
                window->addChild(std::make_unique<scene::SurfaceNode>()));
        content->setGeometry({0, 0, 200, 240});
        content->setBackgroundBlur({0, 0, 200, 240}, 12);
        const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size,
                                                   scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(200 * 240 * 4, 0);
        std::shared_ptr<render::Texture> texture = renderer->createTexture({200, 240}, pixels.data());
        content->setTexture(texture);
        scene::DamageTracker tracker;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        for (int frame = 0; frame < 8; ++frame) {
            beside->setGeometry({256, 60 + frame * 17, 30, 30});
            if (frame % 3 == 2) {
                for (int y = 30; y < 40; ++y) {
                    for (int x = 10; x < 20; ++x)
                        pixels[(y * 200 + x) * 4 + 3] = pixels[(y * 200 + x) * 4 + 3] ? 0 : 255;
                }
                ASSERT_TRUE(renderer->updateTexture(texture.get(), pixels.data(), 800,
                                                    render::PixelFormat::Rgba8888));
                content->notifyDamage(base::Rect(10, 30, 10, 10));
            }
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept),
                                                       context, size);
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope,
                                                     tracker.keptBackdrops(kept));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
            partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
            const auto complete = renderer->captureFrame([&] {
                scene.render(*renderer);
            });
            int worst = 0;
            for (int y = 0; y < size.height(); ++y) {
                for (int x = 0; x < size.width(); ++x) {
                    const uint32_t p = partial.pixel(x, y), c = complete.pixel(x, y);
                    for (int shift = 0; shift < 32; shift += 8)
                        worst = std::max(worst, std::abs(int(p >> shift & 0xff) - int(c >> shift & 0xff)));
                }
            }
            EXPECT_EQ(worst, 0) << "scale=" << scale << " frame=" << frame;
        }
        renderer->cancelFrame();
    }
    renderer->releaseTarget(target.get());
}

TEST(DamagePixels, AWindowWithOpaqueBackdropSkipsBlurRepaintAndMatchesCompleteFrame)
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
    auto *video = static_cast<scene::ColorNode *>(
            scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color {0, 1, 0, 1})));
    video->setGeometry({20, 20, 80, 80});
    auto *window = static_cast<scene::WindowAnimation *>(
            scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
    window->setGeometry({60, 60, 200, 200});
    window->finish();
    auto *content = static_cast<scene::SurfaceNode *>(
            window->addChild(std::make_unique<scene::SurfaceNode>()));
    content->setGeometry({0, 0, 200, 200});
    content->setBackgroundBlur({0, 0, 200, 200}, 12);
    const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, 1};
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    std::vector<uint8_t> pixels(200 * 200 * 4, 64);
    content->setTexture(renderer->createTexture({200, 200}, pixels.data()));

    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.95f, 1});
    scene::DamageTracker tracker;
    const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
    const auto kept = [&](uint64_t owner) {
        return renderer->keepsBackdrop(scope, owner);
    };
    for (int frame = 0; frame < 4; ++frame) {
        video->setColor({float(frame) / 3.0f, 1.0f - float(frame) / 3.0f, 0.2f, 1});
        const auto damage = tracker.update(*scene.root(), context.logicalViewport, 1);
        const base::Rect physical = render::physicalDamage(damage, context, size);
        const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept), context, size);
        if (frame > 0)
            EXPECT_EQ(repaint, base::Rect(20, 20, 80, 80)) << "frame=" << frame;
        render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
        {
            const render::BackdropPass backdrops(*renderer, scope, tracker.keptBackdrops(kept));
            renderer->clear(scene.background());
            scene.root()->render(*renderer);
        }
        ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
        glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
        partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
        const auto complete = renderer->captureFrame([&] {
            scene.render(*renderer);
        });
        EXPECT_EQ(partial, complete) << "frame=" << frame;
    }
    render::setOpaqueBackdrop(std::nullopt);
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

TEST(DamagePixels, ABlurOverChildrenBelowRedoneInPartMatchesTheCompleteFrame)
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
    for (double scale : {1.0, 1.5}) {
        scene::Scene scene;
        scene.setSize(size);
        auto *backdrop = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {0, 0, 1, 1}));
        backdrop->setGeometry({60, 60, 30, 300});
        auto *parent = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        parent->setGeometry({50, 50, 300, 300});
        auto *below = parent->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
        parent->setChildrenBelowParent(1);
        parent->setSubsurfaceBlur({40, 40, 200, 120}, 12);
        auto *above = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
        const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(300 * 300 * 4, 0);
        parent->setTexture(renderer->createTexture({300, 300}, pixels.data()));
        scene::DamageTracker tracker;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        for (int frame = 0; frame < 6; ++frame) {
            below->setGeometry({frame >= 4 ? 120 : frame >= 1 ? 100 : 80, 20, 16, 260});
            above->setGeometry({150 + frame * 7, 260, 8, 8});
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept), context, size);
            if (frame && scale == 1)
                EXPECT_LT(repaint.width() * repaint.height(), size.width() * size.height()) << "frame=" << frame;
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope, tracker.keptBackdrops(kept));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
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

TEST(DamagePixels, AWindowCoveringTheOutputMatchesTheCompleteFrame)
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
    for (double scale : {1.0, 2.0}) {
        const base::Rect viewport(0, 0, int(size.width() / scale), int(size.height() / scale));
        scene::Scene scene;
        scene.setSize(viewport.size());
        auto *below = static_cast<scene::WindowAnimation *>(
                scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
        below->setGeometry({20, 20, 64, 48});
        below->finish();
        auto *blurred = static_cast<scene::SurfaceNode *>(
                below->addChild(std::make_unique<scene::SurfaceNode>()));
        blurred->setGeometry({0, 0, 64, 48});
        blurred->setBackgroundBlur({0, 0, 64, 48}, 12);
        auto *cover = static_cast<scene::WindowAnimation *>(
                scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
        cover->setGeometry(viewport);
        cover->finish();
        auto *background = static_cast<scene::SurfaceNode *>(
                cover->addChild(std::make_unique<scene::SurfaceNode>()));
        background->setGeometry(viewport);
        background->setOpaque(true);
        auto *video = background->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
        const render::OutputRenderContext context {"test", viewport, size, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> clear(64 * 48 * 4, 0);
        blurred->setTexture(renderer->createTexture({64, 48}, clear.data()));
        std::vector<uint8_t> black(size_t(viewport.width()) * viewport.height() * 4, 0);
        for (size_t i = 3; i < black.size(); i += 4)
            black[i] = 255;
        background->setTexture(renderer->createTexture(viewport.size(), black.data()));
        scene::DamageTracker tracker;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        for (int frame = 0; frame < 10; ++frame) {
            video->setGeometry({10 + frame * 5, 30, 40, 20});
            if (frame == 3)
                below->setPosition({60, 40});
            cover->setVisible(frame != 5 && frame != 6);
            background->setOpaque(frame != 8);
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint =
                    render::coverSamples(physical, tracker.samples(kept), context, size);
            if (frame == 2)
                EXPECT_TRUE(tracker.samples(kept).empty()) << "scale=" << scale;
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope, tracker.keptBackdrops(kept));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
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

TEST(DamagePixels, StackedBlursRepaintedWithBufferAgeMatchTheCompleteFrame)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(400, 400);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    std::unique_ptr<render::EglRenderTarget> targets[2];
    for (auto &target : targets) {
        const auto surface =
                eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
        ASSERT_NE(surface, EGL_NO_SURFACE);
        target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                           nullptr, size);
    }
    for (double scale : {1.0, 1.5}) {
        scene::Scene scene;
        scene.setSize(size);
        auto *strip = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
        auto *window = static_cast<scene::WindowAnimation *>(
                scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
        window->setGeometry({120, 120, 80, 60});
        window->finish();
        auto *first = static_cast<scene::SurfaceNode *>(
                window->addChild(std::make_unique<scene::SurfaceNode>()));
        first->setGeometry({0, 0, 80, 60});
        first->setBackgroundBlur({0, 0, 80, 60}, 12);
        auto *second = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        second->setGeometry({170, 150, 64, 48});
        second->setBackgroundBlur({0, 0, 64, 48}, 12);
        auto *above = scene.root()->addChild(
                std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
        const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size,
                                                   scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(targets[0].get()));
        std::vector<uint8_t> clear(80 * 60 * 4, 0);
        first->setTexture(renderer->createTexture({80, 60}, clear.data()));
        second->setTexture(renderer->createTexture({64, 48}, clear.data()));
        renderer->cancelFrame();
        scene::DamageTracker tracker;
        render::BufferDamageHistory history;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        const base::Rect full(base::Point(), size);
        for (int frame = 0; frame < 12; ++frame) {
            strip->setGeometry({40 + frame * 9, 60, 12, 220});
            above->setGeometry({frame % 2 ? 60 : 250, 230, 10, 10});
            if (frame == 7)
                window->setPosition({130, 110});
            ASSERT_TRUE(renderer->beginFrame(targets[frame % 2].get()));
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(
                    history.repair(physical, frame < 2 ? 0 : 2, full), tracker.samples(kept),
                    context, size);
            history.presented(physical);
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope, tracker.keptBackdrops(kept));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, 400, 400, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
            partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
            const auto complete = renderer->captureFrame([&] {
                scene.render(*renderer);
            });
            EXPECT_EQ(partial, complete) << "scale=" << scale << " frame=" << frame;
            renderer->cancelFrame();
        }
    }
    for (auto &target : targets)
        renderer->releaseTarget(target.get());
}
