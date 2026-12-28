// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <array>
#include <limits>
#include <EGL/egl.h>
#include <gtest/gtest.h>
#include "render/gl_damage_clip.h"

using namespace cutefish;

namespace {
class Surface
{
public:
    bool initialize()
    {
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr))
            return false;
        if (!eglBindAPI(EGL_OPENGL_ES_API))
            return false;
        EGLConfig config;
        EGLint count = 0;
        const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                EGL_NONE};
        if (!eglChooseConfig(display, attrs, &config, 1, &count) || count != 1)
            return false;
        const EGLint dimensions[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
        surface = eglCreatePbufferSurface(display, config, dimensions);
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
        return surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT
                && eglMakeCurrent(display, surface, surface, context);
    }

    ~Surface()
    {
        if (display != EGL_NO_DISPLAY) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (context != EGL_NO_CONTEXT)
                eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE)
                eglDestroySurface(display, surface);
            eglTerminate(display);
        }
    }

private:
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
};

GLuint shader(GLenum kind, const char *source)
{
    const auto id = glCreateShader(kind);
    glShaderSource(id, 1, &source, nullptr);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(id);
        return 0;
    }
    return id;
}
} // namespace

TEST(OutputDamageClip, ClearAndBlendedPrimitiveRespectEveryPhysicalPixel)
{
    Surface target;
    ASSERT_TRUE(target.initialize());
    glViewport(0, 0, 32, 32);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    // Input rectangles overlap; Region normalizes them so translucent
    // primitives do not blend twice at a shared pixel. The large gap remains.
    const base::Region region {base::Rect(2, 3, 5, 5), base::Rect(5, 5, 5, 5),
                               base::Rect(24, 25, 3, 4)};
    const auto bounds = region.boundingRect();
    glEnable(GL_SCISSOR_TEST);
    glScissor(bounds.x(), 32 - bounds.bottom(), bounds.width(), bounds.height());
    glClearColor(0, 0, 0, 1);
    render::paintDamageRects(region, 32, [] { glClear(GL_COLOR_BUFFER_BIT); });

    const auto vertex = shader(GL_VERTEX_SHADER,
                               "attribute vec2 p; void main() { gl_Position = vec4(p,0.,1.); }");
    const auto fragment = shader(GL_FRAGMENT_SHADER,
                                 "precision mediump float; void main() { gl_FragColor = vec4(0.,0.,0.5,0.5); }");
    ASSERT_NE(vertex, 0u);
    ASSERT_NE(fragment, 0u);
    const auto program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 0, "p");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);
    constexpr float vertices[] {-1, -1, 1, -1, -1, 1, 1, 1};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    render::paintDamageRects(region, 32, [] { glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); });
    glDisable(GL_BLEND);

    std::array<uint8_t, 32 * 32 * 4> bytes;
    glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            const auto *pixel = bytes.data() + ((31 - y) * 32 + x) * 4;
            if (region.contains(base::Point(x, y))) {
                EXPECT_EQ(pixel[0], 0u);
                EXPECT_EQ(pixel[1], 0u);
                EXPECT_NEAR(pixel[2], 128, 1) << "at " << x << "," << y;
            } else {
                EXPECT_EQ(pixel[0], 255u);
                EXPECT_EQ(pixel[1], 0u);
                EXPECT_EQ(pixel[2], 0u) << "at " << x << "," << y;
            }
            EXPECT_EQ(pixel[3], 255u);
        }
    GLint scissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    EXPECT_EQ(scissor[0], bounds.x());
    EXPECT_EQ(scissor[1], 32 - bounds.bottom());
    EXPECT_EQ(scissor[2], bounds.width());
    EXPECT_EQ(scissor[3], bounds.height());
    glDeleteProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
}

