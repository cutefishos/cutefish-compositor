// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_CROSS_GPU_BLITTER_H_
#define CUTEFISH_BACKEND_DRM_CROSS_GPU_BLITTER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "base/geometry.h"
#include "render/sync_fence.h"

struct gbm_bo;

namespace cutefish::backend {

class DrmDeviceApi;
class DrmFramebuffer;

// Persistent per-secondary-GPU blitter that imports linear DMA-BUFs rendered
// on the primary GPU (e.g. Intel i915) into the secondary scanout GPU's EGL
// context (e.g. NVIDIA RTX) and blits them into a native tiled scanout surface
// using explicit cross-GPU native fences and per-BO cached EGLImages/textures.
class CrossGpuBlitter
{
public:
    struct Result {
        DrmFramebuffer *framebuffer = nullptr;
        std::shared_ptr<render::SyncFence> acquireFence;
        std::function<void()> release;
    };

    // Borrows `drmFd`; must be destroyed before `drmFd` is closed.
    static std::unique_ptr<CrossGpuBlitter> create(int drmFd, uint32_t format);
    ~CrossGpuBlitter();

    CrossGpuBlitter(const CrossGpuBlitter &) = delete;
    CrossGpuBlitter &operator=(const CrossGpuBlitter &) = delete;

    // Copies `srcBo` into a native scanout framebuffer on `device`.
    // - `srcSurfaceKey` identifies the owning gbm_surface so cached EGLImages
    //   and textures are safely rotated when a surface is replaced.
    // - `inFenceFd` (if >= 0) is an explicit native fence fd signaled when the
    //   primary GPU finishes writing `srcBo`; the blit waits on it GPU-side.
    // - When `useOutFence` is true, returns an explicit acquireFence for KMS
    //   IN_FENCE_FD; otherwise waits for the blit sync before returning.
    // Preserves the caller's current EGL context/surfaces.
    Result blit(DrmDeviceApi *device, const void *srcSurfaceKey, gbm_bo *srcBo,
                const base::Size &size, const std::vector<uint64_t> &modifiers,
                int inFenceFd, bool useOutFence);

    // Releases cached EGLImages/textures associated with a retired surface.
    void retireSourceSurface(const void *srcSurfaceKey);

private:
    struct Impl;

    explicit CrossGpuBlitter(std::unique_ptr<Impl> impl);
    bool ensureSurface(const base::Size &size, const std::vector<uint64_t> &modifiers);

    std::unique_ptr<Impl> m_impl;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_CROSS_GPU_BLITTER_H_
