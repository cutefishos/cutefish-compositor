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

// llvmpipe's vector width differs by architecture, so the same blur drawn into
// the window and into a capture can round one channel a step apart.
static bool sameWithinRounding(const ui::Bitmap &a, const ui::Bitmap &b)
{
    if (a.size() != b.size() || a.format() != b.format())
        return false;
    for (int y = 0; y < a.height(); ++y) {
        const uint8_t *lineA = a.bits() + size_t(y) * a.stride();
        const uint8_t *lineB = b.bits() + size_t(y) * b.stride();
        for (int x = 0; x < a.width() * 4; ++x) {
            if (std::abs(int(lineA[x]) - int(lineB[x])) > 1)
                return false;
        }
    }
    return true;
}

TEST(DamagePixels, AdaptiveGlassPartialRedoMatchesFreshOnThinOddFractionalCrops)
{
    struct RestorePolicy {
        bool enabled = render::adaptiveGlassQuality();
        ~RestorePolicy() { render::setAdaptiveGlassQuality(enabled); }
    } restore;
    render::setAdaptiveGlassQuality(true);
    for (const double scale : {1.0, 1.25}) {
        auto renderer = render::EglRendererTestAccess::create();
        ASSERT_TRUE(renderer);
        const base::Size logical = scale == 1 ? base::Size(1, 257) : base::Size(4, 205);
        const base::Size size = scale == 1 ? logical : base::Size(5, 257);
        const EGLint attributes[] = {EGL_WIDTH, size.width(), EGL_HEIGHT, size.height(), EGL_NONE};
        const auto eglSurface =
                eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
        ASSERT_NE(eglSurface, EGL_NO_SURFACE);
        auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), eglSurface,
                                                                nullptr, size);
        const render::TargetRetirement retirement {renderer.get(), target.get()};
        const base::Rect viewport(base::Point(), logical);
        const render::OutputRenderContext context {"thin-quality", viewport, size, scale, 0, 1};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));

        scene::Scene scene;
        scene.setSize(logical);
        auto *stripe = scene.root()->addChild(std::make_unique<scene::ColorNode>(
                render::Color {0.9f, 0.1f, 0.4f, 1}));
        auto *surface = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        const base::Rect lens(-500, -300, 1200, 1000);
        surface->setGeometry(lens);
        render::GlassParams glass;
        glass.enabled = true;
        glass.blurSigma = 3.1f;
        glass.displacement = 0;
        glass.sampleReach = 40;
        surface->setBackgroundBlur({base::Point(), lens.size()}, 12, glass);
        const uint8_t transparent[4] = {};
        surface->setTexture(renderer->createTexture({1, 1}, transparent));
        scene::DamageTracker tracker;
        const uint64_t scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) { return renderer->keepsBackdrop(scope, owner); };
        ASSERT_TRUE(render::halvesLargeGlass(glass, scale, base::SizeF(lens.size()) * scale));

        for (int frame = 0; frame < 3; ++frame) {
            stripe->setGeometry({0, logical.height() / 2 + 3 * frame, logical.width(), 7});
            const auto damage = tracker.update(*scene.root(), viewport, scale);
            const auto repaint = render::coverSamples(render::physicalDamage(damage, context, size),
                                                       tracker.samples(kept), context, size);
            const auto retained = tracker.keptBackdrops(kept);
            if (frame > 0) {
                ASSERT_EQ(retained.size(), 1u);
                EXPECT_FALSE(retained.front().stale);
                EXPECT_FALSE(retained.front().changed.isEmpty());
                EXPECT_NE(repaint, base::Rect(base::Point(), size));
            }
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass pass(*renderer, scope, retained);
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            ui::Bitmap partial(size, ui::Bitmap::Format::Rgba8888Premultiplied);
            glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
            partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
            const auto complete = renderer->captureFrame([&] { scene.render(*renderer); });
            ASSERT_FALSE(complete.isNull());
            EXPECT_TRUE(sameWithinRounding(partial, complete)) << scale << " frame " << frame;
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        renderer->cancelFrame();
    }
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

static void checkGlassChangingOverAKeptBlur(bool withLens)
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
            if (withLens) {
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
            }
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept), context, size);
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope, tracker.keptBackdrops(kept));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
            }
            // A kept blur needs no repaint of its capture margin.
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

