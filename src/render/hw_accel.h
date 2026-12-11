// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_RENDER_HW_ACCEL_H_
#define CUTEFISH_RENDER_HW_ACCEL_H_

#include <string>

namespace cutefish::render::hw {

// The units of a GPU that work side by side and can be given separate jobs. The
// names are Intel's (RCS, BCS, VCS, VECS); the other vendors' kernels report the
// same four classes under their own names.
enum class Engine
{
    Render = 0,       // 3D: the compositor's shaders
    Copy = 1,         // blitter: plain copies
    Video = 2,        // decode and encode
    VideoEnhance = 3, // colour conversion, scaling, denoise, deinterlace
};

enum class Vendor
{
    Unknown,
    Intel,
    Amd,
    Nvidia,
};

// What the GPU the compositor draws on has, as its kernel driver says.
struct Accelerator
{
    Vendor vendor = Vendor::Unknown;
    std::string driver; // the kernel driver: i915, xe, amdgpu, nvidia...
    std::string node;   // the render node it was read from
    // How many engines of each class; the render engine is assumed even when the
    // kernel cannot be asked.
    int engines[4] = {1, 0, 0, 0};
    // The kernel told the engines (otherwise only the render engine is assumed).
    bool enginesKnown = false;

    int count(Engine engine) const { return engines[int(engine)]; }
    bool has(Engine engine) const { return count(engine) > 0; }
    // "Intel (i915): render 1, blitter 1, video 1, video-enhance 1".
    std::string describe() const;
};

// What a PCI vendor id names.
Vendor vendorFromPci(unsigned id);
const char *vendorName(Vendor vendor);
const char *engineName(Engine engine);

// Counts one engine of a kernel engine class (i915 and xe both number them 0
// render, 1 copy, 2 video, 3 video enhance; other classes are not counted).
void countEngineClass(Accelerator &accelerator, int engineClass);

// The accelerator of the render node the compositor prefers (Intel, then AMD,
// then the rest), probed once. The other vendors are told apart but only their
// render engine is assumed until their kernels' queries are read here.
const Accelerator &accelerator();

} // namespace cutefish::render::hw

#endif // CUTEFISH_RENDER_HW_ACCEL_H_
