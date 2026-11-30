// Copyright (c) Cutefish. All rights reserved.
#pragma once

namespace cutefish::render {

// "Other hardware rendering": which processor shades the desktop.
//
//   CUTEFISH_RENDERER=hardware  the GPU, never the marker below
//   CUTEFISH_RENDERER=software  Mesa's software rasterizer (llvmpipe) on the CPUs
//   unset / auto                the GPU, and the CPUs when the GPU failed last start
//
// The software path is the same renderer and shaders on the CPU, so a
// session whose GPU driver cannot start still gets a desktop rather than a
// black screen. CUTEFISH_HYBRID=off turns the automatic part off.
//
// Call first in main(), before any GBM or EGL object exists: Mesa chooses
// its driver when the device is created and reads these variables then.
void applyRendererChoice();

// Whether this run renders on the CPUs.
bool usingSoftwareRenderer();

// The GPU could not be used (EGL, GL or its shaders failed to start). Leaves a
// one-shot marker so the next start renders on the CPUs; the one after tries
// the GPU again. Does nothing when already on the CPUs or with
// CUTEFISH_HYBRID=off.
void noteHardwareRendererFailure(const char *reason);

// CUTEFISH_SAFE=1: every optimisation that changes what is drawn or when
// (occlusion culling, the baked outline, shadows made by the CPU, the adaptive
// blur resolution) is off at once, and the desktop is drawn the plain way.
// The software fallback above is a safety net and stays.
bool safeMode();

// The hybrid mode as a whole: on unless CUTEFISH_HYBRID is off, 0 or false.
bool hybridEnabled();

} // namespace cutefish::render