TEST(DamagePixels, GlassChangingOverAKeptBlurMatchesTheCompleteFrame)
{
    checkGlassChangingOverAKeptBlur(false);
}

TEST(DamagePixels, GlassChangingOverAKeptBlurWithAMovingLensMatchesTheCompleteFrame)
{
    checkGlassChangingOverAKeptBlur(true);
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

TEST(DamagePixels, AReflectingRimRedoneInPartMatchesTheCompleteFrame)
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
        add({0, 0, 1, 1}, {70, 150, 60, 50});
        // Where the top edge reflects from, across the glass.
        auto *far = add({1, 0, 0, 1}, {60, 192, 30, 16});
        auto *blur = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        blur->setGeometry({40, 40, 200, 180});
        render::GlassParams glass;
        glass.enabled = true;
        glass.rim = 1;
        glass.rimStyle = render::GlassRim::Reflection;
        blur->setBackgroundBlur({0, 0, 200, 180}, 12, glass);
        const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(200 * 180 * 4, 0);
        blur->setTexture(renderer->createTexture({200, 180}, pixels.data()));
        scene::DamageTracker tracker;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        for (int frame = 0; frame < 6; ++frame) {
            far->setGeometry({60 + frame * 20, 192, 30, 16});
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept), context, size);
            const auto fresh = tracker.keptBackdrops(kept);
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
            // The top edge carries the red from across the glass.
            const uint32_t top = complete.pixel(int((75 + frame * 20) * scale), int(40 * scale) + 1);
            EXPECT_GT(int(top >> 16 & 0xff), int(top >> 8 & 0xff) + 40) << "scale=" << scale << " frame=" << frame;
            // Glass shading rounds one rim pixel differently in a capture.
            int worst = 0;
            for (int y = 0; y < size.height(); ++y) {
                for (int x = 0; x < size.width(); ++x) {
                    const uint32_t p = partial.pixel(x, y), c = complete.pixel(x, y);
                    for (int shift = 0; shift < 32; shift += 8)
                        worst = std::max(worst, std::abs(int(p >> shift & 0xff) - int(c >> shift & 0xff)));
                }
            }
            EXPECT_LE(worst, 1) << "scale=" << scale << " frame=" << frame;
        }
        renderer->cancelFrame();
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
            EXPECT_TRUE(sameWithinRounding(partial, complete)) << "scale=" << scale << " frame=" << frame;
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

// A blur that grows or moves samples afresh each frame; it stays kept, marked
// stale, and is made again in the textures it holds.
TEST(DamagePixels, AGrowingOrMovingBlurKeptStaleMatchesTheCompleteFrame)
{
    enum class Motion { Grow, Move, GrowAndMove, GrowThenShrink };
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(400, 400);
    const EGLint attributes[] = {EGL_WIDTH, 400, EGL_HEIGHT, 400, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<render::EglRenderTarget>(renderer->eglDisplay(), surface,
                                                            nullptr, size);
    for (Motion motion : {Motion::Grow, Motion::Move, Motion::GrowAndMove, Motion::GrowThenShrink}) {
        for (double scale : {1.0, 1.5}) {
            for (bool glassy : {false, true}) {
                scene::Scene scene;
                scene.setSize(size);
                for (int x = 0; x < 400; x += 16) {
                    auto *bar = scene.root()->addChild(std::make_unique<scene::ColorNode>(
                            render::Color {x % 32 ? 1.0f : 0.1f, 0.3f, x % 48 ? 0.2f : 0.9f, 1}));
                    bar->setGeometry({x, 0, 16, 400});
                }
                auto *panel = static_cast<scene::SurfaceNode *>(
                        scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
                const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size,
                                                           scale};
                renderer->setOutputContext(context);
                ASSERT_TRUE(renderer->beginFrame(target.get()));
                scene::DamageTracker tracker;
                const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
                const auto kept = [&](uint64_t owner) {
                    return renderer->keepsBackdrop(scope, owner);
                };
                for (int frame = 0; frame < 10; ++frame) {
                    const int step = motion == Motion::GrowThenShrink && frame > 5 ? 10 - frame : frame;
                    const bool grows = motion != Motion::Move;
                    const bool moves = motion == Motion::Move || motion == Motion::GrowAndMove;
                    const int width = 120 + (grows ? 14 * step : 0);
                    const int height = 90 + (grows ? 11 * step : 0);
                    panel->setGeometry({100 + (moves ? 9 * step : 0), 100 + (moves ? 7 * step : 0), width,
                                        height});
                    std::vector<uint8_t> pixels(size_t(width) * height * 4, 0);
                    panel->setTexture(renderer->createTexture({width, height}, pixels.data()));
                    render::GlassParams glass;
                    glass.enabled = glassy;
                    glass.blurSigma = 3;
                    panel->setBackgroundBlur({0, 0, width, height}, 14, glass);
                    const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
                    const base::Rect physical = render::physicalDamage(damage, context, size);
                    const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept),
                                                               context, size);
                    const auto keptBackdrops = tracker.keptBackdrops(kept);
                    if (frame > 0) {
                        EXPECT_EQ(keptBackdrops,
                                  (std::vector<render::KeptBackdrop> {{panel->damageId(), {}, true}}))
                                << "motion=" << int(motion) << " scale=" << scale << " glass=" << glassy
                                << " frame=" << frame;
                    }
                    render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
                    {
                        const render::BackdropPass backdrops(*renderer, scope, keptBackdrops);
                        if (frame > 0) {
                            EXPECT_TRUE(renderer->keepsBackdrop(scope, panel->damageId()))
                                    << "motion=" << int(motion) << " scale=" << scale << " glass=" << glassy
                                    << " frame=" << frame;
                        }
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
                    // A capture rounds a few blurred pixels of the stripes differently.
                    EXPECT_LE(worst, 1) << "motion=" << int(motion) << " scale=" << scale
                                        << " glass=" << glassy << " frame=" << frame;
                }
                renderer->cancelFrame();
            }
        }
    }
    renderer->releaseTarget(target.get());
}

