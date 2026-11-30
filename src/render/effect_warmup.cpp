// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/effect_warmup.h"

#include <memory>
#include <vector>

#include "render/renderer.h"

namespace cutefish::render {

namespace {

constexpr int kSide = 64;

} // namespace

void warmUpEffects(Renderer &renderer)
{
    const base::Size size(kSide, kSide);
    const base::Rect bounds(base::Point(), size);
    std::vector<uint8_t> pixels(size_t(kSide) * kSide * 4, 0x80);
    std::unique_ptr<Texture> texture =
            renderer.createTexture(size, pixels.data(), kSide * 4, PixelFormat::Rgba8888);
    if (!texture)
        return;

    // Plain draws, a rounded clip as every window body has, and the blur in
    // both materials: the shell's glass and an app's plain blur.
    renderer.renderToImage(size, [&] {
        renderer.clear(Color {0.5f, 0.5f, 0.5f, 1});
        renderer.fillRect(bounds, Color {1, 1, 1, 0.5f});
        renderer.drawTexture(texture.get(), bounds, 0.5f);
        renderer.pushRoundedClip(RoundedShape {base::RectF(bounds)});
        renderer.drawTextureF(texture.get(), base::RectF(bounds), 0.5f);
        renderer.popRoundedClip();
        // The blur and the glass are not drawn at all over an opaque backdrop,
        // and the glass is a plain blur when it is disabled: nothing to build.
        if (!opaqueBackdrop()) {
            renderer.drawBackgroundBlur(bounds, 8, bounds);
            if (!glassDisabled()) {
                GlassParams glass;
                glass.enabled = true;
                renderer.drawBackgroundBlur(bounds, 8, bounds, glass);
            }
        }
    });

    // A window snapshot the way an animation draws one: a texture rendered
    // offscreen, then scaled far below its size through mipmaps.
    std::unique_ptr<Texture> snapshot;
    if (renderer.renderToTexture(snapshot, bounds, [&] {
            renderer.fillRect(bounds, Color {1, 1, 1, 1});
        })) {
        renderer.enableTrilinearFiltering(snapshot.get());
        renderer.renderToImage(base::Size(kSide / 4, kSide / 4), [&] {
            renderer.drawTextureF(snapshot.get(), base::RectF(0, 0, kSide / 4, kSide / 4), 1);
        });
    }

    // The shadow of a window, as a surface's decoration casts it.
    renderer.renderShadow(size, {ShadowLobe {4, base::Point(0, 2), 0.3f}}, [&] {
        renderer.fillRect(base::Rect(16, 16, 32, 32), Color {0, 0, 0, 1});
    });
}

} // namespace cutefish::render
