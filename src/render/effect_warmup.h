// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_RENDER_EFFECT_WARMUP_H_
#define CUTEFISH_RENDER_EFFECT_WARMUP_H_

namespace cutefish::render {

class Renderer;

// Draws one tiny, throwaway instance of every effect the desktop animates with
// - plain and rounded-clipped textures, a window snapshot minified through
// mipmaps, the background blur, the glass and the drop shadow - into offscreen
// targets, so that the driver builds the pipelines and the renderer allocates
// its scratch textures before the first window opens, rather than inside the
// first animation, where the work shows as a stalled frame. Inside a frame
// only; what a renderer cannot draw is skipped. Safe to call again, and cheap
// once the work is done.
void warmUpEffects(Renderer &renderer);

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_EFFECT_WARMUP_H_