// Glass that changes over a moving backdrop keeps its blur, redone only where
// the backdrop changed.
TEST(DamagePixels, GlassChangingOverAMovingBackdropKeepsItsBlur)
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
        for (int x = 0; x < 400; x += 16) {
            auto *bar = scene.root()->addChild(std::make_unique<scene::ColorNode>(
                    render::Color {x % 32 ? 1.0f : 0.1f, 0.3f, x % 48 ? 0.2f : 0.9f, 1}));
            bar->setGeometry({x, 0, 16, 400});
        }
        auto *mover = scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
        auto *panel = static_cast<scene::SurfaceNode *>(
                scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
        panel->setGeometry({100, 100, 120, 90});
        const render::OutputRenderContext context {"test", base::Rect(base::Point(), size), size, scale};
        renderer->setOutputContext(context);
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        std::vector<uint8_t> pixels(120 * 90 * 4, 0);
        panel->setTexture(renderer->createTexture({120, 90}, pixels.data()));
        scene::DamageTracker tracker;
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer->keepsBackdrop(scope, owner);
        };
        for (int frame = 0; frame < 10; ++frame) {
            mover->setGeometry({60 + 8 * frame, 60, 20, 200});
            render::GlassParams glass;
            glass.enabled = true;
            glass.blurSigma = 3;
            glass.tintAlpha = 0.05f + 0.04f * frame;
            glass.displacement = 10 + 3.0f * frame;
            glass.rim = 0.1f * frame;
            panel->setBackgroundBlur({0, 0, 120, 90}, 14, glass);
            const auto damage = tracker.update(*scene.root(), context.logicalViewport, scale);
            const base::Rect physical = render::physicalDamage(damage, context, size);
            const base::Rect repaint = render::coverSamples(physical, tracker.samples(kept), context, size);
            const auto keptBackdrops = tracker.keptBackdrops(kept);
            if (frame > 0) {
                EXPECT_TRUE(keptBackdrops.size() == 1 && !keptBackdrops.front().stale
                            && !keptBackdrops.front().changed.isEmpty())
                        << "scale=" << scale << " frame=" << frame;
            }
            render::EglRendererTestAccess::applyRepaint(*renderer, repaint);
            {
                const render::BackdropPass backdrops(*renderer, scope, keptBackdrops);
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
            // Glass shading rounds one rim pixel differently in a capture.
            EXPECT_LE(worst, 1) << "scale=" << scale << " frame=" << frame;
        }
        renderer->cancelFrame();
    }
    renderer->releaseTarget(target.get());
}