TEST(OutputDamageClip, EffectLocalScissorIsNotWidenedToOutputDamage)
{
    Surface target;
    ASSERT_TRUE(target.initialize());
    glViewport(0, 0, 32, 32);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    const base::Region region {base::Rect(2, 3, 5, 5), base::Rect(14, 11, 5, 5),
                               base::Rect(24, 25, 3, 4)};
    const base::Rect effectClip(4, 4, 20, 20);
    glEnable(GL_SCISSOR_TEST);
    glScissor(effectClip.x(), 32 - effectClip.bottom(), effectClip.width(), effectClip.height());
    glClearColor(0, 0, 1, 1);
    render::paintDamageRectsWithinScissor(region, 32, [] { glClear(GL_COLOR_BUFFER_BIT); });

    std::array<uint8_t, 32 * 32 * 4> bytes;
    glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            const auto *pixel = bytes.data() + ((31 - y) * 32 + x) * 4;
            const bool repainted = region.contains(base::Point(x, y)) && effectClip.contains(x, y);
            EXPECT_EQ(pixel[0], repainted ? 0u : 255u);
            EXPECT_EQ(pixel[2], repainted ? 255u : 0u);
        }
    GLint scissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    EXPECT_EQ(scissor[0], effectClip.x());
    EXPECT_EQ(scissor[1], 32 - effectClip.bottom());
    EXPECT_EQ(scissor[2], effectClip.width());
    EXPECT_EQ(scissor[3], effectClip.height());
}

TEST(OutputDamageClip, SmallPrimitiveSkipsUnrelatedScissorsWithoutChangingPixels)
{
    Surface target;
    ASSERT_TRUE(target.initialize());

    const base::Rect viewport(3, 4, 26, 20);
    glViewport(viewport.x(), 32 - viewport.bottom(), viewport.width(), viewport.height());
    const base::Region damage {base::Rect(4, 5, 7, 7), base::Rect(20, 13, 5, 4),
                               base::Rect(25, 23, 4, 4)};
    const auto bounds = damage.boundingRect();
    const auto vertex = shader(GL_VERTEX_SHADER,
                               "attribute vec2 p; void main() { gl_Position = vec4(p,0.,1.); }");
    const auto fragment = shader(GL_FRAGMENT_SHADER,
                                 "precision mediump float; void main() { gl_FragColor = vec4(0.,0.,0.5,0.5); }");
    ASSERT_NE(vertex, 0u);
    ASSERT_NE(fragment, 0u);
    const auto program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 0, "p");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);
    glEnableVertexAttribArray(0);

    // Already transformed, fractional positions in an offset viewport.
    // Both a rotated primitive and a primitive entirely in the damage gap.
    const float diamond[] {-0.67f, 0.88f, -0.45f, 0.65f,
                           -0.91f, 0.65f, -0.67f, 0.39f};
    const float gap[] {-0.1f, -0.5f, 0.1f, -0.5f, -0.1f, -0.7f, 0.1f, -0.7f};
    const auto paint = [&](std::array<uint8_t, 32 * 32 * 4> &bytes, bool prune) {
        glDisable(GL_SCISSOR_TEST);
        glClearColor(1, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(bounds.x(), 32 - bounds.bottom(), bounds.width(), bounds.height());
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        int draws = 0;
        for (const auto vertices : {std::span<const float>(diamond), std::span<const float>(gap)}) {
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
            render::paintDamageRects(damage, 32, [&] {
                ++draws;
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }, prune ? render::primitiveBounds(vertices, viewport) : std::nullopt);
        }
        glDisable(GL_BLEND);
        glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
        return draws;
    };
    std::array<uint8_t, 32 * 32 * 4> reference, pruned;
    EXPECT_EQ(paint(reference, false), 6);
    EXPECT_EQ(paint(pruned, true), 1);
    EXPECT_EQ(pruned, reference);
    // The surviving draw really covered a pixel.
    EXPECT_NEAR(pruned[((31 - 7) * 32 + 7) * 4 + 2], 128, 1);
    GLint scissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    EXPECT_EQ(scissor[0], bounds.x());
    EXPECT_EQ(scissor[1], 32 - bounds.bottom());
    EXPECT_EQ(scissor[2], bounds.width());
    EXPECT_EQ(scissor[3], bounds.height());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
}

TEST(OutputDamageClip, UnknownPrimitiveBoundsKeepAllScissors)
{
    Surface target;
    ASSERT_TRUE(target.initialize());
    const base::Rect viewport(0, 0, 32, 32);
    const base::Region damage {base::Rect(3, 3, 5, 5), base::Rect(20, 21, 3, 4)};
    const float invalid[] {0, 0, std::numeric_limits<float>::quiet_NaN(), 1};
    EXPECT_FALSE(render::primitiveBounds(invalid, viewport));
    EXPECT_FALSE(render::primitiveBounds({}, viewport));
    int draws = 0;
    render::paintDamageRects(damage, 32, [&] { ++draws; },
                             render::primitiveBounds(invalid, viewport));
    EXPECT_EQ(draws, 2);
}
