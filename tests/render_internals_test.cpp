// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <GLES3/gl3.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "egl_test_util.h"
#include "loop_test_util.h"
#include "pixel_test_util.h"
#include "render/gl_program.h"
#include "render/gl_texture.h"
#include "base/region.h"
#include "base/strings.h"
#include "ui/geometry_conversions.h"

using namespace cutefish;
using namespace cutefish::render;

namespace {

constexpr char vertex[] =
        "attribute vec2 position; void main() { gl_Position = vec4(position, 0., 1.); }";
constexpr char fragment[] = "precision mediump float; void main() { gl_FragColor = vec4(1.); }";
constexpr char invalid[] = "this is not GLSL";

class RenderInternals : public testing::Test
{
protected:
    void SetUp() override
    {
        renderer = EglRendererTestAccess::create();
        ASSERT_TRUE(renderer);
        const EGLint attributes[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
        const auto surface =
                eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
        ASSERT_NE(surface, EGL_NO_SURFACE);
        target = std::make_unique<EglRenderTarget>(renderer->eglDisplay(), surface, nullptr,
                                                   base::Size(32, 32));
        renderer->setOutputContext({"test", base::Rect(10, 20, 32, 32), {32, 32}, 1, 0, 1});
        ASSERT_TRUE(renderer->beginFrame(target.get()));
    }

    void TearDown() override
    {
        if (renderer && target)
            renderer->releaseTarget(target.get());
        target.reset();
        renderer.reset();
    }

    std::unique_ptr<EglRenderer> renderer;
    std::unique_ptr<EglRenderTarget> target;
};

// Textures named 0 delete nothing, so the list is checked without a GPU.
TEST(GlTextureUsageTest, CountsTheLiveTexturesBySizeOwnerAndKind)
{
    const auto count = [](const GlTextureUsage &usage, const char *label) {
        for (const auto &[entry, counted] : usage.byLabel) {
            if (entry && !std::strcmp(entry, label))
                return counted;
        }
        return GlTextureUsage::Count();
    };
    const GlTextureUsage before = GlTexture::usage();
    auto icon = std::make_unique<GlTexture>(0, base::Size(64, 64));
    icon->label = "icon";
    static const char kIcon[] = "icon";
    auto second = std::make_unique<GlTexture>(0, base::Size(32, 32));
    second->label = kIcon;
    auto picture = std::make_unique<GlTexture>(0, base::Size(2048, 1024));
    picture->label = "picture";
    picture->mipmapped = true;
    auto client = std::make_unique<GlTexture>(0, base::Size(100, 100), PixelFormat::Rgba8888,
                                              0x8D65 /* GL_TEXTURE_EXTERNAL_OES */);
    auto unlabelled = std::make_unique<GlTexture>(0, base::Size(300, 300));

    GlTextureUsage usage = GlTexture::usage();
    const uint64_t pictureBytes = uint64_t(2048) * 1024 * 4 / 3 * 4;
    EXPECT_EQ(before.owned.textures + 4, usage.owned.textures);
    EXPECT_EQ(before.owned.bytes + 64 * 64 * 4 + 32 * 32 * 4 + pictureBytes + 300 * 300 * 4, usage.owned.bytes);
    EXPECT_EQ(before.imported.textures + 1, usage.imported.textures);
    EXPECT_EQ(before.imported.bytes + 100 * 100 * 4, usage.imported.bytes);
    EXPECT_EQ(before.bySize[0].textures + 2, usage.bySize[0].textures);
    EXPECT_EQ(before.bySize[2].textures + 1, usage.bySize[2].textures);
    EXPECT_EQ(before.bySize[4].textures + 1, usage.bySize[4].textures);
    EXPECT_EQ(count(before, "icon").textures + 2, count(usage, "icon").textures);
    EXPECT_EQ(count(before, "picture").bytes + pictureBytes, count(usage, "picture").bytes);
    ASSERT_FALSE(usage.large.empty());
    EXPECT_TRUE(std::any_of(usage.large.begin(), usage.large.end(), [](const GlTextureUsage::Large &large) {
        return large.size == base::Size(2048, 1024) && large.mipmapped && !std::strcmp(large.label, "picture");
    }));

    second.reset();
    usage = GlTexture::usage();
    EXPECT_EQ(before.owned.textures + 3, usage.owned.textures);
    EXPECT_EQ(count(before, "icon").textures + 1, count(usage, "icon").textures);
    icon.reset();
    picture.reset();
    client.reset();
    unlabelled.reset();
    usage = GlTexture::usage();
    EXPECT_EQ(before.owned.textures, usage.owned.textures);
    EXPECT_EQ(before.owned.bytes, usage.owned.bytes);
    EXPECT_EQ(before.imported.textures, usage.imported.textures);
}

TEST(ProgramInitialization, CompileLinkFailureAndMoveOwnership)
{
    auto context = EglContext::createSurfaceless();
    ASSERT_TRUE(context);
    EXPECT_FALSE(GlProgram::create(invalid, fragment));
    EXPECT_FALSE(GlProgram::create(vertex, invalid));
    EXPECT_FALSE(GlProgram::create(
            "varying vec2 value; void main() { value = vec2(1.); gl_Position = vec4(0.); }",
            "precision mediump float; varying vec3 value; void main() { gl_FragColor = vec4(value, "
            "1.); }"));
    auto program = GlProgram::create(vertex, fragment);
    ASSERT_TRUE(program);
    const GLuint name = program;
    EXPECT_GE(program.attribute("position"), 0);
    EXPECT_EQ(program.attribute("position"), glGetAttribLocation(name, "position"));
    EXPECT_EQ(program.uniform("absent"), -1);
    auto moved = std::move(program);
    EXPECT_FALSE(program);
    EXPECT_TRUE(glIsProgram(name));
    moved.reset();
    EXPECT_FALSE(glIsProgram(name));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(ProgramInitialization, PartialFailureCanRetryAndTeardownWithoutCurrentContext)
{
    auto renderer = EglRendererTestAccess::uninitialized();
    ASSERT_TRUE(renderer);
    for (int attempt = 0; attempt < 3; ++attempt) {
        EXPECT_FALSE(EglRendererTestAccess::initialize(*renderer, invalid));
        EXPECT_FALSE(EglRendererTestAccess::hasPrograms(*renderer));
    }
    ASSERT_TRUE(EglRendererTestAccess::initialize(*renderer));
    EXPECT_TRUE(EglRendererTestAccess::hasPrograms(*renderer));
    ASSERT_TRUE(
            eglMakeCurrent(renderer->eglDisplay(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    renderer.reset();
    EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);

    renderer = EglRendererTestAccess::uninitialized();
    ASSERT_TRUE(renderer);
    EXPECT_FALSE(EglRendererTestAccess::initialize(*renderer, invalid));
    ASSERT_TRUE(
            eglMakeCurrent(renderer->eglDisplay(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    renderer.reset();
    EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);
}

TEST(ProgramInitialization, BlurShaderFailureStillGivesARenderer)
{
    auto renderer = EglRendererTestAccess::uninitialized();
    ASSERT_TRUE(renderer);
    ASSERT_TRUE(EglRendererTestAccess::initialize(*renderer, nullptr, nullptr, invalid));
    EXPECT_FALSE(EglRendererTestAccess::hasBackdrop(*renderer));
    const EGLint attributes[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const auto surface =
            eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    EglRenderTarget target(renderer->eglDisplay(), surface, nullptr, base::Size(16, 16));
    renderer->setOutputContext({"test", base::Rect(0, 0, 16, 16), {16, 16}, 1, 0, 1});
    ASSERT_TRUE(renderer->beginFrame(&target));
    const auto image = renderer->captureFrame([&] {
        renderer->clear({0, 1, 0, 1});
        renderer->drawBackgroundBlur({0, 0, 16, 16}, 8, {0, 0, 16, 16}, {}, {});
    });
    renderer->releaseTarget(&target);
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(image.pixel(0, 0), test::kGreen);
}

TEST(ProgramInitialization, InvalidConfigDoesNotPreventLaterInitialization)
{
    EXPECT_FALSE(EglContext::createSurfaceless(1000));
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, FailedReplacementPreservesDrawingAndOptionalSamplerCanFail)
{
    EXPECT_FALSE(EglRendererTestAccess::initialize(*renderer, invalid));
    EXPECT_TRUE(EglRendererTestAccess::hasPrograms(*renderer));
    auto image = renderer->captureFrame([&] {
        renderer->clear({0, 1, 0, 1});
    });
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(image.pixel(0, 0), test::kGreen);
    ASSERT_TRUE(EglRendererTestAccess::initialize(*renderer, nullptr, invalid));
    EXPECT_FALSE(EglRendererTestAccess::hasExternalProgram(*renderer));
    const uint8_t pixel[] = {255, 0, 0, 255};
    auto texture = renderer->createTexture({1, 1}, pixel);
    ASSERT_TRUE(texture);
    image = renderer->captureFrame([&] {
        renderer->clear({0, 0, 0, 1});
        renderer->drawTexture(texture.get(), {10, 20, 32, 32}, 1);
    });
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(image.pixel(16, 16), test::kRed);
    EXPECT_FALSE(renderer->importDmaBuf({}));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, RenderToImageReadsUprightPixelsAndKeepsTheFrame)
{
    const uint8_t pixels[] = {255, 0, 0, 255, 0, 0, 255, 255};
    auto texture = renderer->createTexture({2, 1}, pixels);
    ASSERT_TRUE(texture);
    const auto image = renderer->renderToImage({8, 4}, [&] {
        renderer->drawTextureF(texture.get(), base::RectF(0, 0, 8, 2), 1);
    });
    ASSERT_EQ(image.size(), base::Size(8, 4));
    EXPECT_EQ(image.format(), ui::Bitmap::Format::Argb32Premultiplied);
    EXPECT_EQ(image.pixel(1, 0), test::kRed);
    EXPECT_EQ(image.pixel(6, 1), test::kBlue);
    EXPECT_EQ(test::alpha(image.pixel(6, 3)), 0);
    EXPECT_EQ(renderer->outputContext().logicalViewport, base::Rect(10, 20, 32, 32));
    EXPECT_EQ(renderer->viewportSize(), base::Size(32, 32));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, APartialUploadTakesOnlyItsDamageFromPaddedRows)
{
    constexpr int stride = 10 * 4;
    std::vector<uint8_t> red(stride * 4), blue(stride * 4);
    for (size_t i = 0; i < red.size(); i += 4) {
        red[i] = 255;
        red[i + 3] = 255;
        blue[i + 2] = 255;
        blue[i + 3] = 255;
    }
    auto texture = renderer->createTexture({8, 4}, red.data(), stride, PixelFormat::Rgba8888);
    ASSERT_TRUE(texture);
    const base::Region damage = base::Region(base::Rect(2, 1, 3, 2)) + base::Rect(7, 3, 1, 1);
    ASSERT_TRUE(renderer->updateTexture(texture.get(), blue.data(), stride, PixelFormat::Rgba8888,
                                        damage));
    const auto image = renderer->renderToImage({8, 4}, [&] {
        renderer->drawTextureF(texture.get(), base::RectF(0, 0, 8, 4), 1);
    });
    ASSERT_EQ(image.size(), base::Size(8, 4));
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 8; ++x) {
            EXPECT_EQ(image.pixel(x, y), damage.contains(base::Point(x, y)) ? test::kBlue : test::kRed)
                    << x << "," << y;
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, TransformedTextureKeepsAFrameUprightAcrossOutputRotations)
{
    const uint8_t pixels[] = {255, 0, 0, 255, 0, 0, 255, 255};
    auto texture = renderer->createTexture({2, 1}, pixels);
    ASSERT_TRUE(texture);
    const base::RectF viewport(10, 20, 32, 32);
    for (const auto &[transform, degrees] : {std::pair {1u, 90}, {2u, -180}, {3u, -90}}) {
        renderer->setOutputContext({"test", base::Rect(10, 20, 32, 32), {32, 32}, 1, transform, 1});
        base::AffineTransform turn;
        turn.translate(viewport.center().x(), viewport.center().y());
        turn.rotate(degrees);
        turn.translate(-viewport.center().x(), -viewport.center().y());
        const auto image = renderer->captureFrame([&] {
            renderer->clear({0, 0, 0, 1});
            renderer->drawTextureTransformed(texture.get(), viewport, turn, 1);
        });
        ASSERT_FALSE(image.isNull());
        EXPECT_EQ(image.pixel(4, 16), test::kRed) << transform;
        EXPECT_EQ(image.pixel(28, 16), test::kBlue) << transform;
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, BackdropSamplesWhatIsUnderItOnARotatedOutput)
{
    const base::Rect layout(0, 0, 48, 32);
    const auto paint = [&](const GlassParams &glass) {
        renderer->clear({0, 0, 0, 1});
        renderer->fillRect({0, 0, 24, 16}, {1, 0, 0, 1});
        renderer->fillRect({24, 0, 24, 16}, {0, 1, 0, 1});
        renderer->fillRect({0, 16, 24, 16}, {0, 0, 1, 1});
        renderer->fillRect({30, 20, 6, 12}, {1, 1, 1, 1});
        renderer->drawBackgroundBlur({8, 4, 28, 22}, 4, layout, glass, {});
    };
    GlassParams glass;
    glass.enabled = true;
    for (const auto &params : {GlassParams {}, glass}) {
        renderer->setOutputContext({"test", layout, layout.size(), 1, 0, 1});
        const auto upright = renderer->captureImage(renderer->outputContext(), layout.size(),
                                                    [&] { paint(params); });
        ASSERT_FALSE(upright.isNull());
        for (const uint32_t transform : {1u, 2u, 3u}) {
            const base::Size physical = transform % 2 ? layout.size().transposed() : layout.size();
            renderer->setOutputContext({"test", layout, physical, 1, transform, 1});
            const auto turned = renderer->captureImage(renderer->outputContext(), physical,
                                                       [&] { paint(params); });
            ASSERT_FALSE(turned.isNull());
            int worst = 0;
            for (int y = 0; y < layout.height(); ++y) {
                for (int x = 0; x < layout.width(); ++x) {
                    const base::Point at = transform == 1
                            ? base::Point(y, layout.width() - 1 - x)
                            : transform == 2
                            ? base::Point(layout.width() - 1 - x, layout.height() - 1 - y)
                            : base::Point(layout.height() - 1 - y, x);
                    const uint32_t expected = upright.pixel(x, y);
                    const uint32_t actual = test::pixelAt(turned, at);
                    worst = std::max({worst, std::abs(test::red(expected) - test::red(actual)),
                                      std::abs(test::green(expected) - test::green(actual)),
                                      std::abs(test::blue(expected) - test::blue(actual))});
                }
            }
            EXPECT_LE(worst, 2) << "transform " << transform << " glass " << params.enabled;
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, CachedBackdropMasksAndScratchMatchAFreshDraw)
{
    const base::Rect layout(0, 0, 64, 48);
    const OutputRenderContext context {"test", layout, {80, 60}, 1.25, 0, 1};
    GlassParams glass;
    glass.enabled = true;
    const auto frame = [&](int shift) {
        return renderer->captureImage(context, {80, 60}, [&] {
            renderer->clear({0, 0, 0, 1});
            renderer->fillRect({0, 0, 32, 24}, {1, 0, 0, 1});
            renderer->fillRect({32, 24, 32, 24}, {0, 0, 1, 1});
            ui::Path ellipse;
            const base::Rect lens(4 + shift, 6 + shift, 22, 16);
            ellipse.addEllipse(ui::fromBase(base::RectF(lens)));
            renderer->drawBackgroundBlur(lens, 0, layout, {}, ellipse);
            ui::Path triangle;
            triangle.moveTo(36, 30);
            triangle.lineTo(60, 30);
            triangle.lineTo(48, 46);
            triangle.close();
            renderer->drawBackgroundBlur({36, 30, 24, 16}, 0, layout, glass, triangle);
        });
    };
    const auto fresh = [&](int shift) {
        renderer->releaseTarget(target.get());
        EXPECT_TRUE(renderer->beginFrame(target.get()));
        return frame(shift);
    };
    renderer->setOutputContext(context);
    const ui::Bitmap still = fresh(0);
    const ui::Bitmap moved = fresh(3);
    ASSERT_FALSE(still.isNull());
    ASSERT_NE(still, moved);
    for (const int shift : {0, 3, 0, 3, 0})
        EXPECT_EQ(frame(shift), shift ? moved : still) << shift;
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

class BackdropRelease : public RenderInternals
{
protected:
    void SetUp() override
    {
        RenderInternals::SetUp();
        renderer->endFrame();
        EglRendererTestAccess::setBackdropReleaseDelay(*renderer, std::chrono::milliseconds(20));
        renderer->setOutputContext({"test", layout, layout.size(), 1, 0, 1});
        output = makeTarget();
        ASSERT_TRUE(output);
        glass.enabled = true;
    }

    void TearDown() override
    {
        if (renderer && output)
            renderer->releaseTarget(output.get());
        output.reset();
        RenderInternals::TearDown();
    }

    std::unique_ptr<EglRenderTarget> makeTarget()
    {
        const EGLint attributes[] = {EGL_WIDTH, layout.width(), EGL_HEIGHT, layout.height(), EGL_NONE};
        const auto surface =
                eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
        if (surface == EGL_NO_SURFACE)
            return nullptr;
        return std::make_unique<EglRenderTarget>(renderer->eglDisplay(), surface, nullptr, layout.size());
    }

    struct Blur {
        uint64_t owner = 0;
        base::Rect lens;
    };

    void paint(uint64_t scope, const std::vector<Blur> &blurs)
    {
        std::vector<KeptBackdrop> fresh;
        for (const Blur &blur : blurs) {
            if (blur.owner)
                fresh.push_back({blur.owner, {}});
        }
        const BackdropPass pass(*renderer, scope, fresh);
        renderer->clear({0, 0, 0, 1});
        renderer->fillRect({0, 0, 128, 256}, {1, 0, 0, 1});
        for (const Blur &blur : blurs) {
            ui::Path ellipse;
            ellipse.addEllipse(ui::fromBase(base::RectF(blur.lens)));
            renderer->drawBackgroundBlur(blur.lens, 0, layout, glass, ellipse, blur.owner);
        }
    }

    void frame(EglRenderTarget *into, uint64_t scope, const std::vector<Blur> &blurs)
    {
        ASSERT_TRUE(renderer->beginFrame(into));
        paint(scope, blurs);
        renderer->endFrame();
    }

    ui::Bitmap capturedFrame(EglRenderTarget *into, uint64_t scope, const std::vector<Blur> &blurs)
    {
        EXPECT_TRUE(renderer->beginFrame(into));
        const ui::Bitmap image = renderer->captureFrame([&] { paint(scope, blurs); });
        renderer->endFrame();
        return image;
    }

    void idle() { test::runFor(std::chrono::milliseconds(80)); }

    bool waitForHolding(size_t scratch, size_t masks)
    {
        return test::runUntil([&] { return holding().scratch == scratch && holding().masks == masks; });
    }

    BackdropFilter::Holding holding() const { return EglRendererTestAccess::backdropHolding(*renderer); }

    const base::Rect layout {0, 0, 256, 256};
    GlassParams glass;
    std::unique_ptr<EglRenderTarget> output;
};

struct RestoreGlassPolicies {
    bool adaptive = adaptiveGlassQuality();
    std::optional<Color> opaque = opaqueBackdrop();
    bool mandatory = [] {
        GlassParams exempt;
        exempt.ignoresOpaqueBackdrop = true;
        return effectiveOpaqueBackdrop(exempt).has_value();
    }();

    ~RestoreGlassPolicies()
    {
        setAdaptiveGlassQuality(adaptive);
        setOpaqueBackdrop(opaque, mandatory);
    }
};

TEST_F(BackdropRelease, AdaptiveGlassKeepsItsTierAcrossClipMoveAndFreshTrackedCapture)
{
    const RestoreGlassPolicies restore;
    setOpaqueBackdrop(std::nullopt);
    struct Sample {
        ui::Bitmap image;
        BackdropFilter::MemoryStats memory;
    };
    const auto draw = [&](bool adaptive, uint64_t scope, uint64_t owner, const base::Rect &lens,
                          const base::Rect &clip, uint32_t transform = 0,
                          bool nested = false, const ui::Path &shape = {}) -> Sample {
        setAdaptiveGlassQuality(adaptive);
        renderer->releaseTarget(output.get());
        renderer->setOutputContext({"quality-test", layout, layout.size(), 1, transform, 1});
        if (!renderer->beginFrame(output.get())) {
            ADD_FAILURE() << "Unable to begin frame";
            return {};
        }
        const auto image = renderer->captureFrame([&] {
            const auto stripes = [&] {
                renderer->clear({0.2f, 0.1f, 0.4f, 1});
                for (int x = 0; x < layout.width(); x += 7)
                    renderer->fillRect({x, 0, 3, layout.height()}, {0.9f, 0.8f, 0.1f, 1});
            };
            stripes();
            const auto lensDraw = [&] {
                const BackdropPass pass(*renderer, scope, {{owner, {}}});
                renderer->drawBackgroundBlur(lens, 8, clip, glass, shape, owner);
            };
            if (nested) {
                std::unique_ptr<Texture> layer;
                EXPECT_TRUE(renderer->renderToTexture(layer, layout, lensDraw));
                renderer->drawTexture(layer.get(), layout, 1);
            } else {
                lensDraw();
            }
        });
        renderer->endFrame();
        return {image, renderer->backdropMemoryStats()};
    };

    const base::Rect large(-500, -500, 1200, 1000);
    const auto full = draw(false, 1, 7, large, layout);
    const auto half = draw(true, 1, 7, large, layout);
    ASSERT_FALSE(full.image.isNull());
    ASSERT_FALSE(half.image.isNull());
    ASSERT_GT(full.memory.keptBytes, 0u);
    EXPECT_EQ(half.memory.keptBytes * 4, full.memory.keptBytes);
    EXPECT_NE(half.image, full.image);
    const auto fresh = draw(true, 0, 7, large, layout);
    ASSERT_FALSE(fresh.image.isNull());
    EXPECT_EQ(fresh.memory.keptBytes, 0u);
    EXPECT_EQ(fresh.image, half.image);

    const base::Rect moved = large.translated(base::Point(-200, -200));
    const base::Rect clip(40, 0, 32, 256);
    const auto clippedFull = draw(false, 1, 7, moved, clip);
    const auto clippedHalf = draw(true, 1, 7, moved, clip);
    EXPECT_GT(clippedFull.memory.keptBytes, 0u);
    EXPECT_EQ(clippedHalf.memory.keptBytes * 4, clippedFull.memory.keptBytes);

    const auto directOld = draw(false, 0, 0, large, layout);
    const auto directNew = draw(true, 0, 0, large, layout);
    EXPECT_EQ(directNew.image, directOld.image);
    EXPECT_EQ(directNew.memory.scratchBytes, directOld.memory.scratchBytes);

    // The shape can extend beyond the lens; it doesn't determine the tier.
    ui::Path shape;
    shape.addEllipse(ui::fromBase(base::RectF(-500, -500, 1200, 1000)));
    const base::Rect small(-500, -500, 900, 900);
    const auto shapedOld = draw(false, 1, 7, small, layout, 0, false, shape);
    const auto shapedNew = draw(true, 1, 7, small, layout, 0, false, shape);
    EXPECT_EQ(shapedNew.memory.keptBytes, shapedOld.memory.keptBytes);
    EXPECT_EQ(shapedNew.image, shapedOld.image);

    for (bool nested : {false, true}) {
        const auto turnedOld = draw(false, 1, 7, large, layout, 1, nested);
        const auto turnedNew = draw(true, 1, 7, large, layout, 1, nested);
        ASSERT_FALSE(turnedOld.image.isNull());
        EXPECT_EQ(turnedNew.memory.keptBytes, turnedOld.memory.keptBytes);
        EXPECT_EQ(turnedNew.image, turnedOld.image);
    }
    const auto nestedOld = draw(false, 1, 7, large, layout, 0, true);
    const auto nestedNew = draw(true, 1, 7, large, layout, 0, true);
    EXPECT_GT(nestedOld.memory.keptBytes, 0u);
    EXPECT_EQ(nestedNew.memory.keptBytes * 4, nestedOld.memory.keptBytes);

    setOpaqueBackdrop(Color {0.2f, 0.4f, 0.6f, 1});
    const auto opaqueOld = draw(false, 1, 7, large, layout);
    const auto opaqueNew = draw(true, 1, 7, large, layout);
    EXPECT_GT(opaqueNew.memory.opaqueBytes, 0u);
    EXPECT_EQ(opaqueNew.memory.scratchBytes, 0u);
    EXPECT_EQ(opaqueNew.memory.keptBytes, 0u);
    EXPECT_EQ(opaqueNew.image, opaqueOld.image);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, AdaptiveGlassLowersTheActualLargeCaptureAndReportsVisualDelta)
{
    const RestoreGlassPolicies restore;
    setOpaqueBackdrop(std::nullopt);
    // Native-sized capture (not a cropped nominally large lens).
    const base::Size size(1600, 1000);
    const base::Rect bounds(base::Point(), size);
    const OutputRenderContext context {"large-quality", bounds, size, 1, 0, 1};
    GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 1.2f;
    struct Sample {
        ui::Bitmap image;
        uint64_t keptBytes = 0;
    };
    const auto draw = [&](bool enabled) -> Sample {
        setAdaptiveGlassQuality(enabled);
        renderer->releaseTarget(target.get());
        if (!renderer->beginFrame(target.get())) {
            ADD_FAILURE() << "Unable to begin frame";
            return {};
        }
        const auto image = renderer->captureImage(context, size, [&] {
            const BackdropPass pass(*renderer, 1, {{7, {}}});
            renderer->clear({0.12f, 0.35f, 0.6f, 1});
            for (int x = 0; x < size.width(); x += 9)
                renderer->fillRect({x, 0, 4, size.height()}, {0.9f, 0.75f, 0.15f, 1});
            renderer->fillRect({64, 64, 600, 100}, {0.1f, 0.8f, 0.4f, 1});
            renderer->drawBackgroundBlur(bounds, 16, bounds, glass, {}, 7);
        });
        return {image, renderer->backdropMemoryStats().keptBytes};
    };
    const auto full = draw(false);
    const auto reduced = draw(true);
    ASSERT_FALSE(full.image.isNull());
    ASSERT_FALSE(reduced.image.isNull());
    ASSERT_EQ(full.image.size(), reduced.image.size());
    ASSERT_EQ(full.image.format(), reduced.image.format());
    EXPECT_EQ(full.keptBytes, uint64_t(size.width()) * size.height() * 4);
    EXPECT_EQ(reduced.keptBytes * 4, full.keptBytes);
    uint64_t absoluteDelta = 0;
    int maxDelta = 0;
    for (int y = 0; y < size.height(); ++y) {
        const uint8_t *a = full.image.bits() + size_t(y) * full.image.stride();
        const uint8_t *b = reduced.image.bits() + size_t(y) * reduced.image.stride();
        for (int x = 0; x < size.width() * 4; ++x) {
            const int delta = std::abs(int(a[x]) - int(b[x]));
            absoluteDelta += delta;
            maxDelta = std::max(maxDelta, delta);
        }
    }
    EXPECT_GT(absoluteDelta, 0u);
    RecordProperty("max_rgba8_channel_delta", maxDelta);
    RecordProperty("mean_rgba8_channel_delta_milli",
                   int(absoluteDelta * 1000 / (uint64_t(size.width()) * size.height() * 4)));
    RecordProperty("full_kept_texture_estimate_bytes", std::to_string(full.keptBytes));
    RecordProperty("half_kept_texture_estimate_bytes", std::to_string(reduced.keptBytes));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, DisabledScratchCapRetainsExistingExpiryBehavior)
{
    EXPECT_EQ(renderer->backdropMemoryStats().scratchCapBytes, 0u);
    for (int width : {40, 60, 80})
        frame(output.get(), 1, {{7, {10, 10, width, 24}}});
    const auto stats = renderer->backdropMemoryStats();
    EXPECT_EQ(holding().scratch, 3u);
    EXPECT_GT(stats.scratchBytes, 0u);
    EXPECT_EQ(stats.scratchBytes, stats.frameScratchBytes);
    EXPECT_EQ(stats.frameProtectedOverageBytes, 0u);
    EXPECT_EQ(stats.capEvictions, 0u);
    EXPECT_EQ(stats.capEvictedBytes, 0u);
}

TEST_F(BackdropRelease, ScratchCapRetainsTheCurrentAndPreviousFrameAndRemakesAnOldSet)
{
    renderer->setBackdropScratchCacheCap(1);
    const std::vector<Blur> first {{7, {10, 10, 40, 24}}};
    const auto fresh = capturedFrame(output.get(), 1, first);
    ASSERT_FALSE(fresh.isNull());
    const auto firstStats = renderer->backdropMemoryStats();
    ASSERT_EQ(holding().scratch, 1u);
    ASSERT_GT(firstStats.scratchBytes, 1u);
    EXPECT_EQ(firstStats.frameProtectedOverageBytes, firstStats.scratchBytes - 1);
    EXPECT_EQ(firstStats.frameCapEvictions, 0u);
    EXPECT_FALSE(EglRendererTestAccess::backdropReleaseArmed(*renderer));

    ASSERT_FALSE(capturedFrame(output.get(), 1, {{7, {10, 10, 60, 32}}}).isNull());
    ASSERT_EQ(holding().scratch, 2u);
    EXPECT_EQ(renderer->backdropMemoryStats().frameCapEvictions, 0u);
    const bool existingIdleRelease = EglRendererTestAccess::backdropReleaseArmed(*renderer);
    ASSERT_FALSE(capturedFrame(output.get(), 1, {{7, {10, 10, 80, 40}}}).isNull());
    const auto trimmed = renderer->backdropMemoryStats();
    EXPECT_EQ(holding().scratch, 2u);
    EXPECT_EQ(holding().kept, 1u);
    EXPECT_EQ(holding().masks, 3u);
    EXPECT_EQ(trimmed.frameCapEvictions, 1u);
    EXPECT_EQ(trimmed.frameCapEvictedBytes, firstStats.scratchBytes);
    EXPECT_EQ(trimmed.capEvictions, 1u);
    EXPECT_EQ(trimmed.capEvictedBytes, firstStats.scratchBytes);
    EXPECT_EQ(trimmed.frameScratchBytes, trimmed.scratchBytes);
    EXPECT_EQ(trimmed.frameProtectedOverageBytes, trimmed.scratchBytes - 1);
    EXPECT_EQ(EglRendererTestAccess::backdropReleaseArmed(*renderer), existingIdleRelease);
    EXPECT_EQ(capturedFrame(output.get(), 1, first), fresh);
    EXPECT_EQ(holding().scratch, 2u);
    EXPECT_EQ(renderer->backdropMemoryStats().capEvictions, 2u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, ScratchCapExpiresOnlyTheOldestSetsNeededToMeetTheSoftLimit)
{
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    const uint64_t first = renderer->backdropMemoryStats().scratchBytes;
    frame(output.get(), 1, {{7, {10, 10, 60, 32}}});
    frame(output.get(), 1, {{7, {10, 10, 80, 40}}});
    const uint64_t total = renderer->backdropMemoryStats().scratchBytes;
    ASSERT_GT(total, first);
    renderer->setBackdropScratchCacheCap(total - first);
    frame(output.get(), 1, {{7, {10, 10, 80, 40}}});
    const auto trimmed = renderer->backdropMemoryStats();
    EXPECT_EQ(holding().scratch, 2u);
    EXPECT_EQ(trimmed.scratchBytes, total - first);
    EXPECT_EQ(trimmed.frameCapEvictions, 1u);
    EXPECT_EQ(trimmed.frameCapEvictedBytes, first);
    EXPECT_EQ(trimmed.frameProtectedOverageBytes, 0u);
    frame(output.get(), 1, {{7, {10, 10, 80, 40}}});
    EXPECT_EQ(renderer->backdropMemoryStats().frameCapEvictions, 0u);
    EXPECT_EQ(renderer->backdropMemoryStats().frameCapEvictedBytes, 0u);
    EXPECT_EQ(renderer->backdropMemoryStats().capEvictions, 1u);
}

TEST_F(BackdropRelease, ScratchCapPreservesASetSharedWithAnIdleOutput)
{
    renderer->setBackdropScratchCacheCap(1);
    auto other = makeTarget();
    ASSERT_TRUE(other);
    const TargetRetirement retirement {renderer.get(), other.get()};
    const base::Rect shared(10, 10, 40, 24);
    frame(output.get(), 1, {{7, shared}});
    frame(other.get(), 2, {{8, shared}});
    EXPECT_EQ(holding().scratch, 1u);
    const auto sharedBytes = renderer->backdropMemoryStats().scratchBytes;
    for (int width : {60, 80, 50})
        frame(other.get(), 2, {{8, {10, 10, width, 32}}});
    EXPECT_EQ(holding().scratch, 3u);
    EXPECT_EQ(holding().kept, 2u);
    EXPECT_TRUE(renderer->keepsBackdrop(1, 7));
    EXPECT_TRUE(renderer->keepsBackdrop(2, 8));
    const auto kept = renderer->backdropMemoryStats();
    EXPECT_GT(kept.scratchBytes, sharedBytes);
    EXPECT_EQ(kept.capEvictions, 1u);
    // Once the first output explicitly drops its backdrop, its historical
    // set too is eligible. The other output's working set is not.
    frame(output.get(), 1, {});
    EXPECT_EQ(holding().scratch, 1u);
    EXPECT_EQ(holding().kept, 1u);
    EXPECT_TRUE(renderer->keepsBackdrop(2, 8));
    EXPECT_EQ(renderer->backdropMemoryStats().capEvictions, 3u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, ScratchCapProtectsAnonymousAndPendingBackdropSets)
{
    renderer->setBackdropScratchCacheCap(1);
    frame(output.get(), 1, {{0, {10, 10, 40, 24}}});
    frame(output.get(), 1, {{7, {10, 10, 60, 32}}});
    auto other = makeTarget();
    ASSERT_TRUE(other);
    const TargetRetirement retirement {renderer.get(), other.get()};
    frame(other.get(), 2, {{8, {10, 10, 80, 40}}});
    ASSERT_TRUE(renderer->beginFrame(output.get()));
    const base::Rect changed(20, 20, 6, 8);
    {
        const BackdropPass pass(*renderer, 1, {{7, changed}});
        renderer->clear({0, 0, 0, 1});
    }
    renderer->endFrame();
    EXPECT_EQ(renderer->keptBackdropChange(1, 7), changed);
    EXPECT_EQ(holding().scratch, 3u);
    EXPECT_EQ(renderer->backdropMemoryStats().capEvictions, 0u);
    // The ordinary begin-pass policy discards the unfinished retained result.
    // Only then may the historical scratch of that owner be reclaimed.
    frame(output.get(), 1, {});
    EXPECT_EQ(holding().scratch, 2u);
    EXPECT_EQ(renderer->backdropMemoryStats().capEvictions, 1u);
    EXPECT_FALSE(renderer->keptBackdropChange(1, 7));
}

TEST_F(BackdropRelease, ScratchCapPreservesThePixelsOfARetainedPartialRedo)
{
    renderer->setBackdropScratchCacheCap(1);
    const base::Rect lens(60, 60, 80, 40);
    const base::Rect changed(75, 68, 10, 20);
    glass.displacement = 0;
    const auto draw = [&](uint64_t scope, bool patch) {
        EXPECT_TRUE(renderer->beginFrame(output.get()));
        const auto image = renderer->captureFrame([&] {
            const uint64_t owner = scope ? 7 : 0;
            const BackdropPass pass(*renderer, scope, {{owner, patch ? changed : base::Rect()}});
            renderer->clear({0, 0, 0, 1});
            renderer->fillRect({0, 0, 128, 256}, {1, 0, 0, 1});
            if (patch)
                renderer->fillRect(changed, {0, 1, 0, 1});
            renderer->drawBackgroundBlur(lens, 8, layout, glass, {}, owner);
        });
        renderer->endFrame();
        return image;
    };
    const auto original = draw(1, false);
    ASSERT_FALSE(original.isNull());
    ASSERT_TRUE(renderer->keepsBackdrop(1, 7));
    auto other = makeTarget();
    ASSERT_TRUE(other);
    const TargetRetirement retirement {renderer.get(), other.get()};
    for (int width : {40, 60, 50})
        frame(other.get(), 2, {{8, {10, 10, width, 24}}});
    ASSERT_GT(renderer->backdropMemoryStats().capEvictions, 0u);
    ASSERT_TRUE(renderer->keepsBackdrop(1, 7));
    const auto partial = draw(1, true);
    ASSERT_TRUE(renderer->keepsBackdrop(1, 7));
    const auto complete = draw(0, true);
    ASSERT_FALSE(complete.isNull());
    ASSERT_FALSE(partial.isNull());
    EXPECT_NE(original, partial);
    int worst = 0;
    for (int y = 0; y < layout.height(); ++y) {
        for (int x = 0; x < layout.width(); ++x) {
            const uint32_t a = partial.pixel(x, y), b = complete.pixel(x, y);
            for (int shift = 0; shift < 32; shift += 8)
                worst = std::max(worst, std::abs(int(a >> shift & 0xff) - int(b >> shift & 0xff)));
        }
    }
    EXPECT_LE(worst, 1);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, MemoryEstimatesCountOwnedTexturesIncludingAuraWithoutAliases)
{
    const uint64_t before = GlTexture::usage().owned.bytes;
    const auto check = [&] {
        const auto stats = renderer->backdropMemoryStats();
        EXPECT_EQ(GlTexture::usage().owned.bytes - before,
                  stats.scratchBytes + stats.maskBytes + stats.keptBytes + stats.opaqueBytes);
        return stats;
    };
    const auto oldOpaque = opaqueBackdrop();
    struct RestoreOpaque {
        std::optional<Color> old;
        ~RestoreOpaque() { setOpaqueBackdrop(old); }
    } restore {oldOpaque};
    setOpaqueBackdrop(std::nullopt);
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    const auto initial = check();
    ASSERT_GT(initial.maskBytes, 0u);
    ASSERT_GT(initial.keptBytes, 0u);
    ASSERT_GT(initial.scratchBytes, 0u);
    EXPECT_EQ(initial.opaqueBytes, 0u);

    glass.auraSigma = 24;
    glass.auraSpread = 16;
    const base::Rect bounds(10, 10, 60, 32);
    BackdropItem item;
    item.rect = base::RectF(14, 14, 52, 24);
    item.radius = 12;
    const auto aura = [&](uint64_t owner) {
        EXPECT_TRUE(renderer->beginFrame(output.get()));
        {
            const BackdropPass pass(*renderer, 2, {{owner, {}}});
            renderer->clear({1, 0, 0, 1});
            renderer->drawBackgroundBlurItems(bounds, {item}, layout, glass, owner);
        }
        renderer->endFrame();
    };
    aura(0);
    const auto anonymous = check();
    EXPECT_GT(anonymous.scratchBytes, initial.scratchBytes);
    aura(8);
    const auto named = check();
    EXPECT_GT(named.keptBytes, anonymous.keptBytes);

    setOpaqueBackdrop(Color {0.6f, 0.5f, 0.4f, 1});
    frame(output.get(), 3, {{9, {10, 10, 80, 40}}});
    EXPECT_GT(check().opaqueBytes, 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, TexturesOfASurfaceThatWentAreReleasedOnceFramesStop)
{
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    EXPECT_EQ(holding().scratch, 1u);
    EXPECT_EQ(holding().masks, 1u);
    EXPECT_FALSE(EglRendererTestAccess::backdropReleaseArmed(*renderer));
    frame(output.get(), 1, {});
    EXPECT_EQ(holding().kept, 0u);
    EXPECT_TRUE(EglRendererTestAccess::backdropReleaseArmed(*renderer));
    EXPECT_EQ(holding().scratch, 1u);
    EXPECT_TRUE(waitForHolding(0, 0));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, TexturesOfShownSurfacesStayThroughIdle)
{
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    for (int i = 0; i < 3; ++i)
        frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    idle();
    EXPECT_EQ(holding().scratch, 1u);
    EXPECT_EQ(holding().masks, 1u);
    EXPECT_EQ(holding().kept, 1u);
}

TEST_F(BackdropRelease, ASetSharedWithAShownSurfaceStays)
{
    glass.enabled = false;
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}, {8, {150, 180, 40, 24}}});
    EXPECT_EQ(holding().scratch, 1u);
    frame(output.get(), 1, {{8, {150, 180, 40, 24}}});
    idle();
    EXPECT_EQ(holding().scratch, 1u);
    frame(output.get(), 1, {});
    EXPECT_TRUE(waitForHolding(0, 0));
}

TEST_F(BackdropRelease, ABlurThatKeepsNothingAgesByFramesOnly)
{
    frame(output.get(), 1, {{0, {10, 10, 40, 24}}});
    frame(output.get(), 1, {{7, {150, 180, 60, 40}}});
    frame(output.get(), 1, {});
    EXPECT_TRUE(waitForHolding(1, 1));
}

TEST_F(BackdropRelease, SetsOfSizesAShownSurfaceLeftAreReleasedOnceFramesStop)
{
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    frame(output.get(), 1, {{7, {10, 10, 60, 32}}});
    frame(output.get(), 1, {{7, {10, 10, 80, 40}}});
    EXPECT_EQ(holding().scratch, 3u);
    EXPECT_EQ(holding().masks, 3u);
    EXPECT_TRUE(EglRendererTestAccess::backdropReleaseArmed(*renderer));
    EXPECT_TRUE(waitForHolding(1, 1));
    EXPECT_EQ(holding().kept, 1u);
    frame(output.get(), 1, {{7, {10, 10, 80, 40}}});
    EXPECT_EQ(holding().scratch, 1u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, ResizingOneSurfaceKeepsTheOtherSurfacesMask)
{
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}, {8, {10, 10, 40, 24}}});
    EXPECT_EQ(holding().masks, 1u);
    frame(output.get(), 1, {{7, {10, 10, 60, 32}}, {8, {10, 10, 40, 24}}});
    idle();
    EXPECT_EQ(holding().masks, 2u);
    frame(output.get(), 1, {{7, {10, 10, 60, 32}}, {8, {10, 10, 60, 32}}});
    EXPECT_TRUE(waitForHolding(1, 1));
}

TEST_F(BackdropRelease, AnOutputThatStillShowsItsSurfaceKeepsItsTextures)
{
    auto second = makeTarget();
    ASSERT_TRUE(second);
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    frame(second.get(), 2, {{8, {150, 180, 60, 40}}});
    EXPECT_EQ(holding().scratch, 2u);
    frame(output.get(), 1, {});
    EXPECT_TRUE(waitForHolding(1, 1));
    EXPECT_EQ(holding().kept, 1u);
    frame(second.get(), 2, {{8, {150, 180, 60, 40}}});
    EXPECT_EQ(holding().scratch, 1u);
    renderer->releaseTarget(second.get());
}

TEST_F(BackdropRelease, NothingGoesWhileFramesContinue)
{
    EglRendererTestAccess::setBackdropReleaseDelay(*renderer, std::chrono::milliseconds(200));
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    frame(output.get(), 1, {});
    for (int i = 0; i < 25; ++i) {
        test::runFor(std::chrono::milliseconds(20));
        frame(output.get(), 1, {});
    }
    EXPECT_EQ(holding().scratch, 1u);
    EXPECT_EQ(holding().masks, 1u);
    EXPECT_TRUE(waitForHolding(0, 0));
}

TEST_F(BackdropRelease, AReleaseOutsideAFrameLeavesTheNextDrawAsAFreshOne)
{
    const std::vector<Blur> blurs {{7, {10, 10, 40, 24}}, {8, {150, 180, 60, 40}}};
    const ui::Bitmap fresh = capturedFrame(output.get(), 1, blurs);
    ASSERT_FALSE(fresh.isNull());
    frame(output.get(), 1, {});
    ASSERT_TRUE(eglMakeCurrent(renderer->eglDisplay(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    EXPECT_TRUE(waitForHolding(0, 0));
    EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);
    EXPECT_EQ(capturedFrame(output.get(), 1, blurs), fresh);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(BackdropRelease, ARendererDestroyedWithTheReleasePendingLeavesNothingBehind)
{
    frame(output.get(), 1, {{7, {10, 10, 40, 24}}});
    frame(output.get(), 1, {});
    ASSERT_TRUE(EglRendererTestAccess::backdropReleaseArmed(*renderer));
    renderer->releaseTarget(output.get());
    output.reset();
    renderer->releaseTarget(target.get());
    target.reset();
    renderer.reset();
    idle();
}

TEST_F(RenderInternals, APartialPassRedrawsOnlyItsRectAndKeepsTheRest)
{
    std::unique_ptr<Texture> texture;
    const base::Rect bounds(10, 20, 16, 8);
    ASSERT_TRUE(renderer->renderToTexture(texture, bounds, [&] {
        renderer->fillRect(bounds, {1, 0, 0, 1});
    }));
    ASSERT_TRUE(renderer->renderToTexture(texture, bounds, base::Rect(18, 20, 8, 4), [&] {
        renderer->fillRect(bounds, {0, 0, 1, 1});
    }));
    const auto image = renderer->captureFrame([&] {
        renderer->clear({0, 0, 0, 1});
        renderer->drawTexture(texture.get(), bounds, 1);
    });
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(image.pixel(12, 1), test::kBlue);
    EXPECT_EQ(image.pixel(12, 6), test::kRed);
    EXPECT_EQ(image.pixel(2, 1), test::kRed);
    EXPECT_EQ(image.pixel(2, 6), test::kRed);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, ActiveClipsReadTheActualViewportAfterAnUnclippedDraw)
{
    const base::Rect bounds(10, 20, 32, 32);
    const RoundedShape clip {base::RectF(bounds), 5};
    const Color white {1, 1, 1, 1};
    const auto check = [](int count, float outline, std::optional<std::array<GLfloat, 4>> viewport) {
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        GLint actualCount = -1;
        glGetUniformiv(program, glGetUniformLocation(program, "uClipCount"), &actualCount);
        EXPECT_EQ(actualCount, count);
        GLfloat width = -1;
        glGetUniformfv(program, glGetUniformLocation(program, "uOutlineWidth"), &width);
        EXPECT_EQ(width, outline);
        GLfloat corners = -1;
        glGetUniformfv(program, glGetUniformLocation(program, "uContinuousCorners"), &corners);
        EXPECT_EQ(corners, continuousCorners() ? 1.0f : 0.0f);
        if (viewport) {
            std::array<GLfloat, 4> actual {};
            glGetUniformfv(program, glGetUniformLocation(program, "uViewportRect"), actual.data());
            EXPECT_EQ(actual, *viewport);
        }
    };

    glViewport(2, 3, 23, 17);
    renderer->pushRoundedClip(clip);
    renderer->fillRect(bounds, white);
    check(1, 0, std::array<GLfloat, 4> {2, 3, 23, 17});
    renderer->popRoundedClip();
    // The glass shader uses the corner setting even without a clipping stack.
    const bool previousCorners = continuousCorners();
    setContinuousCorners(!previousCorners);
    renderer->fillRect(bounds, white);
    check(0, 0, std::nullopt);
    setContinuousCorners(previousCorners);

    // No renderer-side viewport setter: a cached viewport from the last
    // clipped draw would put both the outline and the clip in the wrong place.
    glViewport(1, 4, 19, 21);
    renderer->drawRoundedOutline(clip, white, 2);
    check(0, 2, std::array<GLfloat, 4> {1, 4, 19, 21});
    renderer->fillRect(bounds, white);
    check(0, 0, std::nullopt);
    renderer->pushRoundedClip(clip);
    renderer->fillRect(bounds, white);
    check(1, 0, std::array<GLfloat, 4> {1, 4, 19, 21});
    renderer->popRoundedClip();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, NestedPassAndExceptionRestoreGeometryPresentationAndTarget)
{
    PresentationSubmission submission;
    renderer->presentationSubmission = &submission;
    renderer->setRasterScale(1.25);
    const auto context = renderer->outputContext();
    glViewport(2, 3, 23, 17);
    glEnable(GL_SCISSOR_TEST);
    glScissor(4, 5, 6, 7);

    const auto check = [&] {
        EXPECT_EQ(renderer->viewportSize(), base::Size(32, 32));
        EXPECT_EQ(renderer->outputContext().logicalViewport, context.logicalViewport);
        EXPECT_EQ(renderer->rasterScale(), 1.25);
        EXPECT_EQ(renderer->presentationSubmission, &submission);
        EXPECT_FALSE(renderer->capturing);
        GLint value, values[4];
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &value);
        EXPECT_EQ(value, 0);
        glGetIntegerv(GL_VIEWPORT, values);
        EXPECT_EQ(values[0], 2);
        EXPECT_EQ(values[1], 3);
        EXPECT_EQ(values[2], 23);
        EXPECT_EQ(values[3], 17);
        glGetIntegerv(GL_SCISSOR_BOX, values);
        for (int i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], 4 + i);
        EXPECT_TRUE(glIsEnabled(GL_SCISSOR_TEST));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };

    std::unique_ptr<Texture> outer, inner;
    ASSERT_TRUE(renderer->renderToTexture(outer, {11, 21, 12, 12}, [&] {
        EXPECT_EQ(renderer->presentationSubmission, nullptr);
        const base::Size viewport = renderer->viewportSize();
        GLint framebuffer;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        ASSERT_TRUE(renderer->renderToTexture(inner, {12, 22, 4, 4}, [&] {
            renderer->fillRect({12, 22, 4, 4}, {0, 1, 0, 1});
        }));
        GLint restored;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &restored);
        EXPECT_EQ(restored, framebuffer);
        EXPECT_EQ(renderer->viewportSize(), viewport);
    }));
    check();
    EXPECT_THROW(renderer->renderToTexture(outer, {11, 21, 12, 12},
                                           [&] {
                                               renderer->renderToTexture(inner, {12, 22, 4, 4}, [] {
                                                   throw std::runtime_error("paint");
                                               });
                                           }),
                 std::runtime_error);
    check();
    EXPECT_THROW(renderer->captureFrame([] {
        throw std::runtime_error("capture");
    }),
                 std::runtime_error);
    check();
    glDisable(GL_SCISSOR_TEST);
    renderer->presentationSubmission = nullptr;
}

// A pixel transfer buffer left bound turns uploads and readbacks into buffer offsets.
TEST_F(RenderInternals, ReadbackUnbindsTransferBuffersAndKeepsForeignState)
{
    if (!renderer->glesVersion().starts_with("OpenGL ES 3"))
        GTEST_SKIP() << "ES3 transfer-buffer state requires an ES3 context";
    const uint8_t pixel[] = {255, 0, 0, 255};
    auto texture = renderer->createTexture({1, 1}, pixel);
    ASSERT_TRUE(texture);
    GLuint readFramebuffer = 0;
    glGenFramebuffers(1, &readFramebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           static_cast<GlTexture *>(texture.get())->name(), 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_READ_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    GLuint buffers[3];
    glGenBuffers(3, buffers);
    const GLenum targets[] = {GL_PIXEL_PACK_BUFFER, GL_PIXEL_UNPACK_BUFFER, GL_ARRAY_BUFFER};
    for (int i = 0; i < 3; ++i) {
        glBindBuffer(targets[i], buffers[i]);
        glBufferData(targets[i], 4096, nullptr, GL_STREAM_DRAW);
    }
    glVertexAttribIPointer(7, 2, GL_INT, 0, nullptr);
    glEnableVertexAttribArray(7);
    auto image = renderer->captureFrame([&] {
        renderer->clear({0, 1, 0, 1});
    });
    ASSERT_EQ(image.size(), base::Size(32, 32));
    EXPECT_EQ(image.pixel(16, 16), test::kGreen);
    GLint value = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &value);
    EXPECT_EQ(GLuint(value), readFramebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &value);
    EXPECT_EQ(value, 0);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &value);
    EXPECT_EQ(value, 0);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &value);
    EXPECT_EQ(value, 0);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &value);
    EXPECT_EQ(GLuint(value), buffers[2]);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glGetVertexAttribiv(7, GL_VERTEX_ATTRIB_ARRAY_INTEGER, &value);
    EXPECT_TRUE(value);
    glGetVertexAttribiv(7, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &value);
    EXPECT_TRUE(value);
    glDisableVertexAttribArray(7);
    glVertexAttribPointer(7, 4, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &readFramebuffer);
    glDeleteBuffers(3, buffers);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, IncompleteAndOversizedTargetsRestoreStateWithoutPainting)
{
    PresentationSubmission submission;
    renderer->presentationSubmission = &submission;
    glEnable(GL_SCISSOR_TEST);
    glScissor(1, 2, 3, 4);
    std::unique_ptr<Texture> texture = std::make_unique<GlTexture>(0, base::Size(8, 8));
    bool painted = false;
    EXPECT_FALSE(renderer->renderToTexture(texture, {0, 0, 8, 8}, [&] {
        painted = true;
    }));
    GLint limit = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    EXPECT_FALSE(renderer->renderToTexture(texture, {0, 0, limit + 1, 1}, [&] {
        painted = true;
    }));
    EXPECT_FALSE(painted);
    EXPECT_EQ(renderer->presentationSubmission, &submission);
    EXPECT_EQ(renderer->viewportSize(), base::Size(32, 32));
    GLint framebuffer = -1, scissor[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    EXPECT_EQ(framebuffer, 0);
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    for (int i = 0; i < 4; ++i)
        EXPECT_EQ(scissor[i], i + 1);
    EXPECT_TRUE(glIsEnabled(GL_SCISSOR_TEST));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    renderer->presentationSubmission = nullptr;
}

TEST_F(RenderInternals, TextureOutlivesRendererAndRetirementRestoresForeignContext)
{
    const uint8_t pixel[] = {255, 0, 0, 255};
    auto texture = renderer->createTexture({1, 1}, pixel);
    ASSERT_TRUE(texture);
    renderer->releaseTarget(target.get());
    target.reset();
    const EGLDisplay display = renderer->eglDisplay();
    const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const EGLContext foreign =
            eglCreateContext(display, renderer->eglConfig(), EGL_NO_CONTEXT, attributes);
    ASSERT_NE(foreign, EGL_NO_CONTEXT);
    ASSERT_TRUE(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, foreign));
    GLuint sentinel;
    glGenTextures(1, &sentinel);
    glBindTexture(GL_TEXTURE_2D, sentinel);
    renderer.reset();
    EXPECT_EQ(eglGetCurrentContext(), foreign);
    EXPECT_TRUE(glIsTexture(sentinel));
    glDeleteTextures(1, &sentinel);
    ASSERT_TRUE(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    ASSERT_TRUE(eglDestroyContext(display, foreign));
    texture.reset();
    EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);
}

TEST_F(RenderInternals, UploadsWorkAfterTheLastTargetRetires)
{
    renderer->releaseTarget(target.get());
    target.reset();
    ASSERT_TRUE(eglMakeCurrent(renderer->eglDisplay(), EGL_NO_SURFACE, EGL_NO_SURFACE,
                               EGL_NO_CONTEXT));
    const uint8_t red[] = {255, 0, 0, 255};
    auto texture = renderer->createTexture({1, 1}, red);
    ASSERT_TRUE(texture);
    const uint8_t green[] = {0, 255, 0, 255};
    EXPECT_TRUE(renderer->updateTexture(texture.get(), green, 4, PixelFormat::Rgba8888));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(ProgramInitialization, RetiredTextureCannotTerminateAReplacementDisplay)
{
    auto oldContext = EglContext::createSurfaceless();
    ASSERT_TRUE(oldContext);
    const uint8_t pixel[] = {255, 0, 0, 255};
    std::unique_ptr<Texture> oldTexture;
    {
        GlTextureUploader oldUploader(oldContext);
        oldTexture = oldUploader.create({1, 1}, pixel, 4, PixelFormat::Rgba8888);
    }
    ASSERT_TRUE(oldTexture);
    auto replacement = EglRendererTestAccess::create();
    ASSERT_TRUE(replacement);
    EXPECT_EQ(replacement->eglDisplay(), oldContext->display());
    const EGLContext current = eglGetCurrentContext();
    oldContext.reset();
    oldTexture.reset();
    EXPECT_EQ(eglGetCurrentContext(), current);
    EXPECT_FALSE(EglContext::createSurfaceless(1000));
    EXPECT_EQ(eglGetCurrentContext(), current);
    EXPECT_TRUE(GlProgram::create(vertex, fragment));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RenderInternals, AMarkTellsWhenTheGpuGotPastTheFrame)
{
    if (!renderer->marksDrawn())
        GTEST_SKIP() << "No GL_EXT_disjoint_timer_query";
    EXPECT_FALSE(renderer->drawnAt({}));
    const auto before = std::chrono::steady_clock::now();
    renderer->clear({0, 1, 0, 1});
    const auto mark = renderer->markDrawn();
    ASSERT_TRUE(mark.isValid());
    glFinish();
    const auto after = std::chrono::steady_clock::now();
    const auto drawn = renderer->drawnAt(mark);
    ASSERT_TRUE(drawn);
    // The two clocks are matched by reading both, which takes a little while.
    const auto slack = std::chrono::milliseconds(2);
    EXPECT_GE(*drawn, before - slack);
    EXPECT_LE(*drawn, after + slack);
    renderer->cancelFrame();
    EXPECT_FALSE(renderer->markDrawn().isValid());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(EglNativeFence, AcquirePreservesDescriptorsAndReleaseRequiresAFrame)
{
    const char *path = std::getenv("CUTEFISH_TEST_DRM_DEVICE");
    if (!path || !*path)
        GTEST_SKIP() << "Set CUTEFISH_TEST_DRM_DEVICE to test native EGL fences";
    cutefish::ScopedFd fd(open(path, O_RDWR | O_CLOEXEC));
    ASSERT_TRUE(fd.isValid());
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> device(gbm_create_device(fd.get()),
                                                                      gbm_device_destroy);
    ASSERT_TRUE(device);
    auto renderer = EglRenderer::create(device.get(), DRM_FORMAT_XRGB8888);
    ASSERT_TRUE(renderer);
    const auto extensions =
            base::strings::split(eglQueryString(renderer->eglDisplay(), EGL_EXTENSIONS), ' ');
    if (std::find(extensions.begin(), extensions.end(), "EGL_ANDROID_native_fence_sync")
        == extensions.end())
        GTEST_SKIP() << "EGL native fences are unavailable";
    std::unique_ptr<gbm_surface, decltype(&gbm_surface_destroy)> surface(
            gbm_surface_create(device.get(), 32, 32, DRM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING),
            gbm_surface_destroy);
    ASSERT_TRUE(surface);
    auto target = renderer->createTarget(surface.get(), {32, 32});
    ASSERT_TRUE(target);
    TargetRetirement retire {renderer.get(), target.get()};
    EXPECT_FALSE(renderer->createReleaseFence().isValid());
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->clear({0, 1, 0, 1});
    auto fence = renderer->createReleaseFence();
    ASSERT_TRUE(fence.isValid());
    auto duplicate = fence.duplicate();
    ASSERT_TRUE(duplicate.isValid());
    EXPECT_NE(duplicate.get(), fence.get());
    renderer->waitFence(fence);
    EXPECT_GE(fcntl(fence.get(), F_GETFD), 0);
    EXPECT_TRUE(duplicate.wait(500));
    renderer->cancelFrame();
    EXPECT_FALSE(renderer->createReleaseFence().isValid());
    renderer->waitFence(fence);
    EXPECT_GE(fcntl(fence.get(), F_GETFD), 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace

TEST(EglExtensions, WholeNamesOnlyAsTheSplitListWould)
{
    auto context = EglContext::createSurfaceless();
    ASSERT_TRUE(context);
    ASSERT_TRUE(context->makeCurrent());
    const std::vector<std::string> names =
            base::strings::split(reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS)), ' ');
    ASSERT_GT(names.size(), 5u);
    for (const std::string &name : names) {
        if (name.empty())
            continue;
        EXPECT_TRUE(context->supportsGl(name.c_str())) << name;
        const std::string prefix = name.substr(0, name.size() - 1);
        EXPECT_EQ(std::find(names.begin(), names.end(), prefix) != names.end(),
                  context->supportsGl(prefix.c_str()))
                << prefix;
    }
    EXPECT_FALSE(context->supportsGl(""));
    EXPECT_FALSE(context->supportsGl("GL_CUTEFISH_not_an_extension"));
}

TEST(GlassPixels, NotificationOnUniformBackdropHasNoBlackPixels)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(420, 130);
    const EGLint attributes[] = {EGL_WIDTH, 420, EGL_HEIGHT, 130, EGL_NONE};
    auto surface = eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<EglRenderTarget>(renderer->eglDisplay(), surface, nullptr, size);
    TargetRetirement retire {renderer.get(), target.get()};
    renderer->setOutputContext({"test", base::Rect(size), size, 1, 0, 1});
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 6;
    glass.displacement = 20;
    glass.chroma = 0.03;
    glass.saturation = 1.2;
    glass.tintRed = glass.tintGreen = 0.17;
    glass.tintBlue = 0.19;
    glass.tintAlpha = 0.6;
    auto image = renderer->captureFrame([&] {
        renderer->clear({0.5, 0.5, 0.5, 1});
        renderer->drawBackgroundBlur({20, 20, 380, 82}, 22, base::Rect(size), glass, {});
    });
    if (const char *path = std::getenv("CUTEFISH_GLASS_TEST_IMAGE"))
        image.savePng(path);
    int black = 0;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
            if ((image.pixel(x, y) & 0x00ffffff) == 0)
                ++black;
    EXPECT_EQ(black, 0);
}

TEST(CrossFadePixels, TranslucentWindowKeepsItsOpacityAcrossBlendAndExteriorClip)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    const base::Size size(160, 120);
    const EGLint attributes[] = {EGL_WIDTH, 160, EGL_HEIGHT, 120, EGL_NONE};
    auto surface = eglCreatePbufferSurface(renderer->eglDisplay(), renderer->eglConfig(), attributes);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto target = std::make_unique<EglRenderTarget>(renderer->eglDisplay(), surface, nullptr, size);
    TargetRetirement retire {renderer.get(), target.get()};
    renderer->setOutputContext({"test", base::Rect(size), size, 1, 0, 1});
    ASSERT_TRUE(renderer->beginFrame(target.get()));

    const base::Rect body(30, 20, 100, 80);
    const base::Rect coverage(0, 0, 160, 120);
    std::unique_ptr<Texture> oldTex;
    std::unique_ptr<Texture> newTex;
    ASSERT_TRUE(renderer->renderToTexture(oldTex, coverage, [&] {
        renderer->clear({0, 0, 0, 0});
        renderer->pushExcludedRoundedClip({base::RectF(body), 0});
        renderer->fillRect(coverage, {0, 0, 0, 0.25f});
        renderer->popRoundedClip();
        renderer->fillRect(body, {0, 0, 0, 0.5f});
    }));
    ASSERT_TRUE(renderer->renderToTexture(newTex, coverage, [&] {
        renderer->clear({0, 0, 0, 0});
        renderer->fillRect(body, {0, 0, 0, 0.5f});
    }));

    // Over a white backdrop, 50% black is ~128; double-compositing would darken it to ~64.
    for (float blend : {0.0f, 0.5f, 1.0f}) {
        auto image = renderer->captureFrame([&] {
            renderer->clear({1, 1, 1, 1});
            renderer->pushExcludedRoundedClip({base::RectF(body), 0});
            renderer->drawTextureF(oldTex.get(), base::RectF(coverage), 1.0f);
            renderer->popRoundedClip();
            renderer->pushRoundedClip({base::RectF(body), 0});
            renderer->drawCrossFade(oldTex.get(), base::RectF(coverage), newTex.get(),
                                    base::RectF(coverage), blend, 1.0f);
            renderer->popRoundedClip();
        });
        const uint32_t inside = image.pixel(80, 60);
        const int insideR = (inside >> 16) & 0xff;
        EXPECT_NEAR(insideR, 128, 4) << "blend=" << blend;
        const uint32_t outside = image.pixel(10, 10);
        const int outsideR = (outside >> 16) & 0xff;
        EXPECT_NEAR(outsideR, 191, 4) << "blend=" << blend;
    }
}
