// Copyright 2026 The Cutefish Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <GLES3/gl3.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <vector>

#include "egl_test_util.h"

using namespace cutefish;
using namespace cutefish::render;

namespace {
bool failMap = false;
int mapCalls = 0;
} // namespace

// This executable wraps only the map entry point to exercise failure handling
// without adding a production test hook or changing the renderer's GL state.
extern "C" void *__real_glMapBufferRange(GLenum, GLintptr, GLsizeiptr, GLbitfield);
extern "C" void *__wrap_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length,
                                         GLbitfield access)
{
    ++mapCalls;
    if (failMap)
        return nullptr;
    return __real_glMapBufferRange(target, offset, length, access);
}

class CaptureReadback : public testing::Test
{
protected:
    std::unique_ptr<EglRenderer> renderer;
    std::unique_ptr<EglRenderTarget> target;

    void SetUp() override
    {
        renderer = EglRendererTestAccess::create();
        ASSERT_TRUE(renderer);
        if (!renderer->glesVersion().starts_with("OpenGL ES 3"))
            GTEST_SKIP() << "Deferred PBO readback requires GLES 3";
        target =
            EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), {32, 32});
        ASSERT_TRUE(target);
        renderer->setOutputContext({"test", {0, 0, 32, 32}, {32, 32}, 1});
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        mapCalls = 0;
        failMap = false;
    }

    void TearDown() override
    {
        failMap = false;
        if (renderer && target)
            renderer->releaseTarget(target.get());
        target.reset();
        renderer.reset();
    }
};

