// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <GLES3/gl3.h>
#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include "egl_test_util.h"
#include "pixel_test_util.h"

using namespace cutefish;
using namespace cutefish::render;

namespace {

class TextureGrid : public testing::Test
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

TEST_F(TextureGrid, AnUndeformedTextureGridDrawsLikeTheRectangle)
{
    std::vector<uint8_t> pixels(16 * 8 * 4);
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 16; ++x) {
            uint8_t *p = &pixels[(y * 16 + x) * 4];
            p[0] = x < 8 ? 255 : 0;
            p[2] = x < 8 ? 0 : 255;
            p[1] = y < 4 ? 0 : 255;
            p[3] = 255;
        }
    }
    auto texture = renderer->createTexture({16, 8}, pixels.data(), 16 * 4, PixelFormat::Rgba8888);
    ASSERT_TRUE(texture);
    std::vector<base::PointF> grid;
    for (int row = 0; row <= 2; ++row) {
        for (int column = 0; column <= 4; ++column)
            grid.emplace_back(column * 4.0, row * 4.0);
    }
    const auto rect = renderer->renderToImage({16, 8}, [&] {
        renderer->drawTextureF(texture.get(), base::RectF(0, 0, 16, 8), 1);
    });
    const auto meshed = renderer->renderToImage({16, 8}, [&] {
        renderer->drawTextureGrid(texture.get(), grid, 4, 2, 1);
    });
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 16; ++x)
            EXPECT_EQ(meshed.pixel(x, y), rect.pixel(x, y)) << x << "," << y;
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(TextureGrid, ADeformedTextureGridLeavesWhatItNarrowsAwayEmpty)
{
    // Left half red, right half blue.
    std::vector<uint8_t> pixels(32 * 4 * 4);
    for (int i = 0; i < 32 * 4; ++i) {
        uint8_t *p = &pixels[i * 4];
        const bool left = i % 32 < 16;
        p[0] = left ? 255 : 0;
        p[2] = left ? 0 : 255;
        p[3] = 255;
    }
    auto texture = renderer->createTexture({32, 4}, pixels.data(), 32 * 4, PixelFormat::Rgba8888);
    ASSERT_TRUE(texture);
    // A funnel: 32 wide at the top, 8 wide (centred) at the bottom.
    const std::vector<base::PointF> grid = {{0, 0}, {16, 0}, {32, 0}, {12, 32}, {16, 32}, {20, 32}};
    const auto image = renderer->renderToImage({32, 32}, [&] {
        renderer->drawTextureGrid(texture.get(), grid, 2, 1, 1);
    });
    ASSERT_EQ(image.size(), base::Size(32, 32));
    EXPECT_EQ(image.pixel(4, 2), test::kRed);
    EXPECT_EQ(image.pixel(27, 2), test::kBlue);
    // Outside the funnel near its narrow end.
    EXPECT_NE(image.pixel(2, 30), test::kRed);
    EXPECT_NE(image.pixel(29, 30), test::kBlue);
    EXPECT_EQ(image.pixel(14, 30), test::kRed);
    EXPECT_EQ(image.pixel(18, 30), test::kBlue);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace
