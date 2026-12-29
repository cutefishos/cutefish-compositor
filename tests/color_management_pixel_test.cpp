// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "core/color_description.h"
#include "egl_test_util.h"
#include "render/egl_renderer.h"
#include "render/scanout.h"
#include "scene/overlay_candidate.h"
#include "scene/surface_node.h"

using namespace cutefish;

namespace {

class DummyScanoutBuffer : public render::ScanoutBuffer
{
public:
    explicit DummyScanoutBuffer(const base::Size &size)
    {
        m_attrs.size = size;
    }

    const render::DmaBufAttributes &scanoutAttributes() const override { return m_attrs; }

private:
    render::DmaBufAttributes m_attrs;
};

class ColorManagementPixelTest : public testing::Test
{
protected:
    static constexpr int width = 32;
    static constexpr int height = 32;
    std::unique_ptr<render::EglRenderer> renderer;
    std::unique_ptr<render::EglRenderTarget> target;

    void SetUp() override
    {
        renderer = render::EglRendererTestAccess::create(8);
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

    std::unique_ptr<render::Texture> solidTexture(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        std::vector<uint8_t> data(width * height * 4);
        for (size_t i = 0; i < data.size(); i += 4) {
            data[i + 0] = r;
            data[i + 1] = g;
            data[i + 2] = b;
            data[i + 3] = a;
        }
        return renderer->createTexture({width, height}, data.data(), width * 4,
                                       render::PixelFormat::Rgba8888);
    }

    std::array<int, 4> centerPixel()
    {
        std::vector<uint8_t> result(width * height * 4);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, result.data());
        EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
        const size_t idx = ((height / 2) * width + (width / 2)) * 4;
        return {result[idx], result[idx + 1], result[idx + 2], result[idx + 3]};
    }

    render::OutputRenderContext contextWith(const core::ColorDescription &color)
    {
        render::OutputRenderContext ctx;
        ctx.outputId = "panel";
        ctx.logicalViewport = {0, 0, width, height};
        ctx.nativeTargetSize = {width, height};
        ctx.scale = 1.0;
        ctx.colorDescription = color;
        return ctx;
    }
};

TEST_F(ColorManagementPixelTest, SrgbRedConvertsToDisplayP3InShader)
{
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    renderer->clear({0, 0, 0, 1});
    auto tex = solidTexture(255, 0, 0, 255);
    ASSERT_TRUE(tex);
    renderer->drawTexture(tex.get(), {0, 0, width, height}, 1.0f);

    const auto px = centerPixel();
    // sRGB (1, 0, 0) -> Display P3 (0.9175, 0.2003, 0.1386) -> (234, 51, 35).
    EXPECT_NEAR(px[0], 234, 2);
    EXPECT_NEAR(px[1], 51, 2);
    EXPECT_NEAR(px[2], 35, 2);
    EXPECT_EQ(px[3], 255);
}

TEST_F(ColorManagementPixelTest, DisplayP3RedOnDisplayP3OutputIsIdentity)
{
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    renderer->clear({0, 0, 0, 1});
    auto tex = solidTexture(255, 0, 0, 255);
    ASSERT_TRUE(tex);
    tex->colorDescription = core::ColorDescription::displayP3();
    renderer->drawTexture(tex.get(), {0, 0, width, height}, 1.0f);

    const auto px = centerPixel();
    EXPECT_EQ(px[0], 255);
    EXPECT_EQ(px[1], 0);
    EXPECT_EQ(px[2], 0);
    EXPECT_EQ(px[3], 255);
}

TEST_F(ColorManagementPixelTest, PremultipliedSemiTransparentSrgbConvertsCorrectly)
{
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    renderer->clear({0, 0, 0, 1});
    // Straight red (1, 0, 0) with alpha 0.5 -> premultiplied (128, 0, 0, 128).
    auto tex = solidTexture(128, 0, 0, 128);
    ASSERT_TRUE(tex);
    renderer->drawTexture(tex.get(), {0, 0, width, height}, 1.0f);

    const auto px = centerPixel();
    // Converted straight (234, 51, 35) * 0.5 over black -> ~(117, 26, 18).
    EXPECT_NEAR(px[0], 117, 3);
    EXPECT_NEAR(px[1], 26, 3);
    EXPECT_NEAR(px[2], 18, 3);
    EXPECT_EQ(px[3], 255);
}

TEST_F(ColorManagementPixelTest, FillRectConvertsSrgbToDisplayP3)
{
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    renderer->clear({0, 0, 0, 1});
    renderer->fillRect({0, 0, width, height}, {1, 0, 0, 1});

    const auto px = centerPixel();
    EXPECT_NEAR(px[0], 234, 2);
    EXPECT_NEAR(px[1], 51, 2);
    EXPECT_NEAR(px[2], 35, 2);
}

TEST_F(ColorManagementPixelTest, OffscreenRenderToTextureDoesNotDoubleConvert)
{
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    renderer->clear({0, 0, 0, 1});
    std::unique_ptr<render::Texture> snapshot;
    ASSERT_TRUE(renderer->renderToTexture(snapshot, {0, 0, width, height}, [&] {
        renderer->fillRect({0, 0, width, height}, {1, 0, 0, 1});
    }));
    renderer->drawTexture(snapshot.get(), {0, 0, width, height}, 1.0f);

    const auto px = centerPixel();
    // Must stay (234, 51, 35), NOT double-converted to ~(215, 68, 49).
    EXPECT_NEAR(px[0], 234, 2);
    EXPECT_NEAR(px[1], 51, 2);
    EXPECT_NEAR(px[2], 35, 2);
}

TEST_F(ColorManagementPixelTest, DirectScanoutGatesMismatchedColorDescriptions)
{
    scene::Node root;
    auto surface = std::make_unique<scene::SurfaceNode>("client");
    surface->setGeometry({0, 0, width, height});
    surface->setOpaque(true);
    surface->setTexture(solidTexture(255, 0, 0, 255));
    surface->setScanoutBuffer(std::make_shared<DummyScanoutBuffer>(base::Size(width, height)));
    scene::SurfaceNode *surfacePtr = surface.get();
    root.addChild(std::move(surface));

    // sRGB surface on sRGB output: direct scanout allowed.
    EXPECT_TRUE(scene::proposeOverlays(root, {width, height}, 0, 1.0,
                                       core::ColorDescription::srgb())
                        .hasDirectScanout());

    // sRGB surface on Display P3 output: must composite through shader.
    EXPECT_FALSE(scene::proposeOverlays(root, {width, height}, 0, 1.0,
                                        core::ColorDescription::displayP3())
                         .hasDirectScanout());

    // Display P3 surface on Display P3 output: direct scanout allowed again.
    surfacePtr->setColorDescription(core::ColorDescription::displayP3());
    EXPECT_TRUE(scene::proposeOverlays(root, {width, height}, 0, 1.0,
                                       core::ColorDescription::displayP3())
                        .hasDirectScanout());
}

TEST_F(ColorManagementPixelTest, CaptureImageHonoursItsContextWhateverTheOutputGamut)
{
    // ext-image-copy-capture-v1 buffers carry no color space and clients read
    // them as sRGB, so ImageCaptureManager renders output captures with an sRGB
    // context (see image_capture_test). This pins the renderer side of that
    // contract: captureImage must use the context it is given, never the
    // output context, or a wide-gamut panel silently leaks P3 into captures.
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    renderer->clear({0, 0, 0, 1});
    auto tex = solidTexture(255, 0, 0, 255);
    ASSERT_TRUE(tex);
    renderer->drawTexture(tex.get(), {0, 0, width, height}, 1.0f);

    // The display frame keeps the P3 encoding.
    const auto display = centerPixel();
    EXPECT_NEAR(display[0], 234, 2);
    EXPECT_NEAR(display[1], 51, 2);
    EXPECT_NEAR(display[2], 35, 2);

    // The capture is rendered again for the sRGB context the session builds.
    const auto image = renderer->captureImage(contextWith(core::ColorDescription::srgb()),
                                              {width, height}, [&] {
                                                  renderer->clear({0, 0, 0, 1});
                                                  renderer->drawTexture(tex.get(),
                                                                        {0, 0, width, height},
                                                                        1.0f);
                                              });
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(image.pixel(width / 2, height / 2), 0xffff0000u);

    // Rendering the same scene for the output gamut is what a capture must not
    // do: the client would receive (234, 51, 35) and read it as sRGB.
    const auto washed = renderer->captureImage(contextWith(core::ColorDescription::displayP3()),
                                               {width, height}, [&] {
                                                   renderer->clear({0, 0, 0, 1});
                                                   renderer->drawTexture(tex.get(),
                                                                         {0, 0, width, height},
                                                                         1.0f);
                                               });
    ASSERT_FALSE(washed.isNull());
    const uint32_t washedPixel = washed.pixel(width / 2, height / 2);
    EXPECT_EQ((washedPixel >> 16) & 0xff, 234u);
    EXPECT_EQ((washedPixel >> 8) & 0xff, 51u);
    EXPECT_EQ(washedPixel & 0xff, 35u);
}

TEST_F(ColorManagementPixelTest, RenderToImageUsesSrgbEvenOnWideGamutOutput)
{
    renderer->setOutputContext(contextWith(core::ColorDescription::displayP3()));
    auto tex = solidTexture(255, 0, 0, 255);
    ASSERT_TRUE(tex);
    const auto image = renderer->renderToImage({width, height}, [&] {
        renderer->clear({0, 0, 0, 1});
        renderer->drawTexture(tex.get(), {0, 0, width, height}, 1.0f);
    });
    ASSERT_FALSE(image.isNull());
    // Must stay sRGB red (255, 0, 0), not wide-gamut P3 (234, 51, 35).
    EXPECT_EQ(image.pixel(width / 2, height / 2), 0xffff0000u);
}

} // namespace