TEST_F(CaptureReadback, OddSizesPaddedInputAlphaScaleRotationAndLetterboxMatchSynchronousCapture)
{
    const base::Size sizes[] = {{1, 1}, {1, 7}, {7, 1}, {2, 2}, {3, 5}, {31, 17},
                                {32, 18}, {127, 65}, {640, 360}, {641, 359}};
    for (const base::Size &size : sizes) {
        SCOPED_TRACE(::testing::Message() << size.width() << "x" << size.height());
        const int stride = size.width() * 4 + 13;
        std::vector<uint8_t> pixels(size_t(stride) * size.height(), 0xcd);
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 0; x < size.width(); ++x) {
                auto *p = pixels.data() + y * stride + x * 4;
                const int a = (x * 37 + y * 61) % 256;
                p[0] = uint8_t(std::min(a, (x * 13 + y * 7) % 256));
                p[1] = uint8_t(std::min(a, (x * 5 + y * 29) % 256));
                p[2] = uint8_t(std::min(a, (x * 23 + y * 17) % 256));
                p[3] = uint8_t(a);
            }
        }
        auto texture = renderer->createTexture(size, pixels.data(), stride, PixelFormat::Rgba8888);
        ASSERT_TRUE(texture);
        for (double scale : {1.0, 1.25, 1.5}) {
            for (uint32_t transform = 0; transform < 4; ++transform) {
                for (bool inset : {false, true}) {
                    SCOPED_TRACE(::testing::Message() << "scale=" << scale << " transform="
                                                      << transform << " inset=" << inset);
                    base::Size native(int(std::ceil(size.width() * scale)),
                                      int(std::ceil(size.height() * scale)));
                    if (transform % 2)
                        native = native.transposed();
                    const base::Rect content(inset ? base::Point(3, 5) : base::Point(), native);
                    base::Size total = native + (inset ? base::Size(7, 11) : base::Size());
                    OutputRenderContext context {
                        "capture", base::Rect({-11, 9}, size), total, scale, transform, 0, content};
                    const auto paint = [&] {
                        renderer->drawTexture(texture.get(), context.logicalViewport, 1);
                    };
                    const auto reference = renderer->captureImage(context, total, paint);
                    ASSERT_FALSE(reference.isNull());
                    auto pending = renderer->captureImageLater(context, total, paint);
                    ASSERT_TRUE(pending);
                    auto actual = pending->take();
                    EXPECT_EQ(actual, reference);
                    EXPECT_EQ(actual.format(), ui::Bitmap::Format::Argb32Premultiplied);
                    EXPECT_EQ(pending->take(), reference);
                }
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(CaptureReadback, DeferredCapturesKeepIndependentPixelsAndSharedResultsDetach)
{
    std::vector<std::shared_ptr<PendingImage>> pending;
    std::vector<ui::Bitmap> expected;
    for (int n = 0; n < 8; ++n) {
        const auto paint = [&] { renderer->clear({n / 8.f, .25f, .125f, 1}); };
        expected.push_back(renderer->captureFrame(paint));
        pending.push_back(renderer->captureFrameLater(paint));
        ASSERT_TRUE(pending.back());
    }
    // Cancel an unconsumed capture while the others remain pending.
    pending[3].reset();
    for (int n = 7; n >= 0; --n) {
        if (pending[n]) {
            const int before = mapCalls;
            auto copy = pending[n]->take();
            EXPECT_EQ(copy, expected[n]);
            EXPECT_EQ(mapCalls, before + 1);
            copy.fill(0);
            EXPECT_EQ(pending[n]->take(), expected[n]);
            EXPECT_EQ(mapCalls, before + 1);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(CaptureReadback, TakeRestoresPackBufferAndMapFailureStaysEmptyWithoutRetry)
{
    auto pending = renderer->captureFrameLater([&] { renderer->clear({.5f, .25f, .125f, 1}); });
    ASSERT_TRUE(pending);
    GLuint sentinel = 0;
    glGenBuffers(1, &sentinel);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, sentinel);
    glBufferData(GL_PIXEL_PACK_BUFFER, 16, nullptr, GL_STREAM_READ);
    GLint value = 0;
    auto actual = pending->take();
    ASSERT_FALSE(actual.isNull());
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &value);
    EXPECT_EQ(GLuint(value), sentinel);
    auto failed = renderer->captureFrameLater([&] { renderer->clear({0, 0, 1, 1}); });
    ASSERT_TRUE(failed);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, sentinel);
    failMap = true;
    const int before = mapCalls;
    EXPECT_TRUE(failed->take().isNull());
    EXPECT_EQ(mapCalls, before + 1);
    failMap = false;
    EXPECT_TRUE(failed->take().isNull());
    EXPECT_EQ(mapCalls, before + 1);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &value);
    EXPECT_EQ(GLuint(value), sentinel);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glDeleteBuffers(1, &sentinel);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(CaptureReadback, PendingOutlivesRendererAndRestoresForeignContext)
{
    const auto paint = [&] { renderer->clear({1, .5f, .25f, 1}); };
    const auto expected = renderer->captureFrame(paint);
    auto pending = renderer->captureFrameLater(paint);
    ASSERT_TRUE(pending);
    const EGLDisplay display = renderer->eglDisplay();
    const EGLConfig config = renderer->eglConfig();
    renderer->releaseTarget(target.get());
    target.reset();
    const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLContext foreign = eglCreateContext(display, config, EGL_NO_CONTEXT, attrs);
    ASSERT_NE(foreign, EGL_NO_CONTEXT);
    ASSERT_TRUE(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, foreign));
    renderer.reset();
    EXPECT_EQ(pending->take(), expected);
    EXPECT_EQ(eglGetCurrentContext(), foreign);
    // Keep the owning EGL display alive while the foreign context is destroyed.
    ASSERT_TRUE(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    ASSERT_TRUE(eglDestroyContext(display, foreign));
    pending.reset();
    EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);
}

TEST_F(CaptureReadback, EmptyAndOversizedCaptureDoNotPaint)
{
    int paints = 0;
    const auto context = renderer->outputContext();
    GLint limit = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    EXPECT_FALSE(renderer->captureImageLater(context, {0, 1}, [&] { ++paints; }));
    EXPECT_FALSE(renderer->captureImageLater(context, {limit + 1, 1}, [&] { ++paints; }));
    EXPECT_EQ(paints, 0);
    EXPECT_EQ(mapCalls, 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
