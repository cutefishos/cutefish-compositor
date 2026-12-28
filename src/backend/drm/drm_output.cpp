// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_output.h"
#include "render/frame_rate_cap.h"


#include <cassert>
#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>

#include "backend/drm/drm_backend.h"
#include "backend/drm/drm_cursor.h"
#include "backend/drm/drm_device_api.h"
#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/drm_flip_timestamp.h"
#include "backend/drm/drm_multi_device_planner.h"
#include "backend/drm/drm_selection.h"
#include "base/auto_reset.h"
#include "base/event_loop.h"
#include "base/strings.h"
#include "backend/session/session.h"
#include "core/logging.h"
#include "render/egl_renderer.h"
#include "scene/surface_node.h"

namespace cutefish::backend {

namespace {

// Mesa's GBM surfaces hold up to four colour buffers.
constexpr int kSwapBuffers = 4;

bool sameNativeMode(const drmModeModeInfo &a, const drmModeModeInfo &b)
{
    return a.clock == b.clock && a.hdisplay == b.hdisplay && a.hsync_start == b.hsync_start
            && a.hsync_end == b.hsync_end && a.htotal == b.htotal && a.hskew == b.hskew
            && a.vdisplay == b.vdisplay && a.vsync_start == b.vsync_start
            && a.vsync_end == b.vsync_end && a.vtotal == b.vtotal && a.vscan == b.vscan
            && a.vrefresh == b.vrefresh && a.flags == b.flags && a.type == b.type
            && std::strncmp(a.name, b.name, sizeof(a.name)) == 0;
}

// A mode without timings has no rate and gets 60 Hz; llround(inf) is undefined.
render::OutputScheduler::Duration framePeriod(double hz)
{
    return std::chrono::nanoseconds(static_cast<int64_t>(std::llround(1e9 / (hz > 0 ? hz : 60.0))));
}

} // namespace

std::vector<std::string> DrmOutput::requiredConnectorProperties()
{
    return {"CRTC_ID"};
}

std::vector<std::string> DrmOutput::requiredCrtcProperties()
{
    return {"MODE_ID", "ACTIVE"};
}

std::vector<std::string> DrmOutput::requiredPlaneProperties()
{
    return {
            "FB_ID",  "CRTC_ID", "SRC_X",  "SRC_Y",  "SRC_W",
            "SRC_H",  "CRTC_X",  "CRTC_Y", "CRTC_W", "CRTC_H",
    };
}

DrmOutput::NativeBusyGuard::NativeBusyGuard(DrmOutput &owner)
    : output(owner.weakPtr()), previous(std::exchange(owner.m_nativeFrameBusy, true))
{
}

DrmOutput::NativeBusyGuard::~NativeBusyGuard()
{
    if (output) {
        output->m_nativeFrameBusy = previous;
        if (!previous) {
            output->postDeferredColorTransform();
            output->settleOrdinaryRecovery();
        }
    }
}

DrmOutput::DrmOutput(DrmBackend *backend, Config config)
    : DrmOutput(
              backend->device(), std::move(config),
              [backend] {
                  return backend->session() && backend->session()->isActive();
              },
              backend->hasMonotonicPresentationClock())
{
    m_backend = backend;
    m_scheduleRecoveryReprobe = [backend](std::function<bool()> valid) {
        backend->invalidateOutputsLater(std::move(valid));
    };
}

DrmOutput::DrmOutput(DrmDeviceApi *device, Config config, std::function<bool()> sessionActive,
                     bool monotonicClock,
                     std::function<render::OutputScheduler::Time()> now)
    : m_config(std::move(config))
    , m_device(device)
    , m_sessionActive(std::move(sessionActive))
    , m_monotonicClock(monotonicClock)
    , m_now(std::move(now))
    , m_scheduler(framePeriod(refreshRate()), m_now)
{
    m_wakeup.setSingleShot(true);
    m_wakeup.onTimeout = [this] { wakeup(); };
    // Nothing restarts this process, so a lost flip event would stall every
    // later frame.
    m_flipTimeout.setSingleShot(true);
    m_flipTimeout.setInterval(std::chrono::seconds(1));
    m_flipTimeout.onTimeout = [this] { onFlipTimeout(); };
    m_scheduler.setMaxPendingFrames(2);
}

DrmOutput::~DrmOutput()
{
    m_retiring = true; // Destruction cannot schedule recovery or reenter configuration.
    disable();
    cancelPresentationDeadlines();
    for (auto &entry : m_events)
        retireEvent(std::move(entry.second));
    reportStats();
    m_cursor.reset();
    m_atomicCursor.reset();
    releaseScanoutBuffers();

    if (m_renderer)
        m_renderer->releaseTarget(m_target.get());
    m_target.reset();
    if (m_gbmSurface)
        gbm_surface_destroy(m_gbmSurface);
    destroyed();
}

std::string DrmOutput::publicName() const
{
    return m_backend && m_backend->usesForeignRenderer()
            ? std::filesystem::path(m_backend->devicePath()).filename().string() + '-'
                    + m_config.name
            : m_config.name;
}

std::unique_ptr<DrmOutput::CompositedBuffer> DrmOutput::acquireComposited(gbm_surface *surface)
{
    m_transferUnavailable = false;
    auto *bo = gbm_surface_lock_front_buffer(surface);
    if (!bo)
        return nullptr;
    DrmFramebuffer *framebuffer = nullptr;
    const base::Size size(gbm_bo_get_width(bo), gbm_bo_get_height(bo));
    auto route = chooseCrossGpuTransfer({!m_backend->usesForeignRenderer(), true, false, false,
                                         int64_t(size.width()) * size.height()});
    if (route == CrossGpuTransfer::Direct) {
        framebuffer = DrmFramebuffer::forBuffer(m_device, bo);
    } else {
        framebuffer = DrmFramebuffer::importForBuffer(m_device, bo);
        if (!framebuffer) {
            const uint32_t boFormat = gbm_bo_get_format(bo);
            route = chooseCrossGpuTransfer({false, false, false,
                                            boFormat == DRM_FORMAT_XRGB8888
                                                    || boFormat == DRM_FORMAT_ARGB8888,
                                            int64_t(size.width()) * size.height()});
            if (route == CrossGpuTransfer::CpuCopy) {
                glFinish();
                uint32_t stride = 0;
                void *mapData = nullptr;
                auto *pixels =
                        static_cast<uint8_t *>(gbm_bo_map(bo, 0, 0, size.width(), size.height(),
                                                          GBM_BO_TRANSFER_READ, &stride, &mapData));
                if (pixels) {
                    framebuffer = DrmFramebuffer::copyForBuffer(m_device, bo, pixels, stride);
                    gbm_bo_unmap(bo, mapData);
                }
            }
        }
    }
    if (!framebuffer) {
        m_transferUnavailable = m_backend->usesForeignRenderer();
        gbm_surface_release_buffer(surface, bo);
        CF_WARNING(cfDrm) << "No scanout transfer path for" << publicName()
                          << size;
        return nullptr;
    }
    if (m_transferRoute != int(route)) {
        m_transferRoute = int(route);
        CF_INFO(cfDrm) << "Scanout transfer for" << publicName()
                       << (route == CrossGpuTransfer::Direct                 ? "direct"
                                  : route == CrossGpuTransfer::DmaBufImport ? "DMA-BUF import"
                                                                            : "bounded CPU copy");
    }
    auto buffer = std::make_unique<CompositedBuffer>();
    buffer->primary = {m_config.planeId,        framebuffer->id(),     framebuffer->format(),
                       framebuffer->modifier(), base::Rect(size), base::Rect(size)};
    buffer->release = [surface, bo] {
        gbm_surface_release_buffer(surface, bo);
    };
    return buffer;
}

base::Size DrmOutput::size() const
{
    return base::Size(m_config.mode.hdisplay, m_config.mode.vdisplay);
}

compositor::Output::Subpixel DrmOutput::subpixel() const
{
    using S = compositor::Output::Subpixel;
    switch (m_config.subpixel) {
    case DRM_MODE_SUBPIXEL_NONE:
        return S::None;
    case DRM_MODE_SUBPIXEL_HORIZONTAL_RGB:
        return S::HorizontalRgb;
    case DRM_MODE_SUBPIXEL_HORIZONTAL_BGR:
        return S::HorizontalBgr;
    case DRM_MODE_SUBPIXEL_VERTICAL_RGB:
        return S::VerticalRgb;
    case DRM_MODE_SUBPIXEL_VERTICAL_BGR:
        return S::VerticalBgr;
    default:
        return S::Unknown;
    }
}

double DrmOutput::refreshRate() const
{
    return cutefish::backend::refreshRate(m_config.mode);
}

double DrmOutput::pacingRate() const
{
    return m_unsynced ? 60.0 : refreshRate();
}

void DrmOutput::setRenderCallback(std::function<void(render::Renderer &, uint64_t)> callback)
{
    m_renderCallback = std::move(callback);
}

void DrmOutput::setPrepareCallback(std::function<void(render::Renderer &, uint64_t)> callback)
{
    m_scanoutMetadataCallback = {}; // A replacement producer must opt in again.
    m_prepareCallback = std::move(callback);
}

void DrmOutput::setBeginFrameCallback(std::function<render::FrameDemand(double)> callback)
{
    m_beginFrameCallback = std::move(callback);
}

void DrmOutput::setScanoutPlanner(std::function<scene::OverlayPlan(const base::Size &, size_t)> planner)
{
    if (!planner) {
        m_scanoutPlanner = {};
        return;
    }
    m_scanoutPlanner = [planner = std::move(planner)](const base::Size &size,
                                                       size_t overlays, uint64_t) {
        return planner(size, overlays);
    };
}

void DrmOutput::setScanoutPlannerWithCursor(
        std::function<scene::OverlayPlan(const base::Size &, size_t, uint64_t)> planner)
{
    m_scanoutPlanner = std::move(planner);
}

std::unique_ptr<render::Texture>
DrmOutput::renderOffscreen(const render::OutputRenderContext &context,
                           const std::function<void(render::Renderer &)> &paint)
{
    if (!m_enabled || m_blanked || m_retiring || !m_renderer || !m_target)
        return {};
    m_renderer->setOutputContext(context);
    if (!m_renderer->beginFrame(m_target.get())) {
        // A capture must not run a blocking native recovery inside the
        // renderer. Ask for a real frame to settle the same failed target.
        if (m_target->requiresRecreation())
            warmUp();
        return {};
    }
    std::unique_ptr<render::Texture> texture;
    const bool rendered = m_renderer->renderToTexture(texture, context.logicalViewport, [&] {
        base::AutoReset<bool> capturing(m_renderer->capturing, true);
        paint(*m_renderer);
    });
    m_renderer->cancelFrame();
    if (!rendered)
        texture.reset();
    return texture;
}

void DrmOutput::setDirectScanoutEnabled(bool enabled)
{
    if (m_directScanoutEnabled == enabled)
        return;
    m_directScanoutEnabled = enabled;
    // Leaving a client buffer on the primary plane after scanout is switched
    // off would freeze the screen on that buffer; ask for a composited frame.
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
}

bool DrmOutput::supportsColorTransform() const
{
    return m_scanout && m_scanout->supportsColorTransform();
}

void DrmOutput::setColorTransform(const render::ColorTransform &transform)
{
    if (nativeFrameTransactionActive()) {
        m_deferredColorTransform = transform;
        return;
    }
    const bool changed = transform != m_colorTransform;
    const bool blended = blendsColorTransform();
    m_colorTransform = transform;
    if (m_scanout && m_scanout->setColorTransform(transform)) {
        if (m_enabled && m_sessionActive && m_sessionActive()) {
            m_forceFrame = true;
            scheduleFrame(Reason::Scene);
        }
        return;
    }
    if (!changed || supportsColorTransform())
        return;
    // The previous frames' buffers hold the old tint, so frames repaint whole
    // until each is redrawn.
    if (blended && !blendsColorTransform())
        m_untintedRepaints = kSwapBuffers;
    if (m_enabled && m_sessionActive && m_sessionActive()) {
        m_forceFrame = true;
        scheduleFrame(Reason::Scene);
    }
}

void DrmOutput::postDeferredColorTransform()
{
    if (!m_deferredColorTransform || m_deferredColorPosted || m_retiring
        || nativeFrameTransactionActive())
        return;
    m_deferredColorPosted = true;
    core::mainLoop()->post([weak = weakPtr()] {
        if (auto *output = weak.get()) {
            output->m_deferredColorPosted = false;
            if (output->nativeFrameTransactionActive() || output->m_retiring)
                return;
            if (auto transform = std::exchange(output->m_deferredColorTransform, std::nullopt))
                output->setColorTransform(*transform);
        }
    });
}

void DrmOutput::setSecureScanout(bool secure)
{
    if (m_secureScanout == secure)
        return;
    m_secureScanout = secure;
    invalidateFifoPacing();
    // What is on screen was composed under the old policy, so nothing is secure
    // until a new frame is presented.
    withdrawSecurePresentation();
}

void DrmOutput::withdrawSecurePresentation()
{
    const bool canceledLocalResume = hasPendingVrrLocalResume();
    const auto withdrawnEpoch = privateEpoch();
    m_vrrLocalResume.reset();
    ++m_secureGeneration;
    m_lastPresentedSecure = false;
    m_scanoutFrame.secure = false;
    m_pendingFrame.secure = false;
    if (m_queuedFrame)
        m_queuedFrame->submitted.secure = false;
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
    if (m_vrrPrivatePath && (m_vrrPresentation
        || (m_secureScanout && (vrrTimingActive() || !m_events.empty())))) {
        // Lock must never wait for an old private/variable frame. Outside a
        // render/configuration stack this is an intentional, not timing-fault,
        // recovery; a verified dark route can satisfy explicit power Off.
        m_vrrSecureRecoveryRequested = true;
        if (privateFrameTransactionActive() || m_configuring)
            m_vrrRecoveryRequested = true;
        else
            recoverVrr(false);
    } else if (canceledLocalResume && withdrawnEpoch == privateEpoch()
               && !m_enabled && !m_retiring) {
        // Local fixed recovery is restricted to nonsecure content. Do not
        // lose the previously wanted-On display merely because a lock or
        // unlock canceled that token. Use the existing guarded, system-wide
        // secure reprobe, which revalidates the current layout and power.
        // Explicit Off/reconfiguration invalidates this old native epoch.
        scheduleVrrRecoveryReprobe(withdrawnEpoch);
    }
}

bool DrmOutput::lastPresentedFrameWasSecure() const
{
    // A DPMS-off or disabled output must not stall a lock waiting for a frame.
    if (m_vrrPrivatePath) {
        if (!m_sessionActive || !m_sessionActive())
            return false;
        if (m_vrrRecoveryBlocked || !m_enabled || m_blanked)
            return verifiedPrivateDark(); // fresh explicit Off can still establish darkness
        if (*m_vrrDeviceAuthorityFault)
            return false;
        // A known legacy detach is not a proof that our own new atomic
        // cursor plane is absent. Only the exact landed secure image may
        // acknowledge security while this output is on.
        return m_lastPresentedSecure && m_scanoutFrame.nativeConfirmed && m_scanoutFrame.secure
                && !m_scanoutFrame.cursorSelection && isSecureConfiguration(m_scanoutFrame.planes)
                && m_scanoutFrame.acceptedNativeEpoch == m_nativeEpoch
                && m_scanoutFrame.authorityEpoch == m_vrrAuthorityEpoch
                && m_scanoutFrame.secureGeneration == m_secureGeneration;
    }
    if (m_peerSoftwareCursor && !ordinaryPeerDeviceAuthorityCurrent())
        return false;
    if (!m_enabled)
        return m_ordinaryNativeDark && m_ordinaryDarkAuthority == m_vrrAuthorityEpoch
                && m_sessionActive && m_sessionActive() && m_ordinaryNativeDark
                && m_ordinaryDarkAuthority == m_vrrAuthorityEpoch;
    if (m_blanked && !m_vrrPrivatePath)
        return m_scanoutFrame.nativeConfirmed
                && m_scanoutFrame.authorityEpoch == m_vrrAuthorityEpoch;
    return m_lastPresentedSecure;
}

bool DrmOutput::isSecureConfiguration(const std::vector<PlaneContent> &planes)
{
    return planes.size() == 1 && !planes.front().isDirectScanout()
            && !planes.front().cursorFramebuffer && planes.front().role != PlaneRole::Cursor
            && planes.front().role != PlaneRole::Overlay;
}

gbm_surface *DrmOutput::createSurface(const base::Size &size) const
{
    const auto create = [&](uint32_t flags) {
        return gbm_surface_create(m_backend->gbmDevice(), size.width(), size.height(),
                                  m_backend->format(), flags);
    };
    const uint32_t scanoutFlags = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
    // Linear is the one layout every scanout device imports from another GPU.
    const bool foreign = m_backend->usesForeignRenderer();
    gbm_surface *surface =
            create(scanoutFlags | ((m_linearBuffers || foreign) ? GBM_BO_USE_LINEAR : 0));
    if (!surface && foreign && !m_linearBuffers)
        surface = create(scanoutFlags);
    // Some GBM backends (such as nvidia-drm) reject implicit-modifier surface
    // allocation with SCANOUT | RENDERING, so try explicit primary-plane
    // modifiers and narrower usage flags before giving up.
    if (!surface && !m_linearBuffers) {
        const auto formats = primaryPlaneFormats();
        if (const auto it = formats.find(m_backend->format());
            it != formats.end() && !it->second.empty()) {
            surface = gbm_surface_create_with_modifiers(
                    m_backend->gbmDevice(), size.width(), size.height(), m_backend->format(),
                    it->second.data(), static_cast<unsigned int>(it->second.size()));
        }
    }
    if (!surface && !m_linearBuffers)
        surface = create(GBM_BO_USE_RENDERING);
    if (!surface && !m_linearBuffers)
        surface = create(0);
    return surface;
}

bool DrmOutput::init(render::EglRenderer *renderer)
{
    m_renderer = renderer;

    m_gbmSurface = createSurface(size());
    if (!m_gbmSurface) {
        CF_CRITICAL(cfDrm) << "Failed to create a GBM surface for" << m_config.name;
        return false;
    }

    m_target = m_renderer->createTarget(m_gbmSurface, size());
    if (!m_target)
        return false;

    auto acquire = [this] {
        return acquireComposited(m_gbmSurface);
    };
    return init(renderer, std::move(m_target), std::move(acquire));
}

bool DrmOutput::init(render::EglRenderer *renderer, std::unique_ptr<render::EglRenderTarget> target,
                     AcquireBuffer acquire, CreateTarget createTarget)
{
    m_renderer = renderer;
    m_target = std::move(target);
    m_acquireBuffer = std::move(acquire);
    m_createTarget = std::move(createTarget);
    if (!m_renderer || !m_target || !m_acquireBuffer)
        return false;
    ScanoutController::Config scanoutConfig;
    scanoutConfig.crtcId = m_config.crtcId;
    scanoutConfig.crtcIndex = m_config.crtcIndex;
    scanoutConfig.connectorId = m_config.connectorId;
    scanoutConfig.crtcProperties = m_config.crtcProperties;
    scanoutConfig.connectorProperties = m_config.connectorProperties;
    scanoutConfig.planes = m_config.planes;
    scanoutConfig.modeSize = size();
    m_scanout = std::make_unique<ScanoutController>(m_device, std::move(scanoutConfig));

    m_scanout->setColorTransform(m_colorTransform);

    m_cursor = m_vrrPrivatePath ? nullptr : DrmCursor::create(m_device, m_config.crtcId);
    m_scanout->setHardwareCursor(m_cursor != nullptr);
    m_targetLinearBuffers = m_linearBuffers;
    m_targetFormat = m_backend ? m_backend->format() : 0;

    CF_INFO(cfDrm).printf("Render target initialized for %s: %zu overlay planes, hardware cursor %s",
                          m_config.name.c_str(), m_scanout->maxOverlays(),
                          m_cursor ? "available" : "unavailable");
    return true;
}

bool DrmOutput::requiresSoftwareBlanking() const
{
    if (!m_backend)
        return false;
    const auto driver = m_backend->driverName();
    return driver == "virtio_gpu" || driver == "vmwgfx"
            || driver == "qxl";
}

bool DrmOutput::canReuseForMode(const Configuration &change) const
{
    // Only a refresh change of an idle, live fixed-timing native route.
    // A protected, carried, blanked or client-owned image needs the
    // established path. The opted-in private domain always uses a freshly
    // prepared owned image, including its fixed and reanchor epochs.
    if (m_vrrPrivatePath || !change.enabled || change.blanked || !m_enabled || m_blanked || m_retiring
        || m_forceFrame || m_secureScanout || m_lastPresentedSecure
        || m_keepCarriedFrame || m_carryOverWhileSecure || m_carriedFrame
        || !m_target || m_target->requiresRecreation() || !m_modeBlobId || !m_scanout || !m_renderer
        || m_target->size() != size() || m_scheduler.state() != render::OutputScheduler::State::Idle
        || m_scheduler.pendingFrames() || m_bufferFrame || !m_events.empty()
        || !m_outstanding.empty() || !m_pendingFrame.planes.empty() || m_pendingFrame.composited
        || m_queuedFrame || !m_promoted.empty() || !m_scanoutFrame.nativeConfirmed
        || m_scanoutFrame.secure || !m_scanoutFrame.composited
        || m_scanoutFrame.planes.size() != 1 || m_scanout->m_colorPending
        || blendsColorTransform() || m_untintedRepaints || !m_monotonicClock || m_unsynced
        || (m_config.crtcProperties.id("VRR_ENABLED") && acceptedVrrHint() != false)
        || m_targetLinearBuffers != m_linearBuffers
        || (m_modeReuseVeto && m_modeReuseVeto()))
        return false;
    if (m_backend && (!m_modeReuseVeto || !m_gbmSurface || m_backend->usesForeignRenderer()
                      || requiresSoftwareBlanking() || m_backend->driverName() == "vkms"
                      || m_targetFormat != m_backend->format() || m_renderer != m_backend->renderer()))
        return false;

    const auto &mode = change.mode;
    const auto &old = m_config.mode;
    const double before = refreshRate();
    const double after = cutefish::backend::refreshRate(mode);
    if (size() != base::Size(mode.hdisplay, mode.vdisplay) || mode.flags != old.flags
        || mode.vscan != old.vscan || mode.vscan > 1
        || (mode.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN))
        || !std::isfinite(before) || !std::isfinite(after) || before <= 0 || after <= 0
        || before == after)
        return false;

    // The CRTC must still show precisely the compositor-owned buffer whose
    // GBM lock is retained by this target. KMS will test the new timing.
    const auto &plane = m_scanoutFrame.planes.front();
    const auto &owned = m_scanoutFrame.composited->primary;
    const base::Rect whole(size());
    return !plane.isDirectScanout() && !plane.node && plane.acquireFenceFd() < 0
            && plane.framebufferId != 0 && plane.framebufferId == owned.framebufferId
            && plane.format != 0 && plane.format == owned.format
            && plane.modifier == owned.modifier
            && (!m_backend || plane.format == m_targetFormat)
            && plane.planeId == m_config.planeId && plane.sourceRect == whole
            && owned.sourceRect == whole && plane.displayRect == whole
            && m_scanout->m_activePlanes.size() == 1
            && m_scanout->m_activePlanes.front() == m_config.planeId;
}

void DrmOutput::rebaseRetainedMode(bool resume)
{
    // A blocking modeset, including a compensating one, changes the timing
    // epoch but does not retire the retained FB. It is not a presented frame.
    m_wakeup.stop();
    m_scheduler.suspend();
    m_target->invalidate();
    m_scanoutFrame.presentation = {};
    m_scheduler.setPeriod(framePeriod(pacingRate()));
    if (resume) {
        m_scheduler.resume();
        m_forceFrame = true;
        scheduleFrame(Reason::Scene);
    }
}

void DrmOutput::resetNativeSequenceEpoch()
{
    m_vrrLocalResume.reset(); // actual native mutation cancels a queued resume
    m_vrrLocalResumeFailed = false;
    ++m_nativeEpoch;
    m_epochLastSequence.reset();
    m_lastOrdinaryStamp.reset();
}

bool DrmOutput::configure(const std::vector<Configuration> &configuration, bool testOnly,
                          DrmCommitStatus *status, std::string *diagnostic,
                          DrmDeviceApi **failedDevice, const std::function<bool()> &authority)
{
    // A TEST_ONLY rejected retained FB may still work via a fresh allocation.
    // Save the identity of the original transaction before any preparation.
    struct Route {
        base::WeakPtr<DrmOutput> output;
        DrmBackend *backend;
        uint64_t epoch;
    };
    std::vector<Route> routes;
    for (const auto &change : configuration) {
        if (!change.output)
            return configureImpl(configuration, testOnly, status, diagnostic, failedDevice,
                                 false, nullptr, authority);
        auto *backend = change.output->m_backend;
        routes.push_back({change.output->weakPtr(), backend, backend ? backend->topologyEpoch() : 0});
    }
    bool retryFresh = false;
    if (configureImpl(configuration, testOnly, status, diagnostic, failedDevice, true, &retryFresh,
                      authority))
        return true;
    if (!retryFresh)
        return false;

    // Prepared targets, blobs and configuring guards have now been released.
    // Never issue another request against a removed route or a new session.
    for (const auto &route : routes) {
        auto *output = route.output.get();
        if (!output || output->m_backend != route.backend || output->m_retiring
            || output->m_configuring || !output->m_sessionActive || !output->m_sessionActive()
            || (route.backend && route.backend->topologyEpoch() != route.epoch)) {
            if (status)
                *status = DrmCommitStatus::Invalidated;
            if (diagnostic)
                *diagnostic = drmCommitMessage(DrmCommitStatus::Invalidated)
                        + "; route changed before fresh-buffer retry";
            if (failedDevice)
                *failedDevice = output ? output->m_device : nullptr;
            return false;
        }
    }
    return configureImpl(configuration, testOnly, status, diagnostic, failedDevice, false, nullptr,
                         authority);
}

bool DrmOutput::configureImpl(const std::vector<Configuration> &configuration, bool testOnly,
                              DrmCommitStatus *status, std::string *diagnostic,
                              DrmDeviceApi **failedDevice, bool allowReuse, bool *retryFresh,
                              const std::function<bool()> &authority)
{
    if (retryFresh)
        *retryFresh = false;
    std::string detail;
    DrmDeviceApi *device = nullptr;
    auto report = [status, diagnostic, failedDevice, &device, &detail](DrmCommitStatus result) {
        if (status)
            *status = result;
        if (failedDevice)
            *failedDevice = result == DrmCommitStatus::Success ? nullptr : device;
        if (diagnostic)
            *diagnostic = drmCommitMessage(result) + (detail.empty() ? "" : "; " + detail);
        return result == DrmCommitStatus::Success;
    };
    std::set<std::pair<DrmDeviceApi *, uint32_t>> connectors, crtcs, assignedPlanes;
    std::map<DrmDeviceApi *, std::set<uint32_t>> changingCrtcs;
    std::map<DrmBackend *, uint64_t> epochs;
    // Capture all backend topology epochs before the first property/session
    // query: a callback on one device may invalidate a different device.
    for (const auto &change : configuration)
        if (change.output && change.output->m_backend)
            epochs.try_emplace(change.output->m_backend, change.output->m_backend->topologyEpoch());
    std::map<DrmOutput *, uint64_t> secureGenerations;
    std::map<DrmOutput *, uint64_t> authorityGenerations;
    std::map<DrmOutput *, uint64_t> nativeGenerations;
    struct NativeWitness { uint64_t native, authority, security; };
    std::map<const DrmOutput *, NativeWitness> nativeWitnesses;
    for (const auto &change : configuration)
        if (auto *output = change.output)
            nativeWitnesses.emplace(output, NativeWitness {output->m_nativeEpoch,
                    output->m_vrrAuthorityEpoch, output->m_secureGeneration});
    const auto witnessMatches = [&](const DrmOutput *output, uint64_t epochOffset = 0) {
        const auto &witness = nativeWitnesses.at(output);
        return witness.native + epochOffset == output->m_nativeEpoch
                && witness.authority == output->m_vrrAuthorityEpoch
                && witness.security == output->m_secureGeneration
                && (!output->m_backend || epochs.at(output->m_backend) == output->m_backend->topologyEpoch())
                && !output->m_ordinaryRecoveryRequested;
    };
    std::set<DrmOutput *> privateReservations, softwareCursorPeers, enabledRoutes;
    struct Settled {
        std::vector<base::WeakPtr<DrmOutput>> outputs;
        void add(DrmOutput *output)
        {
            if (std::none_of(outputs.begin(), outputs.end(), [&](const auto &weak) {
                    return weak.get() == output;
                }))
                outputs.push_back(output->weakPtr());
        }
        ~Settled()
        {
            for (const auto &output : outputs)
                if (output)
                    output->settlePrivateConfiguration();
        }
    } settled; // Destroyed after prepared resources and all configuration guards.
    // A startup restoration may ignore a changed profile or experiment
    // request, but never a changed native/secure incarnation or a private
    // owner. No-authority configurations keep their existing checks.
    struct StartupRoute {
        base::WeakPtr<DrmOutput> output;
        DrmBackend *backend;
        uint64_t topologyEpoch;
        uint64_t nativeEpoch;
        uint64_t secureGeneration;
    };
    std::vector<StartupRoute> startupRoutes;
    // A real flip can retire a userspace-queued image while a TEST_ONLY
    // callback reenters this transaction. Only rearm its repair once the
    // configuration guard is down and the same native epoch is still live.
    struct Configuring {
        explicit Configuring(DrmOutput &o) : output(o) { output.m_configuring = true; }
        ~Configuring()
        {
            output.m_vrrAdmissionPending = false;
            output.m_peerCursorPending = false;
            output.m_configuring = false;
            if (auto epoch = std::exchange(output.m_configurationRetryEpoch, std::nullopt))
                output.requestFailedImageRetry(*epoch);
        }
        DrmOutput &output;
    };
    std::vector<std::unique_ptr<Configuring>> guards;
    // Validate all device-scoped object identities without property callbacks.
    // In particular, sharing a cursor/overlay plane in two routes is not made
    // safe by both requests happening to contain the same zero property.
    for (const auto &change : configuration) {
        auto *output = change.output;
        if (!output || !output->m_scanout || !output->m_device || output->m_configuring
            || output->m_ordinaryRecoveryRequested)
            return report(DrmCommitStatus::InvalidRequest);
        device = output->m_device;
        if (!connectors.emplace(device, output->m_config.connectorId).second
            || !crtcs.emplace(device, output->m_config.crtcId).second)
            return report(DrmCommitStatus::InvalidRequest);
        changingCrtcs[device].insert(output->m_config.crtcId);
        for (const auto &plane : output->m_config.planes)
            if (!plane.id || !assignedPlanes.emplace(device, plane.id).second) {
                detail = "Native routes have conflicting assigned planes";
                return report(DrmCommitStatus::InvalidRequest);
            }
        if (std::none_of(output->m_config.planes.begin(), output->m_config.planes.end(),
                    [output](const auto &plane) {
                        return plane.id == output->m_config.planeId && plane.type == DRM_PLANE_TYPE_PRIMARY;
                    }))
            return report(DrmCommitStatus::InvalidRequest);
        if (authority && !output->permitsStartupLowRefresh()) {
            detail = "Startup refresh selection cannot own a requested or private VRR route";
            return report(DrmCommitStatus::Invalidated);
        }
        if (output->nativeFrameTransactionActive()) {
            detail = "Native image ownership is still being installed; retry after frame selection";
            return report(DrmCommitStatus::Invalidated);
        }
        if (change.enabled)
            enabledRoutes.insert(output);
    }
    const auto deviceAuthorityCurrent = [&](DrmOutput *output) {
        if (!enabledRoutes.contains(output))
            return true; // still allow an explicitly verified native Off
        if (output->m_vrrPrivatePath || output->m_vrrAdmissionPending)
            return !*output->m_vrrDeviceAuthorityFault;
        if (output->m_peerSoftwareCursor || output->m_peerCursorPending)
            return output->ordinaryPeerDeviceAuthorityCurrent();
        return true; // ordinary fixed route, not participating in private cursor proof
    };
    const auto rememberAuthority = [&](DrmOutput *output) {
        settled.add(output);
        secureGenerations.try_emplace(output, output->m_secureGeneration);
        authorityGenerations.try_emplace(output, output->m_vrrAuthorityEpoch);
        nativeGenerations.try_emplace(output, output->m_nativeEpoch);
    };
    const auto authorityMatches = [&](DrmOutput *output) {
        // This member's witness must not change even if the session toggles
        // away and back during a different route's native property query.
        return deviceAuthorityCurrent(output)
                && secureGenerations.at(output) == output->m_secureGeneration
                && authorityGenerations.at(output) == output->m_vrrAuthorityEpoch
                && nativeGenerations.at(output) == output->m_nativeEpoch
                && (!output->m_backend || epochs.at(output->m_backend) == output->m_backend->topologyEpoch());
    };
    const auto forgetAuthority = [&](DrmOutput *output) {
        secureGenerations.erase(output);
        authorityGenerations.erase(output);
        nativeGenerations.erase(output);
    };
    // Install every guard before the first reentrant native query. Each
    // pristine route can reserve independently, even on the same device.
    for (const auto &change : configuration) {
        auto *output = change.output;
        guards.push_back(std::make_unique<Configuring>(*output));
        settled.add(output);
        if (output->m_vrrPrivatePath)
            rememberAuthority(output);
        if (change.reservePrivateVrr && change.enabled && !change.blanked
            && output->pristinePrivateVrrCandidate(true)) {
            rememberAuthority(output);
            output->m_vrrAdmissionPending = true;
        }
    }
    for (const auto &change : configuration) {
        auto *output = change.output;
        device = output->m_device;
        if (!deviceAuthorityCurrent(output)) {
            detail = "Native device authority changed before configuration; reprobe required";
            return report(DrmCommitStatus::Invalidated);
        }
        if (output->m_vrrPrivatePath && (!output->checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach)
            || !authorityMatches(output))) {
            detail = "Private route cannot prove assigned native plane ownership";
            return report(DrmCommitStatus::Invalidated);
        }
        // A verified dark route may accept an explicit disabled layout even
        // if a timing fault was latched. It cancels the older recovery post
        // without turning the display on; the lifetime fault still forbids VRR.
        const bool confirmedOff = !change.enabled && output->verifiedPrivateDark();
        if ((output->m_vrrRecoveryBlocked && !confirmedOff) || output->m_vrrRecoveryRequested) {
            detail = "Experimental VRR recovery requires a native reprobe";
            return report(DrmCommitStatus::Invalidated);
        }
        if (output->m_enabled && output->m_config.crtcProperties.id("VRR_ENABLED")
            && !output->m_scanout->acceptedVrrHint().has_value()) {
            detail = "CRTC " + std::to_string(output->m_config.crtcId)
                    + " has no confirmed refresh hint; reprobe required";
            return report(DrmCommitStatus::Invalidated);
        }
        if (!output->m_vrrAdmissionPending)
            continue;
        const bool canDetach = output->checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach);
        const bool sessionActive = output->m_sessionActive && output->m_sessionActive();
        if (!sessionActive || !authorityMatches(output))
            return report(DrmCommitStatus::Invalidated);
        if (canDetach && output->pristinePrivateVrrCandidate(true))
            privateReservations.insert(output);
        else {
            output->m_vrrAdmissionPending = false; // this route remains ordinary fixed
            forgetAuthority(output);
        }
    }
    // Cursor::isHardware is global, so any *proved* prospective private
    // admission requires that every other enabled native route in the
    // complete first transaction can draw the same software cursor safely.
    // Do not force software just because an unsupported route was requested.
    const bool establishedSoftwarePolicy = std::any_of(configuration.begin(), configuration.end(),
            [](const auto &change) {
                return change.output->m_vrrPrivatePath || change.output->m_peerSoftwareCursor
                        || change.requireSoftwareCursor;
            });
    bool rejectProspectivePrivate = false;
    for (const auto &change : configuration) {
        auto *output = change.output;
        device = output->m_device;
        if (!change.enabled || output->m_vrrPrivatePath || privateReservations.contains(output)
            || (!change.requireSoftwareCursor && !output->m_peerSoftwareCursor && privateReservations.empty()))
            continue;
        rememberAuthority(output);
        output->m_peerCursorPending = true;
        if (!deviceAuthorityCurrent(output)) {
            detail = "The ordinary cursor peer lost device authority; reprobe required";
            return report(DrmCommitStatus::Invalidated);
        }
        const bool canDetach = !output->drawingFrame() && (!output->m_cursor || !output->m_cursor->isVisible())
                && output->checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach, false);
        const bool sessionActive = output->m_sessionActive && output->m_sessionActive();
        if (!sessionActive || !authorityMatches(output))
            return report(DrmCommitStatus::Invalidated);
        if (!canDetach || output->drawingFrame() || (output->m_cursor && output->m_cursor->isVisible())) {
            if (establishedSoftwarePolicy) {
                detail = "Cannot prove native cursor detachment for a private route's ordinary peer";
                return report(DrmCommitStatus::Invalidated);
            }
            // With no accepted private owner yet, reject only the experiment,
            // not the otherwise valid display configuration.
            rejectProspectivePrivate = true;
            break;
        }
        softwareCursorPeers.insert(output);
    }
    if (rejectProspectivePrivate) {
        for (const auto &change : configuration) {
            auto *output = change.output;
            if (output->m_vrrAdmissionPending || output->m_peerCursorPending) {
                if (!authorityMatches(output))
                    return report(DrmCommitStatus::Invalidated);
                output->m_vrrAdmissionPending = false;
                output->m_peerCursorPending = false;
                forgetAuthority(output);
            }
        }
        privateReservations.clear();
        softwareCursorPeers.clear();
    }
    for (const auto &change : configuration) {
        auto *output = change.output;
        if (authority)
            startupRoutes.push_back({output->weakPtr(), output->m_backend,
                    output->m_backend ? output->m_backend->topologyEpoch() : 0,
                    output->m_nativeEpoch, output->m_secureGeneration});
    }
    const auto startupRoutesMatch = [&] {
        return std::all_of(startupRoutes.begin(), startupRoutes.end(), [](const auto &route) {
            const auto *output = route.output.get();
            return output && !output->m_vrrPrivatePath && !output->m_retiring
                    && output->m_configuring && output->m_backend == route.backend
                    && output->m_nativeEpoch == route.nativeEpoch
                    && output->m_secureGeneration == route.secureGeneration
                    && (!route.backend || route.backend->topologyEpoch() == route.topologyEpoch);
        });
    };
    const auto routesValid = [&](bool compensation = false) {
        if (!startupRoutesMatch())
            return false;
        // Native property reads (including injected callbacks) may invalidate
        // another route or toggle security. Confirm every epoch after all
        // current inventory reads, not merely an equal final policy bit.
        for (const auto &[output, epoch] : authorityGenerations)
            if (!deviceAuthorityCurrent(output)
                || !output->checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach,
                                                      !softwareCursorPeers.contains(output)))
                return false;
        // Ordinary blocking configuration also mutates assigned planes.
        // A previous master's plane may be moved only within this complete
        // device batch, never detached from an unaffected native route.
        for (const auto &change : configuration) {
            auto *output = change.output;
            // An enabled legacy modeset leaves its cursor plane alone.
            // Off (including compensation to an earlier disabled layout)
            // explicitly clears it and therefore needs attachment proof.
            const bool enabled = compensation ? output->m_enabled : change.enabled;
            const bool preserveLegacyCursor = enabled && output->m_scanout->m_hardwareCursor;
            if (!authorityGenerations.contains(output)
                && !output->checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach, false, false,
                                                       changingCrtcs.at(output->m_device),
                                                       preserveLegacyCursor))
                return false;
        }
        for (const auto &[backend, epoch] : epochs)
            if (backend->topologyEpoch() != epoch)
                return false;
        const auto generationsMatch = [&] {
            return std::all_of(nativeWitnesses.begin(), nativeWitnesses.end(),
                               [&](const auto &entry) { return witnessMatches(entry.first); })
                    && std::all_of(authorityGenerations.begin(), authorityGenerations.end(),
                        [&](const auto &entry) { return authorityMatches(entry.first); })
                    && std::all_of(privateReservations.begin(), privateReservations.end(), [](const auto *output) {
                       return output->m_vrrAdmissionPending && output->pristinePrivateVrrCandidate(true);
                   }) && std::all_of(softwareCursorPeers.begin(), softwareCursorPeers.end(), [](const auto *output) {
                       return output->m_peerCursorPending && !output->drawingFrame()
                               && (!output->m_cursor || !output->m_cursor->isVisible());
                   });
        };
        if (!generationsMatch())
            return false;
        if (authority) {
            for (const auto &route : startupRoutes) {
                const auto *output = route.output.get();
                if (!output || !output->m_sessionActive || !output->m_sessionActive()
                    || !startupRoutesMatch())
                    return false; // session callback may change/destroy any startup route
            }
            return startupRoutesMatch();
        }
        return std::all_of(configuration.begin(), configuration.end(), [](const auto &change) {
            return !change.output->m_retiring && !change.output->m_vrrRecoveryRequested
                    && change.output->m_sessionActive && change.output->m_sessionActive();
        }) && generationsMatch()
                && std::all_of(epochs.begin(), epochs.end(), [](const auto &entry) {
                    return entry.first->topologyEpoch() == entry.second;
                });
    };
    const auto startupPolicyValid = [&] {
        if (!authority)
            return true;
        // This callback (and retained-image preparation) may reenter. The
        // final pure experiment/identity checks follow all those callbacks.
        return authority() && routesValid()
                && std::all_of(startupRoutes.begin(), startupRoutes.end(), [](const auto &route) {
                       const auto *output = route.output.get();
                       return output && output->permitsStartupLowRefresh();
                   });
    };
    if (!device)
        return report(DrmCommitStatus::InvalidRequest);
    if (!routesValid() || !startupPolicyValid())
        return report(DrmCommitStatus::Invalidated);
    report(DrmCommitStatus::PreparationFailed);

    struct ReuseIdentity {
        DrmDeviceApi *device;
        DrmBackend *backend;
        render::EglRenderer *renderer;
        render::EglRenderTarget *target;
        gbm_surface *surface;
        ScanoutController *scanout;
        CompositedBuffer *owner;
        uint32_t blob;
        uint64_t nativeEpoch;
        uint64_t frameCount;
        std::optional<render::OutputScheduler::Time> submitStart;
        drmModeModeInfo mode;
        PlaneContent primary;
    };
    struct Prepared {
        DrmOutput *output = nullptr;
        drmModeModeInfo mode = {};
        bool enabled = false;
        bool blanked = false;
        bool reservePrivateVrr = false;
        bool requireSoftwareCursor = false;
        bool reuse = false;
        std::optional<ReuseIdentity> retained;
        bool previousEnabled = false;
        bool previousPending = false;
        bool secure = false;
        gbm_surface *surface = nullptr;
        std::unique_ptr<render::EglRenderTarget> target;
        std::unique_ptr<CompositedBuffer> buffer;
        uint32_t blob = 0;

        ~Prepared()
        {
            buffer.reset();
            if (target)
                output->m_renderer->releaseTarget(target.get());
            target.reset();
            if (surface)
                gbm_surface_destroy(surface);
            if (blob)
                output->m_device->destroyPropertyBlob(blob);
        }
    };

    std::vector<std::unique_ptr<Prepared>> prepared;

    struct DeviceBatch {
        DrmDeviceApi *device = nullptr;
        AtomicRequest candidate;
        AtomicRequest previous;
        bool attempted = false;
        bool committed = false;
        bool restored = false;
        bool previousRestorable = true;
        bool privateExperiment = false;
        bool fixedBeforeOtherDevices = false;
    };

    std::vector<std::unique_ptr<DeviceBatch>> batches;
    const auto batchFor = [&](DrmDeviceApi *device) -> DeviceBatch * {
        for (const auto &batch : batches)
            if (batch->device == device)
                return batch.get();
        auto batch = std::make_unique<DeviceBatch>();
        batch->device = device;
        batches.push_back(std::move(batch));
        return batches.back().get();
    };
    for (const auto &change : configuration) {
        auto *output = change.output;
        device = output->m_device;
        report(DrmCommitStatus::PreparationFailed);
        auto *batch = batchFor(device);
        const bool reservePrivate = privateReservations.contains(output);
        const bool softwarePeer = softwareCursorPeers.contains(output);
        batch->privateExperiment |= output->m_vrrPrivatePath || reservePrivate || softwarePeer;
        // When separate devices cannot commit atomically, establish fixed
        // refresh on the old adaptive route before enabling another CRTC.
        batch->fixedBeforeOtherDevices |= output->m_enabled && output->vrrTimingActive();
        auto item = std::make_unique<Prepared>();
        item->output = output;
        item->mode = change.mode;
        item->enabled = change.enabled;
        item->blanked = change.enabled && change.blanked;
        item->reservePrivateVrr = reservePrivate;
        item->requireSoftwareCursor = softwarePeer;
        item->secure = output->m_secureScanout;
        std::vector<PlaneContent> planes;
        if (change.enabled) {
            const base::Size size(change.mode.hdisplay, change.mode.vdisplay);
            if (size.isEmpty() || (!output->m_backend && !output->m_createTarget)
                || !device->createPropertyBlob(&change.mode, sizeof(change.mode), &item->blob))
                return false;
            // Mixed private transactions also take fresh images, so no retained
            // ordinary image can be compensated through a private timing fault.
            item->reuse = allowReuse && nativeGenerations.empty() && output->canReuseForMode(change);
            if (item->reuse) {
                // A non-owning copy; the old scanout frame must keep its FB
                // and GBM lock through the complete transaction.
                planes = output->m_scanoutFrame.planes;
                item->retained = ReuseIdentity {output->m_device, output->m_backend,
                                               output->m_renderer, output->m_target.get(),
                                               output->m_gbmSurface, output->m_scanout.get(),
                                               output->m_scanoutFrame.composited.get(),
                                               output->m_modeBlobId, output->m_nativeEpoch,
                                               output->m_frameCount,
                                               output->m_scanoutFrame.nativeSubmitStart,
                                               output->m_config.mode, planes.front()};
            } else {
                if (output->m_createTarget) {
                    item->target = output->m_createTarget(size);
                } else {
                    item->surface = output->createSurface(size);
                    if (!item->surface)
                        return false;
                    item->target = output->m_renderer->createTarget(item->surface, size);
                }
                if (!item->target
                    || !output->fillModesetBuffer(item->target.get(), size,
                                                  !item->blanked && !testOnly
                                                          && (!softwarePeer || output->ordinarySoftwareCursorReady())
                                                          && !((output->m_vrrPrivatePath || reservePrivate)
                                                               && item->secure)))
                    return false;
                if (output->m_createTarget) {
                    item->buffer = output->m_acquireBuffer();
                    if (!item->buffer)
                        return false;
                    item->buffer->primary.planeId = output->m_config.planeId;
                    item->buffer->primary.displayRect = base::Rect(size);
                } else {
                    item->buffer = output->acquireComposited(item->surface);
                    if (!item->buffer)
                        return report(output->m_transferUnavailable
                                              ? DrmCommitStatus::TransferUnavailable
                                              : DrmCommitStatus::PreparationFailed);
                }
                planes.push_back(item->buffer->primary);
            }
        }
        // A blocked session must clear the application planes here, or a DPMS
        // wake shows the previous session's frame.
        if (!change.enabled) {
            for (const DrmPlane &plane : output->m_config.planes) {
                PlaneContent disabled;
                disabled.planeId = plane.id;
                planes.push_back(std::move(disabled));
            }
        }
        auto request = output->m_scanout->buildRequest(
                planes, true, item->blob, !change.enabled, output->m_secureScanout);
        if ((reservePrivate || softwarePeer) && output->m_scanout->m_hardwareCursor) {
            // Normal modesets leave our legacy cursor alone. This first
            // private modeset explicitly detaches inherited cursor planes,
            // without changing the controller or dropping its cursor during
            // TEST_ONLY. With no hardware cursor they are already cleared.
            for (const auto *plane : output->m_scanout->m_cursorPlanes)
                output->m_scanout->addPlaneProperties(request, *plane, PlaneContent(), true);
        }
        batch->candidate.properties.insert(batch->candidate.properties.end(),
                                           request.properties.begin(), request.properties.end());
        item->previousEnabled = output->m_enabled;
        item->previousPending = !output->m_pendingFrame.planes.empty();
        const auto &previousOwner = item->previousPending ? output->m_pendingFrame : output->m_scanoutFrame;
        auto oldPlanes = previousOwner.planes;
        if (!item->previousEnabled) {
            // A failed earlier Off may still have native owners. A restored
            // disabled route explicitly detaches every assigned plane, even
            // the legacy cursor that was not in the ordinary active set.
            oldPlanes.clear();
            for (const auto &plane : output->m_config.planes) {
                PlaneContent disabled;
                disabled.planeId = plane.id;
                oldPlanes.push_back(std::move(disabled));
            }
        } else if (oldPlanes.empty() || !output->m_modeBlobId
                   || (output->m_secureScanout && (!previousOwner.secure
                       || previousOwner.secureGeneration != output->m_secureGeneration))) {
            // Lock may already be active while the screen still shows the
            // previous session. Do not re-install that untrusted image if a
            // later device rejects its modeset.
            batch->previousRestorable = false;
        }
        // Compensation restores the prior owned route and its last accepted
        // hint, not the property snapshot from another DRM master. An
        // inactive route always restores disabled with fixed refresh.
        const auto acceptedVrr = output->m_scanout->acceptedVrrHint();
        const bool previousVrr = item->previousEnabled && acceptedVrr && *acceptedVrr;
        const auto previous = output->m_scanout->buildRequest(oldPlanes, true, output->m_modeBlobId,
                                                              !item->previousEnabled,
                                                              output->m_secureScanout, previousVrr);
        batch->previous.properties.insert(batch->previous.properties.end(),
                                          previous.properties.begin(), previous.properties.end());
        prepared.push_back(std::move(item));
    }
    const auto identityMatches = [](const Prepared &item) {
        const auto *output = item.output;
        if (!item.retained || output->m_scanoutFrame.planes.size() != 1)
            return false;
        const auto &old = *item.retained;
        const auto &plane = output->m_scanoutFrame.planes.front();
        return output->m_device == old.device && output->m_backend == old.backend
                && output->m_renderer == old.renderer && output->m_target.get() == old.target
                && output->m_gbmSurface == old.surface && output->m_scanout.get() == old.scanout
                && output->m_scanoutFrame.composited.get() == old.owner
                && output->m_modeBlobId == old.blob && output->m_nativeEpoch == old.nativeEpoch
                && output->m_frameCount == old.frameCount
                && output->m_scanoutFrame.nativeSubmitStart == old.submitStart
                && sameNativeMode(output->m_config.mode, old.mode)
                && plane.planeId == old.primary.planeId
                && plane.framebufferId == old.primary.framebufferId
                && plane.format == old.primary.format && plane.modifier == old.primary.modifier
                && plane.sourceRect == old.primary.sourceRect && plane.displayRect == old.primary.displayRect;
    };
    const auto retainedValid = [&](const Prepared &item) {
        return identityMatches(item)
                && item.output->canReuseForMode({item.output, item.mode, item.enabled, item.blanked});
    };
    const auto valid = [&] {
        return routesValid() && std::all_of(prepared.begin(), prepared.end(), [&](const auto &item) {
            return !item->reuse || retainedValid(*item);
        }) && startupPolicyValid();
    };
    // Other outputs' preparation may have altered our retained image,
    // security policy, or pending frame demand. Recheck before the first
    // KMS request, before/after TEST_ONLY, and before every real commit.
    if (!valid()) {
        detail = "Retained mode image or display route changed during preparation";
        return report(DrmCommitStatus::Invalidated);
    }

    // An image prepared before a secure transition may not be installed on
    // the experimental output after its policy changed.
    const auto preparedValid = [&] {
        return valid() && std::all_of(prepared.begin(), prepared.end(), [](const auto &item) {
            return (!item->output->m_vrrPrivatePath && !item->reservePrivateVrr
                    && !item->requireSoftwareCursor) || item->secure == item->output->m_secureScanout;
        });
    };
    DrmCommitStatus outcome = DrmCommitStatus::Success;
    const auto allowFreshRetry = [&] {
        if (retryFresh && nativeGenerations.empty()
            && outcome == DrmCommitStatus::TestFailed && preparedValid()
            && std::any_of(prepared.begin(), prepared.end(), [](const auto &item) { return item->reuse; })
            && std::none_of(batches.begin(), batches.end(), [](const auto &batch) {
                   return batch->attempted;
               }))
            *retryFresh = true;
    };
    if (testOnly) {
        for (const auto &batch : batches) {
            device = batch->device;
            DrmCommitCoordinator coordinator(batch->device);
            outcome = coordinator.execute(batch->candidate, true, DRM_MODE_ATOMIC_ALLOW_MODESET,
                                          nullptr, preparedValid);
            if (outcome != DrmCommitStatus::Success)
                break;
        }
        allowFreshRetry();
        return report(outcome);
    }
    std::stable_sort(batches.begin(), batches.end(), [](const auto &a, const auto &b) {
        return a->fixedBeforeOtherDevices && !b->fixedBeforeOtherDevices;
    });
    std::vector<DrmDeviceTransaction> transactions;
    for (const auto &owned : batches) {
        auto *batch = owned.get();
        std::string key = std::to_string(transactions.size());
        for (const auto &change : configuration)
            if (change.output->m_device == batch->device && change.output->m_backend)
                key = change.output->m_backend->devicePath();
        transactions.push_back({key,
                             [&, batch] {
                                 device = batch->device;
                                 DrmCommitCoordinator coordinator(batch->device);
                                 outcome = coordinator.execute(batch->candidate, true,
                                                               DRM_MODE_ATOMIC_ALLOW_MODESET,
                                                               nullptr, preparedValid);
                                 return outcome == DrmCommitStatus::Success;
                             },
                             [&, batch] {
                                 device = batch->device;
                                 if (!preparedValid()) {
                                     outcome = DrmCommitStatus::Invalidated;
                                     return false;
                                 }
                                 batch->attempted = true;
                                 std::vector<DrmOutput *> darkBefore;
                                 for (const auto &item : prepared)
                                     if (item->output->m_device == batch->device && item->enabled
                                         && item->output->m_vrrPrivatePath
                                         && item->output->verifiedPrivateDark()) {
                                         item->output->m_vrrNativeDark = false;
                                         darkBefore.push_back(item->output);
                                     }
                                 batch->committed = batch->device->atomicCommit(
                                         batch->candidate, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 if (batch->committed) {
                                     // A successful ordinary On consumes pristine admission
                                     // even if a later device fails and this one is restored
                                     // to the preceding (possibly dark) configuration.
                                     for (const auto &item : prepared)
                                         if (item->output->m_device == batch->device && item->enabled
                                             && !item->output->m_vrrPrivatePath && !item->reservePrivateVrr)
                                             item->output->m_ordinaryNativeEverUsed = true;
                                 } else {
                                     // Atomic rejection did not replace the old dark
                                     // route; still require the same session authority.
                                     for (auto *output : darkBefore)
                                         if (output->m_sessionActive && output->m_sessionActive()
                                             && output->m_vrrAuthorityEpoch == authorityGenerations.at(output))
                                             output->m_vrrNativeDark = true;
                                     outcome = DrmCommitStatus::CommitFailed;
                                 }
                                 return batch->committed;
                             },
                             [&, batch] {
                                 if (batch->privateExperiment || !batch->previousRestorable)
                                     return false; // Never restore an untrusted/private image or timing hint.
                                 // A previously accepted retained candidate must not
                                 // reinstall its old image after security, capture,
                                 // ownership or session eligibility was lost.
                                 const bool hasReuse = std::any_of(prepared.begin(), prepared.end(),
                                         [&](const auto &item) {
                                             return item->reuse && item->output->m_device == batch->device;
                                         });
                                 if (hasReuse && (!routesValid(true)
                                     || !std::all_of(prepared.begin(), prepared.end(), [&](const auto &item) {
                                            return !item->reuse || item->output->m_device != batch->device
                                                    || retainedValid(*item);
                                        })))
                                     return false;
                                 // A changed startup policy alone permits restoration;
                                 // a changed native/secure route does not. Recheck
                                 // after every retained-image callback, immediately
                                 // before the real compensation, even for a fresh FB.
                                 if (!routesValid(true))
                                     return false;
                                 batch->restored = batch->device->atomicCommit(
                                         batch->previous, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 return batch->restored;
                             }});
    }
    const auto committed = DrmMultiDeviceCommitCoordinator::run(transactions, 0, [&] {
        return preparedValid() ? 0 : 1;
    });
    // A successful native modeset (including compensation) can reset cursor
    // placement. An actually restored timing also needs a new sequence epoch.
    std::vector<std::pair<DrmOutput *, uint64_t>> discarded;
    std::vector<DrmOutput *> privateSecurityRecovery;
    struct RetiredNative {
        DrmOutput *output;
        SubmittedFrame pending, scanout;
        std::optional<QueuedFrame> queued;
        std::map<uint64_t, std::unique_ptr<FlipEvent>> events;
        std::unique_ptr<render::EglRenderTarget> target;
        gbm_surface *surface = nullptr;
        uint32_t blob = 0;
    };
    std::vector<RetiredNative> retiredNative;
    std::vector<DrmOutput *> fifoInvalidated;
    bool retainedStateInvalidated = false;
    for (const auto &item : prepared) {
        auto *output = item->output;
        auto *batch = batchFor(output->m_device);
        if (batch->committed && output->invalidateFifoPacing(false))
            fifoInvalidated.push_back(output);
        if (batch->committed && output->m_cursor)
            output->m_cursor->invalidatePosition();
        if (!batch->committed || !batch->restored)
            continue;
        const bool sameRetainedImage = !item->reuse || retainedValid(*item);
        output->resetNativeSequenceEpoch();
        output->m_presentations.discontinuity();
        output->m_wakeup.stop();
        output->m_scheduler.suspend();
        output->m_flipTimeout.stop();
        output->cancelPresentationDeadlines();
        output->m_ordinaryDeferredFrame.reset();

        // The compensating blocking commit already established the exact
        // previous image. Old page-flip cookies cannot complete an image in
        // this new timing epoch. Publish the compensated owner and keep all
        // retired leases local until every device's actual state is installed.
        for (const auto frame : output->takeOutstandingContentFrames())
            discarded.push_back({output, frame});
        auto &retired = retiredNative.emplace_back(RetiredNative {output});
        retired.queued = std::exchange(output->m_queuedFrame, std::nullopt);
        retired.events = std::exchange(output->m_events, {});
        if (!item->previousEnabled) {
            retired.pending = std::exchange(output->m_pendingFrame, SubmittedFrame());
            retired.scanout = std::exchange(output->m_scanoutFrame, SubmittedFrame());
        } else if (item->previousPending) {
            retired.scanout = std::exchange(output->m_scanoutFrame,
                                             std::exchange(output->m_pendingFrame, SubmittedFrame()));
        } else {
            retired.pending = std::exchange(output->m_pendingFrame, SubmittedFrame());
        }
        output->m_bufferFrame = 0;
        output->m_enabled = item->previousEnabled;
        output->m_lastPresentedSecure = false;
        output->m_ordinaryNativeOwned = item->previousEnabled;
        output->m_ordinaryNativeDark = false;
        output->m_scanout->m_activePlanes.clear();
        bool confirmed = sameRetainedImage && witnessMatches(output, 1);
        if (!item->previousEnabled) {
            if (output->m_cursor)
                output->m_cursor->resetAfterAtomicOff();
            output->m_ordinaryNativeDark = confirmed
                    && output->checkAssignedCursorPlanes(CursorPlaneCheck::AllDetached, false, false)
                    && output->m_sessionActive && output->m_sessionActive()
                    && witnessMatches(output, 1);
            output->m_ordinaryDarkAuthority = output->m_vrrAuthorityEpoch;
            confirmed = output->m_ordinaryNativeDark;
        } else {
            for (const auto &plane : output->m_scanoutFrame.planes)
                if (plane.planeId)
                    output->m_scanout->m_activePlanes.push_back(plane.planeId);
            output->m_scanoutFrame.acceptedFrame = 0; // no synthetic presentation
            output->m_scanoutFrame.acceptedNativeEpoch = output->m_nativeEpoch;
            output->m_scanoutFrame.authorityEpoch = nativeWitnesses.at(output).authority;
            output->m_scanoutFrame.secureGeneration = nativeWitnesses.at(output).security;
            output->m_scanoutFrame.nativeConfirmed = confirmed;
            output->m_scanoutFrame.secure &= confirmed;
            output->m_lastPresentedSecure = output->m_scanoutFrame.secure;
            output->rebaseRetainedMode(confirmed && !output->m_blanked);
        }
        if (confirmed) {
            output->m_scanout->recordFixedRefresh();
        } else {
            output->m_scanout->m_acceptedVrrHint.reset();
            if (item->previousEnabled)
                output->requestOrdinaryRecovery(item->previousEnabled);
            retainedStateInvalidated = true;
        }
    }
    const auto notifyFifoInvalidations = [&] {
        for (auto *output : fifoInvalidated)
            output->fifoPacingAvailabilityChanged();
    };
    if (!committed.succeeded) {
        detail = committed.failedDevice + ": " + committed.message;
        CF_WARNING(cfDrm) << detail;
        if (outcome == DrmCommitStatus::Success)
            outcome = DrmCommitStatus::Invalidated;
        for (const auto &batch : batches)
            if (batch->committed && !batch->restored)
                outcome = DrmCommitStatus::RollbackFailed;
        if (retainedStateInvalidated)
            outcome = DrmCommitStatus::RollbackFailed;
        if (outcome != DrmCommitStatus::RollbackFailed)
            allowFreshRetry();
    }
    for (auto &item : prepared) {
        auto *output = item->output;
        auto *batch = batchFor(output->m_device);
        if (!committed.succeeded && (!batch->committed || batch->restored))
            continue;
        if (item->reservePrivateVrr)
            output->adoptPrivateVrrReservation(); // a native private image now belongs to us
        if (item->reuse) {
            // All devices accepted, or this one kept its candidate after
            // failed compensation. Never retire the retained compositor FB.
            const bool confirmed = identityMatches(*item);
            output->resetNativeSequenceEpoch();
            output->m_presentations.discontinuity();
            if (!confirmed || !witnessMatches(output, 1)) {
                output->m_scanoutFrame.nativeConfirmed = false;
                output->m_scanout->m_acceptedVrrHint.reset();
                output->requestOrdinaryRecovery(item->enabled);
                output->m_wakeup.stop();
                output->m_scheduler.suspend();
                outcome = DrmCommitStatus::RollbackFailed;
                continue;
            }
            output->destroyModeBlob();
            output->m_modeBlobId = std::exchange(item->blob, 0);
            output->m_config.mode = item->mode;
            output->m_scanout->m_config.modeSize = output->size();
            output->m_scanoutFrame.nativeConfirmed = committed.succeeded;
            output->m_scanoutFrame.acceptedNativeEpoch = output->m_nativeEpoch;
            output->m_scanoutFrame.authorityEpoch = output->m_vrrAuthorityEpoch;
            output->m_scanoutFrame.secureGeneration = output->m_secureGeneration;
            output->m_ordinaryNativeOwned = true;
            output->m_ordinaryNativeDark = false;
            if (committed.succeeded)
                output->m_scanout->recordFixedRefresh();
            else
                output->m_scanout->m_acceptedVrrHint.reset(); // Native recovery is required.
            output->rebaseRetainedMode(committed.succeeded);
            continue;
        }
        output->resetNativeSequenceEpoch();
        output->m_presentations.discontinuity();
        output->m_wakeup.stop();
        output->m_scheduler.suspend();
        const auto privateAuthorityChanged = [&] {
            if (!output->m_vrrPrivatePath)
                return false;
            const bool active = output->m_sessionActive && output->m_sessionActive();
            // Session/property callbacks can latch authority loss on a
            // different CRTC of this device without touching our own epoch.
            return !active || *output->m_vrrDeviceAuthorityFault || output->m_retiring
                    || (output->m_backend && epochs.at(output->m_backend) != output->m_backend->topologyEpoch())
                    || secureGenerations.at(output) != output->m_secureGeneration
                    || authorityGenerations.at(output) != output->m_vrrAuthorityEpoch
                    || nativeGenerations.at(output) + 1 != output->m_nativeEpoch
                    || output->m_vrrRecoveryRequested;
        };
        bool securityChanged = item->enabled && privateAuthorityChanged();
        const auto peerAuthorityChanged = [&] {
            if (!item->requireSoftwareCursor)
                return false;
            const bool active = output->m_sessionActive && output->m_sessionActive();
            return !active || !output->ordinaryPeerDeviceAuthorityCurrent() || output->m_retiring
                    || (output->m_backend && epochs.at(output->m_backend) != output->m_backend->topologyEpoch())
                    || secureGenerations.at(output) != output->m_secureGeneration
                    || authorityGenerations.at(output) != output->m_vrrAuthorityEpoch
                    || nativeGenerations.at(output) + 1 != output->m_nativeEpoch;
        };
        if (item->requireSoftwareCursor) {
            output->m_peerSoftwareCursor = true;
            output->m_peerCursorCleared = false;
            output->m_scanout->setHardwareCursor(false);
            // The blocking modeset was accepted. Read back the complete
            // assigned cursor inventory before any scene cursor is used.
            const bool cleared = committed.succeeded && !peerAuthorityChanged()
                    && output->checkAssignedCursorPlanes(CursorPlaneCheck::CursorDetached, false)
                    && !peerAuthorityChanged();
            output->m_peerCursorCleared = cleared;
            if (cleared)
                output->m_peerCursorDeviceFault = *output->m_vrrDeviceAuthorityFault;
            output->m_peerCursorNativeEpoch = output->m_nativeEpoch;
            output->m_peerCursorAuthorityEpoch = output->m_vrrAuthorityEpoch;
            output->m_peerCursorTopologyEpoch = output->m_backend ? output->m_backend->topologyEpoch() : 0;
            if (!cleared)
                outcome = DrmCommitStatus::RollbackFailed;
        }
        if (output->m_vrrPrivatePath) {
            // The candidate was accepted blocking. Only now retire older
            // events and native locks, and reset the timing epoch.
            output->retireVrrEvents();
            output->resetVrrEpoch(committed.succeeded);
            output->m_vrrRecoveryRequested = false;
            if (!securityChanged)
                output->m_vrrSecureRecoveryRequested = false;
            const auto authority = authorityGenerations.at(output);
            const bool darkDeviceFault = *output->m_vrrDeviceAuthorityFault;
            const bool cleared = output->recordPrivateCursorClear(authority, !item->enabled)
                    && darkDeviceFault == *output->m_vrrDeviceAuthorityFault;
            output->m_vrrNativeDark = !item->enabled && cleared;
            output->m_vrrDarkEpoch = authority;
            output->m_vrrDarkDeviceFault = darkDeviceFault;
            if (item->enabled && !cleared) {
                securityChanged = true; // Do not display an unproved private cursor route.
                outcome = DrmCommitStatus::RollbackFailed;
            }
            output->m_vrrRecoveryBlocked = (!committed.succeeded && item->enabled && !securityChanged)
                    || (!item->enabled && !output->m_vrrNativeDark);
            if (!committed.succeeded || output->m_vrrRecoveryBlocked)
                output->latchVrrFault();
            if (securityChanged) {
                privateSecurityRecovery.push_back(output);
                outcome = DrmCommitStatus::RollbackFailed;
            }
        }
        // Move the complete old ownership out of the live route. Keep it
        // (and the old GBM allocation) until all accepted outputs have their
        // new state installed. Neither release nor presentation callbacks
        // may observe an accepted transaction without its new owner.
        for (const auto frame : output->takeOutstandingContentFrames())
            discarded.push_back({output, frame});
        retiredNative.push_back({output,
                std::exchange(output->m_pendingFrame, SubmittedFrame()),
                std::exchange(output->m_scanoutFrame, SubmittedFrame()),
                std::exchange(output->m_queuedFrame, std::nullopt),
                std::exchange(output->m_events, {})});
        auto &retired = retiredNative.back();
        output->m_flipTimeout.stop();
        output->cancelPresentationDeadlines();
        output->m_ordinaryDeferredFrame.reset();
        output->m_bufferFrame = 0;
        retired.blob = std::exchange(output->m_modeBlobId, 0);
        output->m_enabled = item->enabled;
        output->m_blanked = item->blanked;
        output->m_lastPresentedSecure = false;
        if (!output->m_vrrPrivatePath) {
            output->m_ordinaryNativeOwned = item->enabled;
            output->m_ordinaryNativeDark = !item->enabled
                    && output->checkAssignedCursorPlanes(CursorPlaneCheck::AllDetached, false, false)
                    && output->m_sessionActive && output->m_sessionActive()
                    && witnessMatches(output, 1);
            output->m_ordinaryDarkAuthority = output->m_vrrAuthorityEpoch;
            if (!item->enabled && !output->m_ordinaryNativeDark)
                outcome = DrmCommitStatus::RollbackFailed;
            if (!item->enabled && output->m_cursor)
                output->m_cursor->resetAfterAtomicOff();
        }
        output->m_scanout->m_activePlanes.clear();
        if (committed.succeeded && (!output->m_vrrPrivatePath || item->enabled
                                    || output->verifiedPrivateDark()))
            output->m_scanout->recordFixedRefresh();
        else
            output->m_scanout->m_acceptedVrrHint.reset(); // Native recovery is required.
        if (!item->enabled) {
            if (output->m_vrrPrivatePath && !output->verifiedPrivateDark()) {
                output->m_vrrRecoveryBlocked = true;
                output->latchVrrFault();
                output->m_scanout->m_acceptedVrrHint.reset();
                outcome = DrmCommitStatus::RollbackFailed;
            } else if (output->m_vrrPrivatePath && committed.succeeded
                       && output->m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed) {
                output->m_scheduler.establishFixedTiming();
            }
            continue;
        }
        retired.target = std::move(output->m_target);
        retired.surface = std::exchange(output->m_gbmSurface, nullptr);
        output->m_gbmSurface = std::exchange(item->surface, nullptr);
        output->m_target = std::move(item->target);
        output->m_targetLinearBuffers = output->m_linearBuffers;
        output->m_targetFormat = output->m_backend ? output->m_backend->format() : 0;
        output->m_modeBlobId = std::exchange(item->blob, 0);
        output->m_config.mode = item->mode;
        output->m_scanout->m_config.modeSize = output->size();
        output->m_scanout->m_activePlanes = {output->m_config.planeId};
        output->m_scanout->m_colorPending = false;
        output->m_scanoutFrame.planes = {item->buffer->primary};
        output->m_scanoutFrame.composited = std::move(item->buffer);
        output->m_scanoutFrame.acceptedNativeEpoch = output->m_nativeEpoch;
        output->m_scanoutFrame.authorityEpoch = nativeWitnesses.at(output).authority;
        output->m_scanoutFrame.secureGeneration = nativeWitnesses.at(output).security;
        output->m_scanoutFrame.nativeConfirmed = committed.succeeded
                && (!output->m_vrrPrivatePath || (!securityChanged && output->privateCursorClearKnown()
                                                  && !*output->m_vrrDeviceAuthorityFault))
                && (!item->requireSoftwareCursor || output->ordinarySoftwareCursorReady());
        // Releasing the previous target/FB can run callbacks. The accepted
        // candidate is now owned; recover it if authority changed even after
        // the coordinator's last validation.
        if (item->enabled && privateAuthorityChanged() && !securityChanged) {
            securityChanged = true;
            output->m_scanoutFrame.nativeConfirmed = false;
            output->m_vrrRecoveryBlocked = false;
            output->latchVrrFault();
            privateSecurityRecovery.push_back(output);
            outcome = DrmCommitStatus::RollbackFailed;
        }
        if (!output->m_vrrPrivatePath && !witnessMatches(output, 1)) {
            output->m_scanoutFrame.nativeConfirmed = false;
            output->requestOrdinaryRecovery(item->enabled);
            securityChanged = true;
            outcome = DrmCommitStatus::RollbackFailed;
        }
        if (item->requireSoftwareCursor && peerAuthorityChanged()) {
            output->m_peerCursorCleared = false;
            output->m_scanoutFrame.nativeConfirmed = false;
            outcome = DrmCommitStatus::RollbackFailed;
        }
        output->m_scanoutFrame.secure =
                !securityChanged && output->m_secureScanout && isSecureConfiguration(output->m_scanoutFrame.planes)
                && (!authority || (committed.succeeded && item->secure))
                && (!output->m_vrrPrivatePath || (committed.succeeded && item->secure && !securityChanged
                                                  && !*output->m_vrrDeviceAuthorityFault))
                && (!item->requireSoftwareCursor
                    || (committed.succeeded && item->secure && !peerAuthorityChanged()
                        && output->ordinarySoftwareCursorReady()));
        output->m_lastPresentedSecure = output->m_scanoutFrame.secure;
        output->m_scheduler.setPeriod(framePeriod(output->pacingRate()));
        if (output->m_vrrPrivatePath && committed.succeeded && !securityChanged
            && output->m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed)
            output->m_scheduler.establishFixedTiming();
        if (committed.succeeded && !item->blanked && !securityChanged
            && (!output->m_vrrPrivatePath || !*output->m_vrrDeviceAuthorityFault)
            && (!item->requireSoftwareCursor || output->ordinarySoftwareCursorReady())) {
            output->m_scheduler.resume();
            output->m_forceFrame = true;
            output->scheduleFrame(Reason::Scene);
        }
    }
    // Installation of a different route can itself run callbacks and latch
    // a shared device fault after this route was installed. Recheck all
    // accepted enabled owners before any observer sees the transaction.
    for (const auto &item : prepared) {
        auto *output = item->output;
        const auto *batch = batchFor(output->m_device);
        if (!item->enabled || !batch->committed || batch->restored)
            continue;
        const bool privateLost = output->m_vrrPrivatePath && *output->m_vrrDeviceAuthorityFault;
        const bool peerLost = item->requireSoftwareCursor && !output->ordinaryPeerDeviceAuthorityCurrent();
        if (!privateLost && !peerLost)
            continue;
        output->m_scanoutFrame.nativeConfirmed = false;
        output->m_scanoutFrame.secure = false;
        output->m_lastPresentedSecure = false;
        output->m_wakeup.stop();
        output->m_scheduler.suspend();
        if (peerLost)
            output->m_peerCursorCleared = false;
        if (privateLost && !output->m_vrrRecoveryBlocked
            && std::find(privateSecurityRecovery.begin(), privateSecurityRecovery.end(), output)
                    == privateSecurityRecovery.end())
            privateSecurityRecovery.push_back(output);
        outcome = DrmCommitStatus::RollbackFailed;
    }
    for (auto &retired : retiredNative) {
        auto *output = retired.output;
        output->clearAcceptedScene();
        for (auto &event : retired.events)
            output->retireEvent(std::move(event.second));
        output->retire(retired.pending, {});
        output->retire(retired.scanout, {});
        if (retired.queued)
            output->retire(retired.queued->submitted, {});
        if (retired.target)
            output->m_renderer->releaseTarget(retired.target.get());
        retired.target.reset();
        if (retired.surface)
            gbm_surface_destroy(retired.surface);
        if (retired.blob)
            output->m_device->destroyPropertyBlob(retired.blob);
    }
    // Old-buffer observers can revoke an installed owner's authority.
    // All outputs remain guarded until configuration settlement.
    for (const auto &item : prepared) {
        auto *output = item->output;
        const auto *batch = batchFor(output->m_device);
        const bool enabled = batch->restored ? item->previousEnabled : item->enabled;
        if (!enabled || !batch->committed)
            continue;
        const auto &witness = nativeWitnesses.at(output);
        const bool authorityChanged = output->m_vrrAuthorityEpoch != witness.authority
                || output->m_secureGeneration != witness.security
                || (output->m_backend && output->m_backend->topologyEpoch() != epochs.at(output->m_backend));
        const bool privateLost = output->m_vrrPrivatePath
                && (authorityChanged || *output->m_vrrDeviceAuthorityFault
                    || output->m_vrrRecoveryRequested);
        const bool ordinaryLost = !output->m_vrrPrivatePath
                && (authorityChanged || output->m_ordinaryRecoveryRequested);
        if (privateLost || ordinaryLost) {
            output->m_scanoutFrame.secure = false;
            output->m_scanoutFrame.nativeConfirmed = false;
            output->m_lastPresentedSecure = false;
            outcome = DrmCommitStatus::RollbackFailed;
        }
        if (privateLost && !output->m_vrrRecoveryBlocked
            && std::ranges::find(privateSecurityRecovery, output) == privateSecurityRecovery.end())
            privateSecurityRecovery.push_back(output);
        if (ordinaryLost)
            output->requestOrdinaryRecovery(enabled);
    }
    // All native ownership is now recorded, even for an accepted candidate
    // whose authority was lost. Darken that exact owned route before observers
    // or old feedback callbacks can see it.
    for (auto *output : privateSecurityRecovery)
        output->recoverVrr();
    // Observers must see every route updated before any completion notification.
    notifyFifoInvalidations();
    for (const auto &[output, frame] : discarded) {
        output->m_presentations.abandon(frame);
        output->frameDiscarded(frame);
    }
    return report(outcome);
}

bool DrmOutput::fillModesetBuffer(render::EglRenderTarget *target, const base::Size &size,
                                  bool copyScanout)
{
    // The CRTC's current frame carries over into the new mode; a blocked
    // session stays black.
    render::DmaBufAttributes current;
    const bool copy = copyScanout && (!m_secureScanout || m_carryOverWhileSecure)
            && m_device->exportCrtcFramebuffer(m_config.crtcId, &current) && current.size == size;
    if (copy)
        m_renderer->setOutputContext({m_config.name, base::Rect(size), size, 1, 0, 0});
    ++m_gpuOutputBegins;
    if (!m_renderer->beginFrame(target))
        return false;
    ++m_gpuRenderPasses;
    m_renderer->clear({0, 0, 0, 1});
    // Imported once the target is current, and kept until the frame has ended.
    std::shared_ptr<render::Texture> texture = copy ? m_renderer->importDmaBuf(current) : nullptr;
    const base::Rect viewport(size);
    if (texture && m_keepCarriedFrame) {
        // A copy, not the import: the other master may still draw into its buffer.
        m_renderer->renderToTexture(m_carriedFrame, viewport, [&] {
            m_renderer->drawTexture(texture.get(), viewport, 1.0f);
        });
        if (m_carriedFrame)
            m_carriedFrame->label = "carried frame";
    }
    if (texture)
        m_renderer->drawTexture(texture.get(), viewport, 1.0f);
    const bool swapped = m_renderer->endFrame();
    if (swapped)
        ++m_gpuSwaps;
    return swapped;
}

bool DrmOutput::createModeBlob()
{
    destroyModeBlob();
    if (!m_device->createPropertyBlob(&m_config.mode, sizeof(m_config.mode), &m_modeBlobId)) {
        CF_CRITICAL(cfDrm) << "Failed to create the mode property blob";
        return false;
    }
    return true;
}

void DrmOutput::destroyModeBlob()
{
    if (m_modeBlobId) {
        m_device->destroyPropertyBlob(m_modeBlobId);
        m_modeBlobId = 0;
    }
}

bool DrmOutput::enable()
{
    if (m_vrrPrivatePath && *m_vrrDeviceAuthorityFault)
        return false;
    if (nativeFrameTransactionActive())
        return false;
    auto frameGuard = std::make_unique<NativeBusyGuard>(*this);
    if (m_vrrRecoveryBlocked || (m_vrrPrivatePath
        && m_scheduler.timingMode() == render::OutputScheduler::TimingMode::RecoveryRequired))
        return false;
    if (m_enabled)
        return true;
    if (!m_target || m_target->requiresRecreation()
        || !m_renderer || !m_scanout || !m_acquireBuffer || !createModeBlob())
        return false;
    if (!m_pendingFrame.planes.empty() || !m_scanoutFrame.planes.empty()) {
        if (m_vrrPrivatePath)
            return false; // Private owners can resume only after verified native off.
        // Resume without requiring a third GBM buffer while both old frames may
        // still be held. A blocking modeset first establishes known scanout.
        const bool keepPending = !m_pendingFrame.planes.empty();
        SubmittedFrame &retained = keepPending ? m_pendingFrame : m_scanoutFrame;
        m_scheduler.resume();
        const auto frame = m_scheduler.begin();
        const auto generation = m_secureGeneration;
        // A resumed logical route must never relight stale unsecure
        // content while a lock is active.
        if (m_secureScanout && (!retained.secure || retained.secureGeneration != generation)) {
            m_scheduler.suspend();
            return false;
        }
        const auto topology = m_backend ? m_backend->topologyEpoch() : 0;
        // Mastership may have changed while preserving our old buffer
        // leases. Prove the plane assignment before carrying any old FB.
        auto accepted = frame && checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach, false, false)
                ? commit(retained.planes, true, frame, false, generation, topology) : std::nullopt;
        if (!accepted) {
            m_scheduler.suspend();
            frameGuard.reset();
            settleOrdinaryRecovery();
            drainOrdinaryFlips();
            return false;
        }
        auto previous = keepPending ? std::exchange(m_scanoutFrame, std::move(m_pendingFrame))
                                    : SubmittedFrame();
        if (keepPending)
            m_pendingFrame = SubmittedFrame();
        installAccepted(m_scanoutFrame, std::move(*accepted));
        m_bufferFrame = 0;
        m_scanoutFrame.nativeConfirmed = true; // Accepted blocking resume modeset.
        m_enabled = true;
        m_presentations.submitted(frame, m_scanoutFrame.presentation);
        retire(previous, {});
        frameGuard.reset();
        if (m_ordinaryRecoveryRequested) {
            settleOrdinaryRecovery();
            return false;
        }
        m_outstanding.push_back(frame);
        m_scheduler.submitted(frame);
        scheduleFrame(Reason::Resume);
        CF_INFO(cfDrm) << "Output resumed with retained scanout:" << m_config.name;
        drainOrdinaryFlips();
        return true;
    }
    m_enabled = true;
    m_scheduler.resume();
    const auto frame = m_scheduler.begin();
    bool targetUnavailable = false;
    const bool rendered = frame && renderFrame(frame, true, targetUnavailable);
    frameGuard.reset(); // The accepted owner, if any, is now recorded.
    if (!rendered) {
        if (m_ordinaryRecoveryRequested) {
            m_scheduler.suspend();
            settleOrdinaryRecovery();
            return false;
        }
        if (m_vrrRecoveryRequested
            || (m_vrrPrivatePath && ((m_target && m_target->requiresRecreation())
                    || m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed))) {
            // Even an unsubmitted draw failure may have advanced scene/EGL
            // history. Nonfixed timing cannot use the ordinary fixed retry.
            // Target-only failures are not timing faults, but an independent
            // native recovery request MUST retain its own fault semantics.
            recoverVrr(m_vrrRecoveryRequested || !targetUnavailable);
            return false;
        }
        if (frame)
            frameDiscarded(frame);
        std::erase(m_outstanding, frame);
        m_enabled = false;
        m_scheduler.suspend();
        if (!m_vrrPrivatePath)
            drainOrdinaryFlips();
        return false;
    }
    const bool submitted = m_scheduler.submitted(frame);
    if (m_vrrPrivatePath && (m_vrrRecoveryRequested || !submitted)) {
        recoverVrr();
        return false;
    }
    if (!notifyVrrSubmission(frame, true) || !notifyOrdinarySubmission(frame, true)) {
        settleOrdinaryRecovery();
        if (!m_vrrPrivatePath && !m_ordinaryRecoveryRequested)
            drainOrdinaryFlips();
        return false;
    }
    if (!m_vrrPrivatePath
        || std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end())
        frameDrawn(frame, aimedNs());
    CF_INFO(cfDrm) << "Output enabled:" << m_config.name;
    if (!m_vrrPrivatePath)
        drainOrdinaryFlips();
    return true;
}

bool DrmOutput::retireForReprobe(bool connectorExists, bool keepRoute)
{
    if (nativeFrameTransactionActive())
        return false; // The caller/reprobe retries after the native owner is installed.
    NativeBusyGuard nativeBusy(*this);
    m_retiring = true;
    m_vrrLocalResume.reset();
    invalidateFifoPacing();
    m_wakeup.stop();
    m_flipTimeout.stop();
    m_scheduler.suspend();
    if (!m_sessionActive || !m_sessionActive()) {
        if (m_vrrPrivatePath) {
            invalidateVrrNativeAuthority();
            m_vrrRecoveryBlocked = true;
            latchVrrDeviceAuthorityFault();
        } else {
            invalidateNativeAuthority();
        }
        return false;
    }
    // We may leave a former master's unowned image on screen. Our own
    // framebuffer must have a positive retirement proof before releasing
    // its GBM/client lease, even if the new allocation will reuse the CRTC.
    const bool keepUnowned = keepRoute && connectorExists && !hasUnconfirmedNativeScanout()
            && (!m_enabled || !m_config.crtcProperties.id("VRR_ENABLED") || acceptedVrrHint() == false);
    if (m_vrrPrivatePath) {
        if (!verifyPrivateOff(connectorExists)) {
            m_vrrRecoveryBlocked = true;
            m_lastPresentedSecure = false;
            latchVrrDeviceAuthorityFault();
            return false;
        }
    } else if (m_scanout && !keepUnowned && !verifyOrdinaryOff(connectorExists)) {
        m_lastPresentedSecure = false;
        return false;
    }
    m_enabled = false;
    resetNativeSequenceEpoch();
    std::vector<uint64_t> privateDiscarded;
    if (m_vrrPrivatePath) {
        retireVrrEvents();
        resetVrrEpoch(false);
        privateDiscarded = dropOutstandingFrames();
    } else {
        for (const uint64_t frame : dropOutstandingFrames())
            frameDiscarded(frame);
    }
    clearAcceptedScene();
    releaseScanoutBuffers();
    m_bufferFrame = 0;
    destroyModeBlob();
    m_presentations.abandon();
    m_prepareCallback = {};
    m_scanoutMetadataCallback = {};
    m_renderCallback = {};
    m_beginFrameCallback = {};
    m_scanoutPlanner = {};
    m_cursorPlanQuery = {};
    m_modeReuseVeto = {};
    m_acceptedSceneFactory = {};
    m_vrrRouteQuery = {};
    setVrrLocalResumeQuery({});
    presentationSubmitted = {};
    for (const auto frame : privateDiscarded)
        frameDiscarded(frame);
    return m_vrrPrivatePath ? verifiedPrivateDark() : (keepUnowned || m_ordinaryNativeDark);
}

bool DrmOutput::verifyOrdinaryOff(bool connectorExists)
{
    if (!m_scanout || !m_sessionActive || !m_sessionActive())
        return false;
    if (m_ordinaryNativeDark && m_ordinaryDarkAuthority == m_vrrAuthorityEpoch)
        return true;
    const auto authority = m_vrrAuthorityEpoch;
    const auto generation = m_nativeEpoch;
    if (!checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach, false, false)
        || !m_sessionActive || !m_sessionActive()
        || authority != m_vrrAuthorityEpoch || generation != m_nativeEpoch)
        return false;
    // Explicitly detach every assigned plane (including the legacy cursor)
    // together with this CRTC; no peer route is in this blocking request.
    std::vector<PlaneContent> planes;
    for (const auto &plane : m_config.planes) {
        PlaneContent disabled;
        disabled.planeId = plane.id;
        planes.push_back(std::move(disabled));
    }
    auto request = m_scanout->buildRequest(planes, true, 0, true);
    if (!connectorExists)
        std::erase_if(request.properties, [this](const auto &property) {
            return property.objectId == m_config.connectorId;
        });
    if (!m_device->atomicCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
        return false;
    m_scanout->m_activePlanes.clear();
    m_scanout->recordFixedRefresh();
    m_ordinaryNativeOwned = false;
    if (m_cursor)
        m_cursor->resetAfterAtomicOff();
    // Atomic Off accepted proves the former owned buffers can retire.
    // A later authority loss invalidates darkness for acknowledgement.
    m_ordinaryNativeDark = checkAssignedCursorPlanes(CursorPlaneCheck::AllDetached, false, false)
            && m_sessionActive && m_sessionActive()
            && authority == m_vrrAuthorityEpoch && generation == m_nativeEpoch;
    m_ordinaryDarkAuthority = authority;
    if (!m_ordinaryNativeDark)
        m_scanout->m_acceptedVrrHint.reset();
    return true;
}

void DrmOutput::requestOrdinaryRecovery(bool resume)
{
    // Explicit disable always wins over an earlier timeout's automatic
    // resume request. Reentrant callers must not release uninstalled owners.
    if (!m_ordinaryRecoveryRequested)
        m_ordinaryRecoveryResume = resume;
    else
        m_ordinaryRecoveryResume &= resume;
    m_ordinaryRecoveryRequested = true;
    m_lastPresentedSecure = false;
    m_wakeup.stop();
}

void DrmOutput::settleOrdinaryRecovery()
{
    if (m_vrrPrivatePath || !m_ordinaryRecoveryRequested || m_ordinaryRecoveryPosted
        || nativeFrameTransactionActive())
        return;
    m_ordinaryRecoveryPosted = true;
    core::mainLoop()->post([weak = weakPtr()] {
        auto *output = weak.get();
        if (!output)
            return;
        output->m_ordinaryRecoveryPosted = false;
        if (!output->nativeFrameTransactionActive() && output->m_ordinaryRecoveryRequested)
            output->recoverOrdinary();
    });
}

void DrmOutput::recoverOrdinary()
{
    if (m_vrrPrivatePath || nativeFrameTransactionActive() || !m_ordinaryRecoveryRequested)
        return;
    const auto weak = weakPtr();
    auto busy = std::make_unique<NativeBusyGuard>(*this);
    const bool resume = std::exchange(m_ordinaryRecoveryResume, false) && m_enabled && !m_blanked;
    m_ordinaryRecoveryRequested = false;
    const auto authority = m_vrrAuthorityEpoch;
    const auto secure = m_secureGeneration;
    const auto topology = m_backend ? m_backend->topologyEpoch() : 0;
    m_wakeup.stop();
    m_flipTimeout.stop();
    m_scheduler.suspend();
    invalidateFifoPacing();
    resetNativeSequenceEpoch();
    const auto epoch = m_nativeEpoch;
    auto events = std::exchange(m_events, {});
    for (auto &entry : events)
        retireEvent(std::move(entry.second));
    const auto discarded = dropOutstandingFrames();
    const bool owned = hasUnconfirmedNativeScanout();
    const bool off = (m_enabled || owned) ? verifyOrdinaryOff() : m_ordinaryNativeDark;
    m_enabled = false;
    m_lastPresentedSecure = false;
    if (off) {
        clearAcceptedScene();
        releaseScanoutBuffers();
        m_forceFrame = true;
        if (m_target)
            m_target->invalidate();
    } else {
        m_ordinaryNativeDark = false;
        if (m_scanout)
            m_scanout->m_acceptedVrrHint.reset();
        // Lack of an event or failed Off is not permission to release either
        // potential native owner. The backend will retry retirement or revoke
        // the device before these objects are destroyed.
        if (m_backend && owned && !m_retiring)
            m_backend->invalidateOutputsLater();
    }
    if (off && !m_ordinaryNativeDark && m_backend && !m_retiring)
        m_backend->invalidateOutputsLater();
    destroyModeBlob();
    m_presentations.discontinuity();
    for (auto frame : discarded) {
        m_presentations.abandon(frame);
        if (!weak)
            return;
        frameDiscarded(frame);
        if (!weak)
            return;
    }
    busy.reset();
    if (!resume || !off)
        return;

    // Only the wanted-On route whose former image was proved Off may ask for
    // recovery. An explicit Off, replacement modeset or seat/topology change
    // invalidates the ticket. Recheck after the session query, which can run
    // observers. No deferred callback owns an output or programs hardware.
    const auto stillWanted = [weak, epoch, authority, topology] {
        const auto matches = [&] {
            const auto *output = weak.get();
            return output && output->m_nativeEpoch == epoch
                    && output->m_vrrAuthorityEpoch == authority
                    && (!output->m_backend || output->m_backend->topologyEpoch() == topology)
                    && output->m_ordinaryNativeDark && output->m_ordinaryDarkAuthority == authority
                    && !output->m_enabled && !output->m_blanked && !output->m_retiring
                    && !output->m_ordinaryRecoveryRequested;
        };
        if (!matches())
            return false;
        auto sessionActive = weak->m_sessionActive;
        return sessionActive && sessionActive() && matches();
    };
    if (!stillWanted())
        return;
    // One local attempt. A changed lock policy, or a rejected fresh modeset
    // that left this same route dark, goes through the topology coordinator:
    // it owns the bounded retry and rechecks current layout, power and lock.
    // A poisoned allocation cannot be repaired by another modeset using
    // its old pool. The existing coordinator creates the replacement only
    // after verified native retirement.
    if (m_target && !m_target->requiresRecreation() && m_secureGeneration == secure && enable())
        return;
    if (stillWanted() && m_scheduleRecoveryReprobe) {
        auto schedule = m_scheduleRecoveryReprobe;
        schedule(stillWanted);
    }
}

void DrmOutput::disable()
{
    m_vrrLocalResume.reset();
    m_vrrLocalResumeFailed = false;
    m_vrrSecureRecoveryRequested = false;
    if ((m_vrrAdmissionPending || m_peerCursorPending) && !m_vrrPrivatePath) {
        // The blocking commit may be inside the backend. Invalidate
        // its admission witness, without touching a not-yet-installed owner.
        invalidateVrrNativeAuthority();
        return;
    }
    if (m_vrrPrivatePath) {
        if (!m_sessionActive || !m_sessionActive())
            invalidateVrrNativeAuthority();
        if (privateFrameTransactionActive() || m_configuring) {
            // A reentrant seat transition must not tear native owners out of
            // the rendering or modeset stack. Its accepted candidate is
            // retained and recovered when that stack settles.
            ++m_secureGeneration;
            m_vrrRecoveryRequested = true;
            m_lastPresentedSecure = false;
            return;
        }
        resetNativeSequenceEpoch();
        m_wakeup.stop();
        m_flipTimeout.stop();
        m_scheduler.suspend();
        m_vrrRecoveryBlocked = true;
        m_vrrRecoveryRequested = false;
        m_lastPresentedSecure = false;
        retireVrrEvents();
        resetVrrEpoch(false);
        const auto discarded = dropOutstandingFrames();
        if (verifyPrivateOff()) {
            m_vrrRecoveryBlocked = !verifiedPrivateDark();
            if (m_vrrRecoveryBlocked)
                latchVrrDeviceAuthorityFault();
            m_enabled = false;
            releaseScanoutBuffers();
            m_bufferFrame = 0;
            destroyModeBlob();
            if (verifiedPrivateDark()
                && m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed)
                m_scheduler.establishFixedTiming();
        } else {
            // Session loss is not proof that the CRTC is dark. Retain
            // native ownership and withhold secure acknowledgement.
            latchVrrDeviceAuthorityFault();
            if (m_scanout)
                m_scanout->m_acceptedVrrHint.reset();
        }
        const auto recoveryEpoch = privateEpoch();
        m_presentations.discontinuity();
        for (auto frame : discarded) {
            m_presentations.abandon(frame);
            frameDiscarded(frame);
        }
        if (m_vrrRecoveryBlocked)
            scheduleVrrRecoveryReprobe(recoveryEpoch);
        return;
    }
    if (!m_sessionActive || !m_sessionActive())
        invalidateNativeAuthority();
    requestOrdinaryRecovery(false);
    if (!nativeFrameTransactionActive())
        recoverOrdinary();
}

void DrmOutput::acquireLeases(SubmittedFrame &frame)
{
    // Hold the exact selected client buffers *before* any native ioctl or
    // observer can cause a surface commit to release/reuse them.
    frame.leasesAcquired = true;
    for (PlaneContent &content : frame.planes)
        if (content.buffer)
            content.buffer->onScanoutAcquired();
}

void DrmOutput::recordAcceptedImage(const std::vector<PlaneContent> &planes, bool cursorOnly)
{
    // A cursor-only transaction reuses the exact content image. Do not count
    // its primary/overlays as another content frame or another GPU swap.
    if (cursorOnly) {
        ++m_acceptedCursorOnlyCommits;
        return;
    }
    const bool direct = !planes.empty() && planes.front().isDirectScanout();
    const bool overlay = std::ranges::any_of(planes, [](const auto &content) {
        return content.role == PlaneRole::Overlay;
    });
    // Keep the historical counters (direct primary and overlays may coexist),
    // but count only accepted native images. The accepted-* categories are
    // mutually exclusive: overlay first, then direct, then compositor-only.
    if (direct)
        ++m_directScanoutFrames;
    if (overlay)
        ++m_overlayFrames;
    else if (direct)
        ++m_acceptedDirectFrames;
    else
        ++m_acceptedCompositedFrames;
}

void DrmOutput::installAccepted(SubmittedFrame &frame, AcceptedCommit accepted)
{
    recordAcceptedImage(frame.planes, frame.cursorOnly);
    frame.releaseFence = std::move(accepted.releaseFence);
    frame.nativeSubmitStart = accepted.submitStart;
    frame.acceptedFrame = accepted.frame;
    frame.acceptedNativeEpoch = accepted.nativeEpoch;
    frame.authorityEpoch = accepted.authorityEpoch;
    frame.secureGeneration = accepted.secureGeneration;
    // Once the ioctl accepted, a surface may retire without revoking its
    // native image. Retained and cursor-only plans own the exact buffers,
    // not the now-obsolete scene selection witnesses.
    for (auto &plane : frame.planes)
        plane.clearNodeWitness();
    if (!m_vrrPrivatePath) {
        m_ordinaryNativeDark = false;
        m_ordinaryNativeOwned = true;
    }
}

void DrmOutput::notifyAcceptedScene(SubmittedFrame &frame)
{
    auto notify = std::exchange(frame.acceptedScene, {});
    if (notify && frame.acceptedNativeEpoch == m_nativeEpoch
        && frame.authorityEpoch == m_vrrAuthorityEpoch
        && frame.secureGeneration == m_secureGeneration
        && !m_ordinaryRecoveryRequested && !m_vrrRecoveryRequested)
        notify();
}

void DrmOutput::clearAcceptedScene()
{
    if (m_acceptedSceneFactory && m_renderer) {
        auto notify = m_acceptedSceneFactory(m_renderer->outputContext(), false);
        if (notify)
            notify();
    }
}

void DrmOutput::retire(SubmittedFrame &frame, const render::SyncFence &fence)
{
    // Withdraw the lease from the live slot first; release observers can
    // enter the compositor and must never see a half-retired owner.
    auto old = std::exchange(frame, SubmittedFrame());
    if (old.leasesAcquired)
        for (PlaneContent &content : old.planes)
            if (content.buffer)
                content.buffer->onScanoutReleased(fence.duplicate());
}

void DrmOutput::releaseScanoutBuffers()
{
    if (m_atomicCursor)
        m_atomicCursor->clearCache();
    auto queued = std::exchange(m_queuedFrame, std::nullopt);
    auto pending = std::exchange(m_pendingFrame, SubmittedFrame());
    auto scanout = std::exchange(m_scanoutFrame, SubmittedFrame());
    m_bufferFrame = 0;
    if (queued)
        retire(queued->submitted, render::SyncFence());
    retire(pending, render::SyncFence());
    retire(scanout, render::SyncFence());
}

std::vector<uint64_t> DrmOutput::takeOutstandingContentFrames()
{
    auto outstanding = std::exchange(m_outstanding, {});
    if (m_cursorOnlyFrame) {
        std::erase(outstanding, *m_cursorOnlyFrame);
        m_cursorOnlyFrame.reset();
    }
    return outstanding;
}

std::vector<uint64_t> DrmOutput::dropOutstandingFrames()
{
    auto outstanding = takeOutstandingContentFrames();
    if (auto queued = std::exchange(m_queuedFrame, std::nullopt))
        retire(queued->submitted, render::SyncFence());
    return outstanding;
}

bool DrmOutput::canScheduleImages() const
{
    const auto privateAuthority = [this] {
        return !m_vrrPrivatePath || !*m_vrrDeviceAuthorityFault;
    };
    return m_enabled && !m_blanked && !m_retiring && !m_ordinaryRecoveryRequested && privateAuthority()
            && m_sessionActive && m_sessionActive()
            && (!m_peerSoftwareCursor || ordinarySoftwareCursorReady()) && privateAuthority();
}

bool DrmOutput::requestTargetRecovery()
{
    if (!m_target || !m_target->requiresRecreation())
        return false;
    // The old allocation remains owned until blocking Off (or revocation).
    // In particular a stale/disabled render cannot create a new On request.
    if (!m_vrrPrivatePath && m_enabled && !m_blanked && !m_retiring)
        requestOrdinaryRecovery(true);
    // The private caller settles its final failure with the exact render
    // result. Do not overwrite an independent native/timing fault request.
    return true;
}

bool DrmOutput::discardedPoolUnresolved() const
{
    return m_target && (m_target->requiresRecreation() || m_target->awaitingDiscardedBuffer());
}

bool DrmOutput::canRetryFailedImage(uint64_t nativeEpoch) const
{
    return nativeEpoch == m_nativeEpoch && canScheduleImages()
            && (!m_vrrPrivatePath || (!m_vrrRecoveryBlocked && !m_vrrRecoveryRequested
                    && m_scheduler.timingMode() == render::OutputScheduler::TimingMode::Fixed))
            && m_target && m_renderer && m_scanout
            && m_scheduler.state() != render::OutputScheduler::State::Suspended;
}

bool DrmOutput::markFailedImage(uint64_t nativeEpoch)
{
    if (!canRetryFailedImage(nativeEpoch))
        return false;
    // Scene::render and EGL swap can both have advanced their histories
    // before the real ioctl failed. The next selection cannot be callbacks
    // only, and its composited buffer needs repair independently of damage.
    m_forceFrame = true;
    m_target->invalidate();
    return true;
}

void DrmOutput::requestFailedImageRetry(uint64_t nativeEpoch)
{
    if (!m_forceFrame || !canRetryFailedImage(nativeEpoch))
        return;
    if (m_configuring) {
        m_configurationRetryEpoch = nativeEpoch;
        return;
    }
    // In particular a userspace-queued image already consumed its demand.
    // Re-request a real full/critical selection after failed() set the
    // backoff; don't rely on a client callback, feedback or new scene damage.
    m_scheduler.request(Reason::Scene, true, true);
    m_wakeup.stop(); // The failure can have moved a previously armed deadline.
    armWakeup();
}

uint64_t DrmOutput::commitQueued()
{
    if (!m_queuedFrame)
        return 0;
    QueuedFrame queued = std::move(*m_queuedFrame);
    m_queuedFrame.reset();
    const uint64_t nativeEpoch = queued.nativeEpoch;
    auto &selected = queued.submitted;
    std::optional<AcceptedCommit> accepted;
    if (!m_configuring && canRetryFailedImage(nativeEpoch)
        && selected.authorityEpoch == m_vrrAuthorityEpoch
        && selected.secureGeneration == m_secureGeneration
        && (!m_backend || selected.topologyEpoch == m_backend->topologyEpoch()))
        accepted = commit(selected.planes, false, queued.frame, false,
                          selected.secureGeneration, selected.topologyEpoch);
    if (!accepted) {
        // The selected paint consumed scene damage even when configuration
        // forbade the ioctl altogether. Mark it before discard observers;
        // when the route is stale or inactive markFailedImage rejects it.
        const bool retry = markFailedImage(nativeEpoch);
        retire(selected, {});
        std::erase(m_outstanding, queued.frame);
        frameDiscarded(queued.frame);
        m_scheduler.failed(queued.frame);
        if (retry)
            requestFailedImageRetry(nativeEpoch);
        return 0;
    }
    installAccepted(selected, std::move(*accepted));
    if (selected.secureGeneration != m_secureGeneration
        || selected.authorityEpoch != m_vrrAuthorityEpoch || m_ordinaryRecoveryRequested)
        selected.secure = false;
    m_presentations.submitted(queued.frame, selected.presentation);
    assert(m_pendingFrame.planes.empty());
    m_pendingFrame = std::move(selected);
    m_bufferFrame = queued.frame;
    notifyAcceptedScene(m_pendingFrame);
    return queued.frame;
}

void DrmOutput::clearPromotions()
{
    for (const auto &node : m_promoted)
        if (node)
            node->setPromotedToOverlay(false);
    m_promoted.clear();
}

void DrmOutput::scheduleFrame(Reason reason, bool critical)
{
    if (m_retiring || m_blanked || m_vrrRecoveryBlocked)
        return;
    if (reason == Reason::Startup || reason == Reason::Resume)
        m_forceFrame = true;
    m_scheduler.request(reason, m_fullRepaintQuery && m_fullRepaintQuery(), critical || m_forceFrame);
    armWakeup();
}

bool DrmOutput::fixedFifoRoute() const
{
    // FIFO belongs only to the ordinary public fixed-refresh route. Even a
    // private image with an accepted false VRR hint or fixed reanchor is
    // deliberately not a FIFO clock; its ownership and timing are separate.
    return permitsFifoRoute() && m_scheduler.timingMode() == render::OutputScheduler::TimingMode::Fixed
            && m_enabled && !m_blanked && !m_retiring && !m_secureScanout
            && (!m_peerSoftwareCursor || ordinarySoftwareCursorReady())
            && m_sessionActive && m_sessionActive() && m_monotonicClock && !m_unsynced
            && m_scanout && (!m_config.crtcProperties.id("VRR_ENABLED")
                             || acceptedVrrHint() == false);
}

bool DrmOutput::fifoPacingAvailable() const
{
    return m_fifoLastPresented.has_value() && fixedFifoRoute();
}

bool DrmOutput::fifoSelectionAvailable(uint64_t generation) const
{
    return generation && generation == m_fifoSelectingGeneration
            && m_fifoSelectingEpoch == m_fifoClockEpoch
            && m_fifoSelectingRouteSerial == m_fifoRouteSerial && fifoPacingAvailable();
}

bool DrmOutput::validFifoFlip(const FifoFlip &flip,
                                std::optional<render::OutputScheduler::Time> presented) const
{
    if (flip.epoch != m_fifoClockEpoch || !fixedFifoRoute() || !presented)
        return false;
    const auto phase = classifyNativeFlipTimestamp(
            m_monotonicClock, presented, flip.submitStarted, flip.receivedAt,
            m_fifoLastPresented, m_config.mode, false);
    // A plausible first-active-scanline phase is still not reached at the
    // kernel receipt. The ordinary continuation waits for that exact stamp.
    return phase.status != FlipTimestampStatus::Invalid && *presented <= m_now()
            && nativeFlipSequenceAdvances(flip.sequence, m_fifoLastSequence);
}

void DrmOutput::clearFifoCaptures()
{
    m_fifoSelectingCaptured = false;
    m_pendingFrame.fifoCaptured = false;
    m_scanoutFrame.fifoCaptured = false;
    if (m_queuedFrame)
        m_queuedFrame->submitted.fifoCaptured = false;
}

void DrmOutput::setFifoRouteSerial(uint64_t serial)
{
    if (m_vrrPrivatePath)
        serial = 0;
    if (m_fifoRouteSerial == serial)
        return;
    clearFifoCaptures();
    m_fifoRouteSerial = serial;
}

bool DrmOutput::noteFifoSelection(uint64_t generation)
{
    if (!m_fifoSelectingImage || !fifoSelectionAvailable(generation)
        || m_fifoSelectingCaptured)
        return false;
    m_fifoSelectingCaptured = true;
    return true;
}

void DrmOutput::acceptFifoSelection(uint64_t frame)
{
    // No signal (and no Signal slot-snapshot allocation) on the ordinary
    // frame path. The marker belongs to this exact immutable selected image.
    if (m_vrrPrivatePath || !m_pendingFrame.fifoCaptured || m_bufferFrame != frame)
        return;
    const auto event = m_events.find(frame);
    const bool exact = fifoPacingAvailable()
            && m_pendingFrame.fifoSelectionEpoch == m_fifoClockEpoch
            && m_pendingFrame.fifoRouteSerial == m_fifoRouteSerial
            && event != m_events.end() && event->second->nativeEpoch == m_nativeEpoch
            && event->second->fifoClockEpoch == m_fifoClockEpoch;
    m_pendingFrame.fifoCaptured = false; // terminal before any observer can reenter
    if (exact)
        fifoImageAccepted(frame);
}

bool DrmOutput::invalidateFifoPacing(bool notify)
{
    const bool hadProof = m_fifoLastPresented.has_value();
    ++m_fifoClockEpoch;
    m_fifoLastPresented.reset();
    m_fifoLastSequence.reset();
    clearFifoCaptures();
    m_fifoOpportunityPending = m_fifoIdleDeferred = false;
    if (hadProof && notify)
        fifoPacingAvailabilityChanged();
    return hadProof;
}

void DrmOutput::requestFifoOpportunity()
{
    if (!fifoPacingAvailable() || m_fifoOpportunityPending || m_fifoIdleDeferred)
        return;
    m_fifoOpportunityPending = true;
    scheduleFrame(Reason::Surface, true);
}

void DrmOutput::recheckFifoIdleAfterRetirement()
{
    if (!m_fifoIdleDeferred || m_bufferFrame || m_queuedFrame || !m_events.empty()
        || m_scheduler.pendingFrames())
        return;
    m_fifoIdleDeferred = false;
    requestFifoOpportunity();
}

void DrmOutput::setFrameRateCap(double hz, std::optional<double> interactiveHz)
{
    // Validate before the reciprocal and floating-point to integer conversion.
    const double interactive = interactiveHz.value_or(hz);
    if (!render::validFrameRateCap(hz) || !render::validFrameRateCap(interactive))
        return;
    const auto period = [](double rate) {
        return rate == 0 ? render::OutputScheduler::Duration::zero() : framePeriod(rate);
    };
    const auto interval = period(hz), interactiveInterval = period(interactive);
    if (interval == m_scheduler.frameIntervalCap()
        && interactiveInterval == m_scheduler.interactiveFrameIntervalCap())
        return;
    m_scheduler.setFrameIntervalCap(interval, interactiveInterval);
    // Unlike ordinary damage, changing policy can move a deadline either way.
    m_wakeup.stop();
    armWakeup();
}

void DrmOutput::setExperimentalVrr(bool requested, std::shared_ptr<bool> lifetimeFault,
                                    std::shared_ptr<bool> timingFault,
                                    std::shared_ptr<bool> deviceAuthorityFault)
{
    // Static startup option. Never switch a live output from client scanout
    // into a private domain by changing an option.
    if (!m_enabled && !m_vrrPrivatePath) {
        if ((m_vrrAdmissionPending || m_peerCursorPending) && (requested != m_vrrRequested
                || (lifetimeFault && lifetimeFault != m_vrrLifetimeFault)
                || (timingFault && timingFault != m_vrrTimingFault)
                || (deviceAuthorityFault && deviceAuthorityFault != m_vrrDeviceAuthorityFault)))
            invalidateVrrNativeAuthority();
        m_vrrRequested = requested;
        if (lifetimeFault)
            m_vrrLifetimeFault = std::move(lifetimeFault);
        if (timingFault)
            m_vrrTimingFault = std::move(timingFault);
        if (deviceAuthorityFault && deviceAuthorityFault != m_vrrDeviceAuthorityFault) {
            // Bind the persistent registry once on a fresh native allocation.
            // Do not rebase a live or in-progress peer onto a newly latched fault.
            if (!m_vrrDeviceFaultBindingEstablished && m_nativeEpoch == 0
                && !m_vrrAdmissionPending && !m_peerCursorPending)
                m_vrrDeviceFaultAtBinding = *deviceAuthorityFault;
            m_vrrDeviceFaultBindingEstablished = true;
            m_vrrDeviceAuthorityFault = std::move(deviceAuthorityFault);
        }
    }
}

bool DrmOutput::vrrPlatformSupported() const
{
    if (!m_vrrRequested || !m_config.stableVrrFaultRoute || *m_vrrLifetimeFault
        || *m_vrrTimingFault || *m_vrrDeviceAuthorityFault
        || !m_scanout || !m_scanout->vrrKmsCapable() || !m_monotonicClock)
        return false;
    // An injected device is used only by the existing fake-DRM test fixture.
    if (!m_backend)
        return true;
    if (m_backend->usesForeignRenderer())
        return false;
    const auto driver = m_backend->driverName();
    return driver == "i915" || driver == "xe" || driver == "amdgpu" || driver == "nvidia-drm";
}

bool DrmOutput::hasPristinePrivateVrrAllocation() const
{
    return !m_vrrPrivatePath && !m_enabled && !m_ordinaryNativeEverUsed
            && !m_ordinaryNativeOwned && !m_ordinaryRecoveryRequested
            && (m_nativeEpoch == 0 || (m_ordinaryNativeDark
                && m_ordinaryDarkAuthority == m_vrrAuthorityEpoch && acceptedVrrHint() == false));
}

bool DrmOutput::pristinePrivateVrrCandidate(bool configuring) const
{
    return !m_vrrPrivatePath && !m_peerSoftwareCursor && !m_peerCursorPending
            && m_configuring == configuring && !m_nativeFrameBusy && !m_vrrFrameBusy && !drawingFrame()
            && !m_retiring && m_vrrRouteQuery && vrrPlatformSupported()
            && (!m_cursor || !m_cursor->isVisible())
            // Only a complete prospective configuration may admit a route
            // whose ordinary Off has already advanced its native epoch.
            && hasPristinePrivateVrrAllocation() && (configuring || m_nativeEpoch == 0)
            && m_events.empty() && m_outstanding.empty()
            && m_scanoutFrame.planes.empty() && !m_scanoutFrame.composited
            && m_pendingFrame.planes.empty() && !m_pendingFrame.composited && !m_queuedFrame
            && m_scheduler.state() == render::OutputScheduler::State::Suspended;
}

void DrmOutput::adoptPrivateVrrReservation()
{
    // This allocation never displayed an owned native cursor. The previous
    // master's inherited cursor is not ours to hide via a legacy ioctl.
    // For a layout transaction the accepted modeset has already detached it.
    m_vrrPrivatePath = true;
    m_vrrCursorCleared = false;
    m_scanout->setHardwareCursor(false);
    m_cursor.reset();
    m_scheduler.setMaxPendingFrames(1);
    // Even initial Fixed and any later failed adaptive admission stay in
    // this private composition domain; no public FIFO ticket can be issued.
    setFifoRouteSerial(0);
    invalidateFifoPacing();
}

void DrmOutput::setVrrRouteQuery(std::function<bool()> query, bool singlePhysicalOutput)
{
    if (m_vrrAdmissionPending && !m_vrrPrivatePath)
        invalidateVrrNativeAuthority();
    m_vrrRouteQuery = std::move(query);
    // Direct-enable path, where the caller already owns the singleton
    // allocation. DisplayRuntime instead binds the predicate with false and
    // reserves from the validated prospective configuration.
    if (singlePhysicalOutput && pristinePrivateVrrCandidate(false)
        && checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach)
        && m_sessionActive && m_sessionActive()
        && pristinePrivateVrrCandidate(false))
        adoptPrivateVrrReservation();
}

bool DrmOutput::vrrTimingActive() const
{
    return m_vrrPrivatePath
            && (m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed
                || acceptedVrrHint() == true);
}

bool DrmOutput::vrrRouteEligible() const
{
    return m_vrrPrivatePath && !m_vrrInhibited && !m_vrrRecoveryBlocked && !m_vrrRecoveryRequested
            && m_enabled && !m_blanked && !m_retiring && m_sessionActive && m_sessionActive()
            && !m_unsynced && !m_secureScanout
            && !m_keepCarriedFrame && !m_carryOverWhileSecure && !m_carriedFrame
            && m_colorTransform.isIdentity() && !m_scanout->m_colorPending
            && vrrPlatformSupported() && acceptedVrrHint().has_value()
            && m_vrrRouteQuery && m_vrrRouteQuery();
}

bool DrmOutput::vrrQualifyingScene(uint64_t nativeCursorNode) const
{
    if (!vrrRouteEligible() || !m_scanoutPlanner)
        return false;
    const auto plan = m_scanoutPlanner(size(), m_scanout->maxOverlays(), nativeCursorNode);
    return plan.qualifiesForVrr();
}

bool DrmOutput::canPresentAtomicCursor() const
{
    // Ordinary routes still own their legacy cursor. Private routes already
    // proved that all inherited cursor planes were atomically detached in
    // this authority epoch. Their runtime keeps the scene cursor available
    // for an output-local software fallback.
    const auto authority = m_vrrAuthorityEpoch;
    const auto nativeEpoch = m_nativeEpoch;
    const auto local = [&] {
        return authority == m_vrrAuthorityEpoch && nativeEpoch == m_nativeEpoch
                && m_vrrPrivatePath && !m_cursor && m_scanout && m_cursorPlanQuery
                && (!m_cursorRejection || m_cursorRejection->nativeEpoch != m_nativeEpoch
                    || !m_cursorRejection->incompatiblePlaneSet)
                && !m_vrrRecoveryRequested && !m_vrrRecoveryBlocked
                && !*m_vrrDeviceAuthorityFault
                && m_enabled && !m_blanked && !m_retiring && !m_secureScanout
                && !m_unsynced
                && !m_keepCarriedFrame && !m_carryOverWhileSecure && !m_carriedFrame
                && m_colorTransform.isIdentity() && !m_scanout->m_colorPending;
    };
    const auto route = m_vrrRouteQuery;
    return route && local() && privateCursorClearKnown() && route() && local();
}

bool DrmOutput::cursorSelectionStillAllowed(const CursorSelection *selection) const
{
    if (!selection)
        return true;
    if (!canPresentAtomicCursor())
        return false;
    const auto query = m_cursorPlanQuery;
    const auto selected = query(selection->context);
    return selected.nodeId == selection->nodeId
            && selected.plan.disposition == cursor::CursorDisposition::PlaneCandidate
            && selected.plan.image == selection->plan.image
            && selected.plan.nativeHotspot == selection->plan.nativeHotspot
            && canPresentAtomicCursor();
}

std::optional<DrmOutput::PreparedAtomicCursor> DrmOutput::prepareAtomicCursor(
        const render::OutputRenderContext &context)
{
    if (!canPresentAtomicCursor())
        return std::nullopt;
    const auto query = m_cursorPlanQuery;
    auto selection = query(context);
    selection.context = context;
    if (!selection.nodeId || selection.plan.disposition != cursor::CursorDisposition::PlaneCandidate
        || !selection.plan.image || !canPresentAtomicCursor())
        return std::nullopt;
    if (m_cursorRejection && m_cursorRejection->nativeEpoch == m_nativeEpoch
        && m_cursorRejection->image == selection.plan.image
        && m_cursorRejection->hotspot == selection.plan.nativeHotspot)
        return std::nullopt;
    const auto plane = m_scanout->cursorPlane(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
    if (!plane)
        return std::nullopt;
    if (!m_atomicCursor)
        m_atomicCursor = std::make_unique<AtomicDrmCursor>(m_device);
    const auto prepared = m_atomicCursor->prepareSnapshot(selection.plan.image,
                                                          selection.plan.nativeHotspot, size());
    if (!prepared || !canPresentAtomicCursor())
        return std::nullopt;
    PlaneContent content;
    content.planeId = *plane;
    content.framebufferId = prepared->framebuffer->id();
    content.format = prepared->framebuffer->format();
    content.modifier = prepared->framebuffer->modifier();
    content.sourceRect = prepared->sourceRect;
    content.displayRect = prepared->displayRect;
    content.role = PlaneRole::Cursor;
    content.cursorFramebuffer = prepared->framebuffer;
    return PreparedAtomicCursor {std::move(content), selection};
}

bool DrmOutput::cursorFrameDemand(render::OutputRenderContext &context, bool *cursorOnly)
{
    if (cursorOnly) {
        *cursorOnly = false;
        m_cursorOnlyRequest.reset();
    }
    context.nativeCursorNode = 0;
    // Only an actually accepted image installs an exclusion. If its cursor
    // policy is no longer valid, the next image must paint the system cursor
    // in software (if visible) and detach the old cursor plane atomically.
    const auto &accepted = m_bufferFrame ? m_pendingFrame : m_scanoutFrame;
    if (!accepted.cursorSelection)
        return false;
    const auto previous = *accepted.cursorSelection;
    const auto predecessor = accepted.acceptedFrame;
    if (!canPresentAtomicCursor())
        return true;
    const auto query = m_cursorPlanQuery;
    auto next = query(context);
    if (next.nodeId != previous.nodeId
        || next.plan.disposition != cursor::CursorDisposition::PlaneCandidate
        || !canPresentAtomicCursor())
        return true;
    context.nativeCursorNode = previous.nodeId;
    const bool changed = next.plan.image != previous.plan.image
            || next.plan.nativeHotspot != previous.plan.nativeHotspot;
    if (changed && cursorOnly && !m_scanoutFrame.planes.empty()) {
        next.context = context;
        CursorOnlyRequest request {std::move(next), m_nativeEpoch, m_vrrAuthorityEpoch,
                                   m_secureGeneration, m_backend ? m_backend->topologyEpoch() : 0,
                                   predecessor, m_scanoutFrame.planes.front().framebufferId,
                                   scene::Node::mutations()};
        if (cursorOnlyOwnerCurrent(request)) {
            m_cursorOnlyRequest = std::move(request);
            *cursorOnly = true;
        }
    }
    return changed;
}

bool DrmOutput::cursorOnlyOwnerCurrent(const CursorOnlyRequest &request) const
{
    const auto local = [&] {
        const auto timing = m_scheduler.timingMode();
        const bool stableTiming = (timing == render::OutputScheduler::TimingMode::Fixed
                                   && acceptedVrrHint() == false)
                || (timing == render::OutputScheduler::TimingMode::Adaptive
                    && acceptedVrrHint() == true);
        return request.nativeEpoch == m_nativeEpoch && request.authorityEpoch == m_vrrAuthorityEpoch
                && request.secureGeneration == m_secureGeneration
                && (!m_backend || request.topologyEpoch == m_backend->topologyEpoch())
                && request.sceneMutation == scene::Node::mutations()
                && stableTiming && !m_forceFrame && !m_configuring && !m_secureScanout
                && !m_bufferFrame && m_pendingFrame.planes.empty() && !m_queuedFrame
                && m_events.empty() && !m_vrrPresentation && m_scheduler.pendingFrames() == 0
                && m_scanoutFrame.nativeConfirmed && !m_scanoutFrame.secure
                && m_scanoutFrame.acceptedNativeEpoch == m_nativeEpoch
                && m_scanoutFrame.authorityEpoch == m_vrrAuthorityEpoch
                && m_scanoutFrame.secureGeneration == m_secureGeneration
                && m_scanoutFrame.acceptedFrame == request.predecessorFrame
                && m_scanoutFrame.composited && m_scanoutFrame.cursorSelection
                && m_scanoutFrame.planes.size() == 2
                && !m_scanoutFrame.planes.front().buffer
                && m_scanoutFrame.planes.front().framebufferId == request.primaryFramebuffer
                && m_scanoutFrame.planes.back().role == PlaneRole::Cursor
                && m_scanoutFrame.planes.back().cursorFramebuffer
                && vrrPrivateImage(m_scanoutFrame.planes);
    };
    // Restrict the first native cursor-only path to an already-proved private
    // compositor primary. Client scanout/overlay and visibility transitions
    // use the normal complete-frame path, without duplicating client leases.
    return local() && canPresentAtomicCursor() && local();
}

DrmOutput::CursorSubmitResult DrmOutput::submitCursorOnly(uint64_t frame, const CursorOnlyRequest &request)
{
    if (!cursorOnlyOwnerCurrent(request) || !m_scheduler.isRendering(frame))
        return CursorSubmitResult::Repaint;
    auto prepared = prepareAtomicCursor(request.selection.context);
    if (!prepared || prepared->selection.nodeId != request.selection.nodeId
        || prepared->selection.plan.image != request.selection.plan.image
        || prepared->selection.plan.nativeHotspot != request.selection.plan.nativeHotspot
        || !cursorOnlyOwnerCurrent(request) || !m_scheduler.isRendering(frame))
        return CursorSubmitResult::Repaint;

    const auto &oldCursor = m_scanoutFrame.planes.back();
    const auto &newCursor = prepared->plane;
    if (oldCursor.planeId == newCursor.planeId
        && oldCursor.cursorFramebuffer == newCursor.cursorFramebuffer
        && oldCursor.sourceRect == newCursor.sourceRect
        && oldCursor.displayRect == newCursor.displayRect) {
        // Different CPU snapshot identity can resolve to exactly the same
        // native image and placement. Do not submit a redundant KMS event:
        // it would add power work and might not even generate a flip.
        m_scanoutFrame.cursorSelection = std::move(prepared->selection);
        return CursorSubmitResult::Unchanged;
    }

    // A new transaction reuses the already accepted compositor primary
    // owner, not a newly acquired GBM lock or an old client presentation.
    SubmittedFrame submitted;
    submitted.planes = m_scanoutFrame.planes;
    submitted.planes.back() = std::move(prepared->plane);
    submitted.composited = m_scanoutFrame.composited;
    submitted.cursorSelection = std::move(prepared->selection);
    submitted.cursorOnly = true;
    submitted.secureGeneration = request.secureGeneration;
    submitted.authorityEpoch = request.authorityEpoch;
    submitted.topologyEpoch = request.topologyEpoch;

    m_outstanding.push_back(frame);
    m_cursorOnlyFrame = frame;
    bool retry = false;
    auto accepted = commit(submitted.planes, false, frame, false, request.secureGeneration,
                           request.topologyEpoch, &*submitted.cursorSelection,
                           request.sceneMutation, &retry, nullptr, /*cursorOnly=*/true);
    if (!accepted) {
        std::erase(m_outstanding, frame);
        m_cursorOnlyFrame.reset();
        retire(submitted, {});
        return CursorSubmitResult::Repaint;
    }
    // A successful ioctl owns its submitted cursor even if the policy was
    // invalidated during the ioctl. Install before any continuation, exactly
    // as for content; only the real receipt can retire the predecessor.
    installAccepted(submitted, std::move(*accepted));
    assert(m_pendingFrame.planes.empty());
    m_pendingFrame = std::move(submitted);
    m_bufferFrame = frame;
    return CursorSubmitResult::Accepted;
}

void DrmOutput::revalidateVrrRoute()
{
    if (m_vrrPrivatePath && *m_vrrDeviceAuthorityFault) {
        m_vrrLocalResume.reset();
        m_wakeup.stop();
        if (!m_retiring && !m_vrrRecoveryBlocked && m_enabled) {
            if (privateFrameTransactionActive())
                m_vrrRecoveryRequested = true;
            else
                recoverVrr();
        }
        return;
    }
    if (!m_vrrPrivatePath || vrrRouteEligible())
        return;
    m_vrrQualifyingFlips = 0;
    if (vrrTimingActive() && !m_vrrRecoveryBlocked) {
        m_forceFrame = true;
        scheduleFrame(Reason::Scene, true);
    }
}

DrmOutput::NativeImageWitness DrmOutput::NativeImageWitness::capture(const SubmittedFrame &frame)
{
    NativeImageWitness witness {frame.acceptedFrame, frame.acceptedNativeEpoch,
            frame.authorityEpoch, frame.secureGeneration, frame.composited.get(), frame.leasesAcquired, {}};
    witness.planes.reserve(frame.planes.size());
    for (const auto &plane : frame.planes)
        witness.planes.push_back({plane.planeId, plane.framebufferId, plane.format, plane.modifier,
                plane.displayRect, plane.sourceRect, plane.role, plane.buffer.get(),
                plane.cursorFramebuffer.get()});
    return witness;
}

bool DrmOutput::NativeImageWitness::matches(const SubmittedFrame &current) const
{
    if (frame != current.acceptedFrame || nativeEpoch != current.acceptedNativeEpoch
        || authorityEpoch != current.authorityEpoch || secureGeneration != current.secureGeneration
        || composited != current.composited.get() || leasesAcquired != current.leasesAcquired
        || planes.size() != current.planes.size())
        return false;
    for (size_t i = 0; i < planes.size(); ++i) {
        const auto &plane = current.planes[i];
        if (planes[i] != Plane {plane.planeId, plane.framebufferId, plane.format, plane.modifier,
                               plane.displayRect, plane.sourceRect, plane.role, plane.buffer.get(),
                               plane.cursorFramebuffer.get()})
            return false;
    }
    return true;
}

bool DrmOutput::vrrPrivateImage(const std::vector<PlaneContent> &planes) const
{
    const base::Rect whole(size());
    if (planes.empty() || planes.size() > 2)
        return false;
    const auto &primary = planes.front();
    if (primary.cursorFramebuffer || primary.role == PlaneRole::Overlay || primary.role == PlaneRole::Cursor
        || primary.planeId != m_config.planeId || !primary.framebufferId
        || primary.sourceRect != whole || primary.displayRect != whole)
        return false;
    if (primary.isDirectScanout()) {
        // A client plane must own the very DRM import that was validated for
        // this device, not merely a numerical framebuffer ID. Its scene
        // identity is necessary for selection, but not for native retention.
        const auto *import = dynamic_cast<DrmFramebuffer *>(primary.buffer->scanoutImport(m_device));
        if (!import || !import->belongsTo(m_device) || import->id() != primary.framebufferId
            || import->format() != primary.format || import->modifier() != primary.modifier
            || import->size() != size())
            return false;
    } else if (primary.node) {
        return false;
    }
    if (planes.size() == 1)
        return true;
    // No adaptive overlays yet. The only other image is the immutable
    // trusted compositor cursor on its assigned native plane.
    const auto &cursor = planes.back();
    const auto set = m_scanout ? m_scanout->planeSet(planes) : std::nullopt;
    return set && set->cursor && set->overlays.empty()
            && cursor.role == PlaneRole::Cursor && !cursor.buffer && !cursor.node
            && cursor.cursorFramebuffer && cursor.cursorFramebuffer->belongsTo(m_device)
            && cursor.cursorFramebuffer->id() == cursor.framebufferId
            && cursor.cursorFramebuffer->format() == cursor.format
            && cursor.cursorFramebuffer->modifier() == cursor.modifier;
}

bool DrmOutput::vrrFrameOwned(const SubmittedFrame &submitted) const
{
    if (!vrrPrivateImage(submitted.planes)
        || (submitted.planes.size() == 2) != submitted.cursorSelection.has_value())
        return false;
    const auto &primary = submitted.planes.front();
    if (primary.isDirectScanout())
        return !submitted.composited && submitted.leasesAcquired;
    return submitted.composited && primary.framebufferId == submitted.composited->primary.framebufferId;
}

bool DrmOutput::vrrNativeFramesPrivate() const
{
    const auto owned = [this](const SubmittedFrame &submitted) {
        return (submitted.planes.empty() && !submitted.composited) || vrrFrameOwned(submitted);
    };
    return owned(m_scanoutFrame) && owned(m_pendingFrame) && !m_queuedFrame;
}

void DrmOutput::resetVrrEpoch(bool clearInhibition)
{
    if (!m_vrrPrivatePath)
        return;
    cancelVrrPresentation();
    ++m_vrrEpoch;
    m_vrrLastPresentation.reset();
    m_vrrLastSequence.reset();
    m_vrrQualifyingFlips = 0;
    if (clearInhibition)
        m_vrrInhibited = *m_vrrLifetimeFault || *m_vrrTimingFault || *m_vrrDeviceAuthorityFault;
}

void DrmOutput::retireVrrEvents()
{
    cancelVrrPresentation();
    for (auto &entry : m_events)
        retireEvent(std::move(entry.second));
    m_events.clear();
    m_flipTimeout.stop();
}

void DrmOutput::latchVrrFault()
{
    *m_vrrLifetimeFault = true;
    m_vrrInhibited = true;
}

void DrmOutput::latchVrrDeviceAuthorityFault()
{
    // Unlike a local bad timestamp/sequence followed by a proved Off,
    // failure to establish native ownership is not confined to this CRTC.
    // Stop other private work on this stable device before the global
    // reprobe; a fresh ordinary fixed allocation remains admissible.
    const bool first = !std::exchange(*m_vrrDeviceAuthorityFault, true);
    latchVrrFault();
    m_vrrLocalResume.reset();
    m_vrrLocalResumeFailed = false;
    if (first && m_backend)
        m_backend->invalidateOutputsLater([fault = m_vrrDeviceAuthorityFault] { return *fault; });
}

void DrmOutput::recoverVrrTimingFault()
{
    // Differentiate clock quality from unknown scanout ownership. Persist
    // the timing-only inhibition across output replacement/native reprobe.
    // If the actual blocking Off cannot be proved, recoverVrr still latches
    // the strict native-lifetime fault.
    *m_vrrTimingFault = true;
    m_vrrInhibited = true;
    recoverVrr(false);
}

bool DrmOutput::hasUnconfirmedNativeScanout() const
{
    if (m_vrrPrivatePath)
        return hasUnconfirmedPrivateScanout();
    return m_ordinaryNativeOwned || (m_cursor && m_cursor->isVisible())
            || !m_scanoutFrame.planes.empty() || m_scanoutFrame.composited
            || !m_pendingFrame.planes.empty() || m_pendingFrame.composited;
}

void DrmOutput::invalidateNativeAuthority()
{
    // Always advance the actual authority generation for ordinary routes as
    // well. A legacy cursor peer may already share the private witness logic.
    if (m_vrrPrivatePath || m_vrrAdmissionPending || m_peerCursorPending || m_peerSoftwareCursor)
        invalidateVrrNativeAuthority();
    else {
        ++m_vrrAuthorityEpoch;
        ++m_secureGeneration;
    }
    m_ordinaryNativeDark = false;
    clearAcceptedScene(); // Old damage revision belongs to the revoked owner.
    m_lastPresentedSecure = false;
    m_scanoutFrame.secure = false;
    m_pendingFrame.secure = false;
    if (m_scanout)
        m_scanout->m_acceptedVrrHint.reset();
    if (!m_vrrPrivatePath && nativeFrameTransactionActive())
        requestOrdinaryRecovery(false);
}

void DrmOutput::invalidateVrrNativeAuthority()
{
    if (!m_vrrPrivatePath && !m_vrrAdmissionPending && !m_peerCursorPending && !m_peerSoftwareCursor)
        return;
    m_vrrLocalResume.reset();
    m_vrrLocalResumeFailed = false;
    if (m_vrrPresentation) {
        cancelVrrPresentation();
        m_vrrRecoveryRequested = true;
    }
    ++m_vrrAuthorityEpoch;
    m_peerCursorCleared = false;
    ++m_secureGeneration;
    m_vrrNativeDark = false;
    m_vrrCursorCleared = false;
    m_lastPresentedSecure = false;
}

bool DrmOutput::checkAssignedCursorPlanes(CursorPlaneCheck check, bool requireCursor,
                                         bool strictCursorInventory,
                                         const std::set<uint32_t> &changingCrtcs,
                                         bool preserveLegacyCursor) const
{
    // A blocking configuration for a full device batch may replace planes
    // inherited on a different participating CRTC. Single-route recovery
    // and the private software-cursor policy never borrow this authority.
    const auto attachmentAllowed = [&](uint64_t crtc) {
        return crtc <= UINT32_MAX && (!crtc || crtc == m_config.crtcId
                || (!strictCursorInventory && changingCrtcs.contains(uint32_t(crtc))));
    };
    const bool skipLegacyCursor = !strictCursorInventory && preserveLegacyCursor
            && check == CursorPlaneCheck::CanDetach;
    const auto topologyEpoch = m_backend ? m_backend->topologyEpoch() : 0;
    // An old master's plane can have migrated during a mastership gap.
    // Check the *current* native plane identity and attachment whenever
    // admission, modesetting or recovery would clear this assigned route.
    if (!m_sessionActive || !m_sessionActive())
        return false;
    bool foundCursor = false;
    size_t checkedPlaneCount = 0;
    for (const auto &plane : m_config.planes) {
        if (skipLegacyCursor && plane.type == DRM_PLANE_TYPE_CURSOR)
            continue; // unchanged by this enabled legacy atomic modeset
        ++checkedPlaneCount;
        if (!plane.canUseForCrtc(m_config.crtcIndex))
            return false;
        const auto properties = m_device->planeProperties(plane.id);
        for (const auto &name : requiredPlaneProperties())
            if (!properties.id(name) || properties.id(name) != plane.properties.id(name))
                return false;
        const auto crtc = properties.value("CRTC_ID");
        const auto fb = properties.value("FB_ID");
        if ((crtc == 0) != (fb == 0) || !attachmentAllowed(crtc))
            return false;
        const bool cursor = plane.type == DRM_PLANE_TYPE_CURSOR;
        if ((check == CursorPlaneCheck::AllDetached || (check == CursorPlaneCheck::CursorDetached && cursor))
            && (crtc != 0 || fb != 0))
            return false;
        foundCursor |= cursor;
    }
    if (!m_backend)
        return !requireCursor || foundCursor; // fake has only its explicit assigned inventory

    // DRM mastership can change resources as well as attachments. Verify the
    // current CRTC index and full compatible cursor inventory. A compatible
    // cursor that is not assigned here may legitimately belong to a second
    // CRTC. Prove its distinct assignment, never write its properties here.
    if (topologyEpoch != m_backend->topologyEpoch())
        return false;
    const int fd = m_device->fd();
    const std::unique_ptr<drmModeRes, decltype(&drmModeFreeResources)> resources(
            drmModeGetResources(fd), drmModeFreeResources);
    if (!resources || m_config.crtcIndex < 0 || m_config.crtcIndex >= resources->count_crtcs
        || m_config.crtcIndex >= 32 || resources->crtcs[m_config.crtcIndex] != m_config.crtcId)
        return false;
    // On reprobe the old retiring routes retain their claims until actual
    // Off. New proposed allocations may have the same plane IDs, but must
    // never substitute for the old peer assignment proof.
    auto routes = m_backend->allOutputs(m_retiring);
    if (std::find(routes.begin(), routes.end(), this) == routes.end())
        routes = m_backend->allOutputs(!m_retiring);
    if (std::find(routes.begin(), routes.end(), this) == routes.end())
        return false;
    struct PeerAssignment {
        DrmPlane plane;
        int crtcIndex;
        uint32_t crtcId;
    };
    std::map<uint32_t, PeerAssignment> peerAssignments;
    std::set<uint32_t> claimedPlanes;
    std::set<uint32_t> claimedCrtcs {m_config.crtcId};
    for (const auto &plane : m_config.planes)
        if (!claimedPlanes.insert(plane.id).second)
            return false;
    for (const auto *route : routes) {
        if (route == this || route->m_device != m_device)
            continue;
        const auto &config = route->m_config;
        if (config.crtcIndex < 0 || config.crtcIndex >= resources->count_crtcs
            || config.crtcIndex >= 32 || resources->crtcs[config.crtcIndex] != config.crtcId
            || !claimedCrtcs.insert(config.crtcId).second)
            return false;
        for (const auto &plane : config.planes) {
            if (!claimedPlanes.insert(plane.id).second)
                return false; // no unique owner
            peerAssignments.emplace(plane.id, PeerAssignment {plane, config.crtcIndex, config.crtcId});
        }
    }
    const std::unique_ptr<drmModePlaneRes, decltype(&drmModeFreePlaneResources)> inventory(
            drmModeGetPlaneResources(fd), drmModeFreePlaneResources);
    if (!inventory)
        return false;
    std::set<uint32_t> currentAssigned;
    for (uint32_t i = 0; i < inventory->count_planes; ++i) {
        const std::unique_ptr<drmModePlane, decltype(&drmModeFreePlane)> native(
                drmModeGetPlane(fd, inventory->planes[i]), drmModeFreePlane);
        if (!native)
            return false;
        const auto assigned = std::find_if(m_config.planes.begin(), m_config.planes.end(),
                [&](const auto &plane) { return plane.id == native->plane_id; });
        const bool compatible = native->possible_crtcs & (1u << m_config.crtcIndex);
        const bool attached = native->crtc_id == m_config.crtcId;
        if (skipLegacyCursor && assigned != m_config.planes.end() && assigned->type == DRM_PLANE_TYPE_CURSOR)
            continue;
        if (!compatible && !attached && assigned == m_config.planes.end())
            continue;
        const auto properties = DrmPropertyMap::fromObject(fd, native->plane_id, DRM_MODE_OBJECT_PLANE);
        if (!properties.id("type") || !properties.id("CRTC_ID") || !properties.id("FB_ID")
            || properties.value("CRTC_ID") != native->crtc_id
            || properties.value("FB_ID") != native->fb_id)
            return false;
        DrmPlane current;
        current.id = native->plane_id;
        current.type = properties.value("type");
        current.possibleCrtcs = native->possible_crtcs;
        current.properties = properties;
        const bool cursor = current.type == DRM_PLANE_TYPE_CURSOR;
        if (assigned == m_config.planes.end()) {
            if (skipLegacyCursor && cursor)
                continue; // no change to the inherited/legacy cursor plane
            const auto peer = peerAssignments.find(current.id);
            if (attached) {
                // That plane may be reassigned by the peer's request in a
                // complete blocking batch. Outside that batch it is unowned
                // here and no single-output Off may claim to detach it.
                if (strictCursorInventory || check != CursorPlaneCheck::CanDetach
                    || peer == peerAssignments.end()
                    || !changingCrtcs.contains(peer->second.crtcId)
                    || !peer->second.plane.matchesNativeAssignment(current, peer->second.crtcIndex,
                                                                   m_config.crtcId))
                    return false;
            } else if (strictCursorInventory && compatible && cursor) {
                if (peer == peerAssignments.end()
                    || !peer->second.plane.matchesNativeAssignment(current, peer->second.crtcIndex,
                                                                   peer->second.crtcId))
                    return false;
                foundCursor = true; // compatible cursor proved to belong elsewhere
            }
        } else {
            // The assigned plane's identity/possible_crtcs must still match,
            // even when the current attachment belongs to a participant.
            if (!attachmentAllowed(native->crtc_id)
                || !assigned->matchesNativeAssignment(current, m_config.crtcIndex,
                                                       native->crtc_id ? native->crtc_id : m_config.crtcId)
                || ((check == CursorPlaneCheck::AllDetached || (check == CursorPlaneCheck::CursorDetached && cursor))
                    && (native->crtc_id != 0 || native->fb_id != 0)))
                return false;
            currentAssigned.insert(assigned->id);
        }
    }
    return (!requireCursor || foundCursor) && currentAssigned.size() == checkedPlaneCount
            && topologyEpoch == m_backend->topologyEpoch();
}

bool DrmOutput::recordPrivateCursorClear(uint64_t authority, bool off)
{
    // Only an accepted blocking commit gets here. Invalidate the old witness
    // before reading; recheck the active authority *after* the fresh inventory.
    m_vrrCursorCleared = false;
    const auto check = off ? CursorPlaneCheck::AllDetached : CursorPlaneCheck::CursorDetached;
    if (authority != m_vrrAuthorityEpoch || !checkAssignedCursorPlanes(check)
        || !m_sessionActive || !m_sessionActive() || authority != m_vrrAuthorityEpoch)
        return false;
    m_vrrCursorClearEpoch = authority;
    m_vrrCursorCleared = true;
    if (m_atomicCursor)
        m_atomicCursor->clearCache(); // old native frame leases retire independently
    return true;
}

bool DrmOutput::privateCursorClearKnown() const
{
    // This is the initial accepted *legacy* detach witness for the native
    // authority epoch, not a live readback of FB_ID == 0. The private
    // transaction may have attached its own trusted cursor since then.
    const auto confirmed = [this] {
        return m_vrrPrivatePath && m_vrrCursorCleared
                && m_vrrCursorClearEpoch == m_vrrAuthorityEpoch;
    };
    return confirmed() && m_sessionActive && m_sessionActive() && confirmed();
}

bool DrmOutput::privateSoftwareCursorReady() const
{
    // A proved dark recovering CRTC has no cursor plane on screen. Do not
    // suppress a healthy peer's software cursor while this one resumes.
    if ((hasPendingVrrLocalResume() || hasFailedVrrLocalResume())
        && !m_enabled && !m_retiring && !*m_vrrDeviceAuthorityFault
        && verifiedPrivateDark() && !m_enabled && !*m_vrrDeviceAuthorityFault
        && (hasPendingVrrLocalResume() || hasFailedVrrLocalResume()))
        return true;
    return !*m_vrrDeviceAuthorityFault && privateCursorClearKnown()
            && !*m_vrrDeviceAuthorityFault && !m_retiring
            && !m_vrrRecoveryBlocked && !m_vrrRecoveryRequested;
}

bool DrmOutput::ordinarySoftwareCursorReady() const
{
    // An accepted atomic detach, not the legacy cursor's visibility flag,
    // witnesses that a peer can draw a compositor cursor.
    const auto confirmed = [this] {
        return m_peerSoftwareCursor && m_peerCursorCleared && ordinaryPeerDeviceAuthorityCurrent()
                && m_peerCursorDeviceFault == *m_vrrDeviceAuthorityFault
                && m_peerCursorNativeEpoch == m_nativeEpoch
                && m_peerCursorAuthorityEpoch == m_vrrAuthorityEpoch
                && (!m_backend || m_peerCursorTopologyEpoch == m_backend->topologyEpoch())
                && (!m_cursor || !m_cursor->isVisible()) && !m_retiring;
    };
    return confirmed() && m_sessionActive && m_sessionActive() && confirmed();
}

void DrmOutput::restoreOrdinaryHardwareCursor()
{
    if (m_vrrPrivatePath || !m_peerSoftwareCursor || m_configuring || m_peerCursorPending
        || !ordinaryPeerDeviceAuthorityCurrent())
        return;
    m_peerSoftwareCursor = false;
    m_peerCursorCleared = false;
    if (m_scanout)
        m_scanout->setHardwareCursor(m_cursor != nullptr);
}

bool DrmOutput::verifiedPrivateDark() const
{
    const auto dark = [this] {
        return m_vrrNativeDark && m_vrrDarkEpoch == m_vrrAuthorityEpoch
                && m_vrrDarkDeviceFault == *m_vrrDeviceAuthorityFault;
    };
    return dark() && privateCursorClearKnown() && dark();
}

bool DrmOutput::verifyPrivateOff(bool connectorExists)
{
    // Queries and blocking KMS commits can dispatch callbacks. Keep the
    // owner transaction guarded throughout, including the early dark check.
    const auto weak = weakPtr();
    struct Busy {
        base::WeakPtr<DrmOutput> output;
        bool old;
        ~Busy() { if (output) output->m_vrrFrameBusy = old; }
    } offGuard {weak, std::exchange(m_vrrFrameBusy, true)};
    const auto fail = [&] {
        if (weak)
            latchVrrDeviceAuthorityFault();
        return false;
    };
    if (!m_sessionActive || !m_sessionActive()) {
        if (weak)
            invalidateVrrNativeAuthority();
        return fail();
    }
    if (!weak)
        return false;
    if (verifiedPrivateDark())
        return true;
    if (!weak)
        return false;
    const auto epoch = m_vrrAuthorityEpoch;
    const auto nativeEpoch = m_nativeEpoch;
    if (!m_scanout || !m_scanout->hasPrimaryPlane()
        || !checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach))
        return fail();
    if (!weak)
        return false;
    const bool active = m_sessionActive && m_sessionActive();
    if (!weak)
        return false;
    if (!active || epoch != m_vrrAuthorityEpoch || nativeEpoch != m_nativeEpoch)
        return fail();

    std::vector<PlaneContent> planes;
    // This output exclusively owns its assigned planes. Clear every one,
    // including cursor, and this CRTC/connector in one blocking request;
    // no unrelated CRTC participates in local recovery.
    for (const DrmPlane &plane : m_config.planes) {
        PlaneContent disabled;
        disabled.planeId = plane.id;
        planes.push_back(std::move(disabled));
    }
    auto request = m_scanout->buildRequest(planes, true, 0, true);
    if (!connectorExists)
        std::erase_if(request.properties, [this](const auto &property) {
            return property.objectId == m_config.connectorId;
        });
    if (!m_device->atomicCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
        return fail();
    if (!weak)
        return false;
    m_scanout->m_activePlanes.clear();
    const bool darkDeviceFault = *m_vrrDeviceAuthorityFault;
    const bool clear = recordPrivateCursorClear(epoch, true);
    if (!weak)
        return false;
    m_vrrNativeDark = clear && epoch == m_vrrAuthorityEpoch && nativeEpoch == m_nativeEpoch
            && darkDeviceFault == *m_vrrDeviceAuthorityFault;
    m_vrrDarkEpoch = epoch;
    m_vrrDarkDeviceFault = darkDeviceFault;
    if (m_vrrNativeDark) {
        m_scanout->recordFixedRefresh();
    } else {
        m_scanout->m_acceptedVrrHint.reset();
        latchVrrDeviceAuthorityFault();
    }
    // Blocking Off accepted: former owned FBs may retire, even if subsequent
    // authority loss means the new master's darkness cannot be trusted.
    return true;
}

void DrmOutput::setVrrLocalResumeQuery(VrrLocalResumeQuery query)
{
    ++m_vrrLocalResumeQueryGeneration;
    m_vrrLocalResume.reset();
    m_vrrLocalResumeFailed = false;
    m_vrrLocalResumeQuery = std::move(query);
}

void DrmOutput::reevaluateVrrLocalResume()
{
    postVrrLocalResume();
}

void DrmOutput::retargetVrrLocalResume(uint64_t previousGeneration, uint64_t confirmedGeneration)
{
    // The runtime just confirmed a distinct logical publication for the
    // same native route. Never repurpose a stale, failed, picked-up or
    // security-canceled request, and never create a replacement allocation.
    if (!m_vrrLocalResume || previousGeneration == confirmedGeneration
        || m_vrrLocalResume->desiredGeneration != previousGeneration
        || m_vrrLocalResume->epoch != privateEpoch()
        || m_vrrLocalResume->secureGeneration != m_secureGeneration
        || m_vrrLocalResume->queryGeneration != m_vrrLocalResumeQueryGeneration
        || m_vrrLocalResumeTried || m_vrrLocalResumeFailed || m_enabled || m_blanked
        || m_secureScanout || m_retiring || m_vrrRecoveryBlocked || m_vrrRecoveryRequested
        || *m_vrrDeviceAuthorityFault || !m_vrrNativeDark || m_vrrDarkEpoch != m_vrrAuthorityEpoch)
        return;
    // This does not query native state or run a modeset inside publication.
    // resumeVrrLocally still rechecks all owner, session and cursor proofs
    // and the exact current desired authority before its one bounded attempt.
    m_vrrLocalResume->desiredGeneration = confirmedGeneration;
    postVrrLocalResume();
}

void DrmOutput::scheduleVrrRecoveryReprobe(const PrivateEpoch &epoch)
{
    // A real device-authority fault already posted the shared reprobe once;
    // retain the injectable schedule fallback for fake-device tests.
    if (!m_scheduleRecoveryReprobe || m_retiring || (m_backend && *m_vrrDeviceAuthorityFault))
        return;
    auto schedule = m_scheduleRecoveryReprobe;
    schedule([weak = weakPtr(), epoch] {
        const auto *output = weak.get();
        if (!output || output->privateEpoch() != epoch || output->m_retiring
            || !output->m_sessionActive || !output->m_sessionActive())
            return false;
        output = weak.get();
        return output && output->privateEpoch() == epoch && !output->m_retiring;
    });
}

void DrmOutput::postVrrLocalResume()
{
    if (!m_vrrLocalResume || m_vrrLocalResumePosted || privateFrameTransactionActive())
        return;
    m_vrrLocalResumePosted = true;
    const auto epoch = m_vrrLocalResume->epoch;
    const auto queryGeneration = m_vrrLocalResume->queryGeneration;
    core::mainLoop()->post([weak = weakPtr(), epoch, queryGeneration] {
        auto *output = weak.get();
        if (!output)
            return;
        output->m_vrrLocalResumePosted = false;
        if (!output->m_vrrLocalResume)
            return;
        if (output->m_vrrLocalResume->epoch != epoch
            || output->m_vrrLocalResume->queryGeneration != queryGeneration) {
            output->postVrrLocalResume(); // New token, not the stale request.
            return;
        }
        if (output->privateFrameTransactionActive())
            return; // Its settlement hook posts the remaining request.
        output->resumeVrrLocally();
    });
}

void DrmOutput::markVrrLocalResumeFailed()
{
    // One bounded local attempt. With independently proved darkness there
    // is no reason to reset another CRTC or poison the device's authority.
    // Leave the affected route explicit and dark until a valid targeted
    // layout/power transaction restores fixed rendering.
    m_vrrLocalResume.reset();
    m_vrrLocalResumeFailed = true;
    CF_WARNING(cfDrm) << "Local fixed recovery failed for" << name()
                      << "; keeping verified dark until explicit reconfiguration";
}

void DrmOutput::resumeVrrLocally()
{
    if (!m_vrrLocalResume || privateFrameTransactionActive())
        return;
    const auto request = *m_vrrLocalResume;
    const auto weak = weakPtr();
    const auto same = [&] {
        return m_vrrLocalResume && m_vrrLocalResume->epoch == request.epoch
                && m_vrrLocalResume->queryGeneration == request.queryGeneration
                && m_vrrLocalResume->desiredGeneration == request.desiredGeneration
                && privateEpoch() == request.epoch
                && m_secureGeneration == request.secureGeneration
                && m_vrrLocalResumeQueryGeneration == request.queryGeneration;
    };
    const auto canResume = [&] {
        return same() && m_vrrPrivatePath && !m_enabled && !m_blanked && !m_secureScanout
                && !m_retiring && !m_vrrRecoveryBlocked && !m_vrrRecoveryRequested
                && !*m_vrrDeviceAuthorityFault && !m_vrrLocalResumeTried
                && m_vrrLocalResumeQuery && !m_bufferFrame && m_events.empty()
                && !m_vrrPresentation && m_outstanding.empty()
                && m_pendingFrame.planes.empty() && m_scanoutFrame.planes.empty()
                && !m_pendingFrame.composited && !m_scanoutFrame.composited && !m_queuedFrame
                && m_scheduler.pendingFrames() == 0
                && m_scheduler.timingMode() != render::OutputScheduler::TimingMode::RecoveryRequired;
    };
    if (!canResume()) {
        m_vrrLocalResume.reset();
        return;
    }
    bool lostDark = false;
    bool desiredCurrent = false;
    bool deferred = false;
    {
        struct Busy {
            base::WeakPtr<DrmOutput> output;
            bool old;
            ~Busy() { if (output) output->m_vrrFrameBusy = old; }
        } guard {weak, std::exchange(m_vrrFrameBusy, true)};
        auto query = m_vrrLocalResumeQuery;
        const auto desired = query();
        if (!weak)
            return;
        const bool dark = verifiedPrivateDark();
        if (!weak)
            return;
        lostDark = same() && !dark;
        desiredCurrent = dark && canResume() && desired && desired->generation == request.desiredGeneration
                && m_vrrNativeDark && m_vrrDarkEpoch == m_vrrAuthorityEpoch;
        deferred = desiredCurrent && !desired->ready;
    }
    if (!weak)
        return;
    if (!same()) {
        // A reentrant publication may have confirmed a new geometry-only
        // token while this attempt was busy. Discard the old observation,
        // not the newer request, and recheck from the start next turn.
        postVrrLocalResume();
        return;
    }
    if (lostDark) {
        m_vrrLocalResume.reset();
        latchVrrDeviceAuthorityFault();
        scheduleVrrRecoveryReprobe(request.epoch);
        return;
    }
    // A transient runtime transaction preserves this exact ticket, but
    // cannot observe it as ready. Runtime explicitly re-evaluates at settle.
    if (deferred)
        return;
    // A desired power/layout/secure change is normal cancellation.
    if (!desiredCurrent) {
        m_vrrLocalResume.reset();
        return;
    }
    m_vrrLocalResume.reset();
    m_vrrLocalResumeTried = true; // At most one local attempt per allocation.
    const bool resumed = enable(); // Fresh fixed native modeset on this output only.
    if (!weak)
        return;
    if (!resumed && privateEpoch() == request.epoch && !m_enabled) {
        const bool dark = verifiedPrivateDark();
        if (!weak || privateEpoch() != request.epoch)
            return;
        if (dark && !*m_vrrDeviceAuthorityFault) {
            markVrrLocalResumeFailed();
        } else {
            latchVrrDeviceAuthorityFault();
            scheduleVrrRecoveryReprobe(request.epoch);
        }
    }
    // If enable() itself recovered a newly accepted/failed image, its new
    // epoch owns the result. Never duplicate that recovery with this token.
}

void DrmOutput::recoverVrr(bool fault)
{
    if (!m_vrrPrivatePath || m_vrrRecoveryBlocked)
        return;
    const auto weak = weakPtr();
    struct Busy {
        base::WeakPtr<DrmOutput> output;
        bool old;
        void release()
        {
            if (output)
                output->m_vrrFrameBusy = old;
            output = nullptr;
        }
        ~Busy() { release(); }
    } guard {weak, std::exchange(m_vrrFrameBusy, true)};

    const auto oldEpoch = privateEpoch();
    const auto secureGeneration = m_secureGeneration;
    const auto queryGeneration = m_vrrLocalResumeQueryGeneration;
    auto query = m_vrrLocalResumeQuery;
    // A failed EGL allocation is not a VRR clock/timing fault. It cannot
    // be the source of a new fixed frame, even after a verified Off.
    // This only selects the replacement allocation; independent faults
    // retain the caller's native/timing fault classification.
    const bool targetFailed = discardedPoolUnresolved();
    const bool secureRecovery = std::exchange(m_vrrSecureRecoveryRequested, false)
            || m_secureScanout;
    const bool intendedOn = m_enabled && !m_blanked && !secureRecovery && !m_retiring;
    m_vrrRecoveryBlocked = true;
    m_vrrRecoveryRequested = false;
    m_vrrInhibited = true;
    if (fault)
        latchVrrFault();
    m_lastPresentedSecure = false;
    std::optional<VrrLocalResumeAuthority> desired;
    if (query && intendedOn && !*m_vrrDeviceAuthorityFault)
        desired = query();
    if (!weak)
        return;
    if (oldEpoch != privateEpoch() || secureGeneration != m_secureGeneration
        || queryGeneration != m_vrrLocalResumeQueryGeneration || m_vrrRecoveryRequested)
        desired.reset();

    m_wakeup.stop();
    m_scheduler.suspend();
    resetNativeSequenceEpoch();
    resetVrrEpoch(false);
    retireVrrEvents();
    const auto discarded = dropOutstandingFrames();
    if (!weak)
        return;
    const bool disabled = verifyPrivateOff();
    if (!weak)
        return;
    bool dark = false;
    bool fixed = false;
    if (disabled) {
        // Accepted blocking Off proves these former owners can retire.
        // Publish the disabled state before invoking their release observers.
        auto pending = std::move(m_pendingFrame);
        auto scanout = std::move(m_scanoutFrame);
        m_pendingFrame = SubmittedFrame();
        m_scanoutFrame = SubmittedFrame();
        m_bufferFrame = 0;
        m_enabled = false;
        clearAcceptedScene();
        retire(pending, render::SyncFence());
        if (!weak)
            return;
        retire(scanout, render::SyncFence());
        if (!weak)
            return;
        destroyModeBlob();
        // Recovery abandoned scene/EGL history. A retained render target
        // must not reuse partial damage from the discarded failed image.
        m_forceFrame = true;
        if (m_target)
            m_target->invalidate();
        dark = verifiedPrivateDark();
        if (!weak)
            return;
        if (dark)
            fixed = m_scheduler.establishFixedTiming();
        if (!weak)
            return;
        dark = dark && verifiedPrivateDark();
        if (!weak)
            return;
        if (!dark)
            latchVrrDeviceAuthorityFault();
        // A real local recovery may now resume the exact desired route; an
        // explicit Off/secure/layout transition remains admissible too.
        // Preserve legacy test/backend fallback semantics when no query.
        if (dark && !*m_vrrDeviceAuthorityFault && (query || !fault))
            m_vrrRecoveryBlocked = false;
    } else {
        // Unknown actual scanout ownership: retain BOTH native images and
        // escalate device authority, never attempt a local modeset.
        latchVrrDeviceAuthorityFault();
        if (m_scanout)
            m_scanout->m_acceptedVrrHint.reset();
    }

    const auto recoveryEpoch = privateEpoch();
    const bool secureTransition = std::exchange(m_vrrSecureRecoveryRequested, false)
            || secureRecovery || m_secureScanout || m_secureGeneration != secureGeneration;
    const bool localCandidate = !secureTransition && query && desired && dark && !*m_vrrDeviceAuthorityFault
            && !m_vrrRecoveryRequested && !m_retiring && !m_secureScanout && !m_blanked
            && m_secureGeneration == secureGeneration
            && m_vrrLocalResumeQueryGeneration == queryGeneration
            && std::get<2>(oldEpoch) == m_vrrAuthorityEpoch;
    if (localCandidate && !targetFailed) {
        if (!fixed || m_vrrLocalResumeTried)
            markVrrLocalResumeFailed();
        else
            m_vrrLocalResume = VrrLocalResume {recoveryEpoch, secureGeneration, queryGeneration,
                    desired->generation};
    }
    if (dark)
        m_vrrRecoveryRequested = false; // No pending owner remains to recover.
    guard.release();
    m_presentations.discontinuity();
    for (auto frame : discarded) {
        m_presentations.abandon(frame);
        if (!weak)
            return;
        frameDiscarded(frame);
        if (!weak)
            return;
    }
    // Observer callbacks can explicitly power Off, remap or replace the native
    // route. Keep the recovery's original epoch; never reopen such a route.
    if (m_vrrLocalResume) {
        postVrrLocalResume();
    } else if (secureTransition || !query || !dark || *m_vrrDeviceAuthorityFault
               || (targetFailed && localCandidate)) {
        // Secure transitions deliberately use the same authoritative
        // system-wide reprobe as before local timing recovery existed.
        // A verified native Off is safe but not an explicit power Off;
        // the lockscreen must still be drawable and later unlockable.
        scheduleVrrRecoveryReprobe(recoveryEpoch);
    }
    if (weak)
        CF_WARNING(cfDrm) << "Experimental VRR timing recovery for" << name()
                          << (dark ? "established a verified fixed disabled route" : "requires native reprobe");
}

void DrmOutput::warmUp()
{
    if (m_retiring || m_blanked)
        return;
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
}

void DrmOutput::armWakeup()
{
    postDeferredColorTransform();
    const auto deadline = m_scheduler.deadline();
    if (!deadline || !canScheduleImages() || ordinaryPhasePending()) {
        m_wakeup.stop();
        return;
    }
    // Damage cannot push a deadline back; a flip that moved the slots can
    // bring it forward.
    if (m_wakeup.isActive() && *deadline >= m_armedDeadline)
        return;
    m_armedDeadline = *deadline;
    // Rounded down: OutputScheduler::begin() takes a wakeup within its slack
    // of the deadline, where rounding up would start the frame late.
    const auto remaining = *deadline - m_now();
    const auto ms = m_scheduler.timingMode() == render::OutputScheduler::TimingMode::Fixed
            ? std::chrono::floor<std::chrono::milliseconds>(remaining).count()
            : std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    m_wakeup.start(std::chrono::milliseconds(std::max<int64_t>(0, ms)));
}

uint64_t DrmOutput::aimedNs() const
{
    if (m_vrrPrivatePath && m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed)
        return 0; // Not a prediction of a variable refresh.
    const auto aimed = m_scheduler.frameTime() + m_scheduler.period();
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(aimed.time_since_epoch())
                           .count());
}

void DrmOutput::wakeup()
{
    if (m_nativeFrameBusy || m_vrrFrameBusy || privateFrameTransactionActive())
        return;
    const auto weak = weakPtr();
    auto frameGuard = std::make_unique<NativeBusyGuard>(*this);
    if (m_ordinaryRecoveryRequested) {
        frameGuard.reset();
        settleOrdinaryRecovery();
        return;
    }
    if (m_vrrRecoveryRequested) {
        frameGuard.reset();
        recoverVrr();
        return;
    }
    // The seat can become inactive after a deadline was armed, including
    // during a failed native ioctl's callbacks. Do not retry that route.
    if (!canScheduleImages() || ordinaryPhasePending()) {
        frameGuard.reset();
        if (m_vrrPrivatePath && !m_retiring && m_enabled
            && (m_vrrPresentation || *m_vrrDeviceAuthorityFault))
            recoverVrr();
        else {
            postVrrLocalResume();
            postVrrContinuation();
        }
        return;
    }
    const uint64_t nativeEpoch = m_nativeEpoch;
    const auto frame = m_scheduler.begin();
    const uint64_t fifoRequestEpoch = m_fifoClockEpoch;
    const uint64_t fifoRequestRoute = m_fifoRouteSerial;
    const bool fifoRequest = frame && !m_vrrPrivatePath
            && std::exchange(m_fifoOpportunityPending, false);
    const bool compositorChange = frame && std::exchange(m_compositorChange, false);
    const auto deferConfiguration = [&] {
        if (!frame || nativeEpoch != m_nativeEpoch || !canScheduleImages()
            || !m_configuring || !m_scheduler.isRendering(frame))
            return false;
        // TEST_ONLY or a rejected configuration may leave the old layout in
        // place. A nested wake must retain its demand, not consume it as an
        // idle frame while the transaction is in progress.
        m_compositorChange |= compositorChange;
        if (fifoRequest && fifoRequestEpoch == m_fifoClockEpoch && fifoRequestRoute == m_fifoRouteSerial)
            m_fifoOpportunityPending = true;
        m_scheduler.failed(frame); // no image attempted; bounded rearm, no notifications
        armWakeup();
        return true;
    };
    if (deferConfiguration()) {
        frameGuard.reset();
        if (!m_vrrPrivatePath)
            drainOrdinaryFlips();
        return;
    }
    m_cursorOnlyRequest.reset();
    auto demand = render::FrameDemand::Draw;
    if (frame && m_beginFrameCallback) {
        const double timeMs = std::chrono::duration<double, std::milli>(
                m_scheduler.sampleTime().time_since_epoch()).count();
        demand = m_beginFrameCallback(timeMs);
        if (m_forceFrame || (m_scheduler.timingMode() == render::OutputScheduler::TimingMode::Adaptive
                             && !vrrRouteEligible()))
            demand = render::FrameDemand::Draw;
    }
    if (deferConfiguration()) {
        frameGuard.reset();
        if (!m_vrrPrivatePath)
            drainOrdinaryFlips();
        return;
    }
    if (frame && ordinaryPhasePending() && nativeEpoch == m_nativeEpoch
        && m_scheduler.isRendering(frame)) {
        // A nested event arrived during beginFrame. Keep its older
        // accepted image and do not turn this selection into callbacks or
        // an ioctl before that phase has completed.
        m_compositorChange |= compositorChange;
        if (fifoRequest && fifoRequestEpoch == m_fifoClockEpoch && fifoRequestRoute == m_fifoRouteSerial)
            m_fifoOpportunityPending = true;
        m_scheduler.failed(frame);
        frameGuard.reset();
        armWakeup();
        drainOrdinaryFlips();
        return;
    }
    if (m_vrrPrivatePath && m_vrrRecoveryRequested) {
        frameGuard.reset();
        recoverVrr();
        return;
    }
    // beginFrame advances the compositor and may reenter native layout or
    // seat operations. Its old selection cannot render a replacement route.
    if (frame && (nativeEpoch != m_nativeEpoch || !canScheduleImages()
                  || m_configuring || !m_scheduler.isRendering(frame))) {
        if (nativeEpoch == m_nativeEpoch && m_scheduler.isRendering(frame))
            m_scheduler.skipped(frame); // no callback/presentation: it never drew
        frameGuard.reset();
        if (m_ordinaryRecoveryRequested)
            settleOrdinaryRecovery();
        armWakeup();
        if (!m_vrrPrivatePath)
            drainOrdinaryFlips();
        return;
    }
    const bool wantedCursorOnly = demand == render::FrameDemand::CursorOnly
            || demand == render::FrameDemand::CursorOnlyWithCallbacks;
    auto cursorOnlyRequest = std::exchange(m_cursorOnlyRequest, std::nullopt);
    const auto cursorResult = frame && wantedCursorOnly && cursorOnlyRequest
            ? submitCursorOnly(frame, *cursorOnlyRequest) : CursorSubmitResult::Repaint;
    if (cursorResult == CursorSubmitResult::Unchanged)
        demand = demand == render::FrameDemand::CursorOnlyWithCallbacks
                ? render::FrameDemand::CallbacksOnly : render::FrameDemand::None;
    if (frame && demand != render::FrameDemand::Draw
        && (!wantedCursorOnly || cursorResult == CursorSubmitResult::Unchanged)) {
        m_scheduler.skipped(frame, demand == render::FrameDemand::None
                ? render::OutputScheduler::SkipKind::NoWork
                : render::OutputScheduler::SkipKind::Serviced);
        frameGuard.reset();
        if (fifoRequest && fifoRequestEpoch == m_fifoClockEpoch
            && fifoRequestRoute == m_fifoRouteSerial && fifoPacingAvailable()) {
            // Do not substitute an idle latch for an accepted/pending image,
            // an older modeset, or a frame queued in userspace. The actual
            // retirement wakes this once, not a polling timer.
            if (m_bufferFrame || m_queuedFrame || !m_events.empty()
                || m_scheduler.pendingFrames())
                m_fifoIdleDeferred = true;
            else {
                base::AutoReset<uint64_t> selection(m_fifoSelectingGeneration, frame);
                base::AutoReset<uint64_t> epoch(m_fifoSelectingEpoch, fifoRequestEpoch);
                base::AutoReset<uint64_t> route(m_fifoSelectingRouteSerial, fifoRequestRoute);
                base::AutoReset<bool> image(m_fifoSelectingImage, false);
                base::AutoReset<bool> captured(m_fifoSelectingCaptured, false);
                fifoIdleOpportunity(frame);
            }
        }
        if (demand == render::FrameDemand::CallbacksOnly) {
            ++m_callbacksOnlySkips;
            frameCallbacksDue();
        }
    } else if (frame) {
        const auto started = m_now();
        const bool cursorOnly = cursorResult == CursorSubmitResult::Accepted;
        bool attemptedContent = false;
        bool targetUnavailable = false;
        bool rendered = cursorOnly;
        if (!cursorOnly && !m_vrrRecoveryRequested && !m_ordinaryRecoveryRequested
            && nativeEpoch == m_nativeEpoch && canScheduleImages() && m_scheduler.isRendering(frame)) {
            // A rejected cursor-only candidate never replaced the content.
            // A complete repaint can safely use a software cursor instead.
            if (wantedCursorOnly && m_target)
                m_target->invalidate();
            attemptedContent = true;
            rendered = renderFrame(frame, false, targetUnavailable, wantedCursorOnly);
        }
        frameGuard.reset();
        if (!weak)
            return;
        if (rendered) {
            const SubmittedFrame *owner = m_bufferFrame == frame ? &m_pendingFrame
                    : m_queuedFrame && m_queuedFrame->frame == frame ? &m_queuedFrame->submitted : nullptr;
            const bool directPrimary = owner && !owner->planes.empty()
                    && owner->planes.front().isDirectScanout();
            // A policy callback may withdraw client-plane permission inside
            // an accepted ioctl. Keep its lease but force the replacement.
            m_forceFrame = directPrimary && !m_directScanoutEnabled;
            const bool submitted = m_scheduler.submitted(frame, !cursorOnly && !directPrimary);
            if (m_vrrPrivatePath && (m_vrrRecoveryRequested || !submitted)) {
                recoverVrr();
                return;
            }
            const bool notified = notifyVrrSubmission(frame, false)
                    && notifyOrdinarySubmission(frame, false);
            if (!weak)
                return;
            if (!notified) {
                settleOrdinaryRecovery();
                if (!m_vrrPrivatePath && !m_ordinaryRecoveryRequested)
                    drainOrdinaryFlips();
                armWakeup();
                return;
            }
            if (!submitted) {
                requestOrdinaryRecovery(m_enabled);
                settleOrdinaryRecovery();
                return;
            }
            const auto epoch = privateEpoch();
            const auto generation = m_secureGeneration;
            const auto fifoRoute = m_fifoRouteSerial;
            const auto topology = m_backend ? m_backend->topologyEpoch() : 0;
            const auto current = [&] {
                return weak && privateEpoch() == epoch && m_secureGeneration == generation
                        && m_fifoRouteSerial == fifoRoute
                        && (!m_backend || m_backend->topologyEpoch() == topology)
                        && !m_ordinaryRecoveryRequested && !m_vrrRecoveryRequested
                        && std::ranges::find(m_outstanding, frame) != m_outstanding.end();
            };
            if (!current()) {
                armWakeup();
                return;
            }
            // An accepted FIFO observer can run a nested event loop, change
            // lock state or replace the logical route. Retain the native
            // owner and only notify the exact still-current selection.
            {
                NativeBusyGuard notifyBusy(*this);
                if (!m_vrrPrivatePath && m_bufferFrame == frame)
                    acceptFifoSelection(frame);
                if (current() && cursorOnly) {
                    if (demand == render::FrameDemand::CursorOnlyWithCallbacks) {
                        // Independent callback-only debt has no native
                        // presentation token and needs neither a GPU draw
                        // nor a synthetic image completion.
                        ++m_callbacksOnlySkips;
                        frameCallbacksDue();
                    }
                } else if (current()) {
                    frameDrawn(frame, aimedNs());
                }
                if (current() && !cursorOnly && compositorChange && compositorFrameDrawn) {
                    auto drawn = compositorFrameDrawn;
                    drawn();
                }
            }
            if (!weak)
                return;
            if (!current()) {
                settlePrivateConfiguration();
                if (!m_vrrPrivatePath && !m_ordinaryRecoveryRequested)
                    drainOrdinaryFlips();
                armWakeup();
                return;
            }
            const auto took = m_now() - started;
            if (!cursorOnly && took > m_scheduler.period()) {
                CF_DEBUG(cfDrm) << "Composited frame" << frame << "for" << m_config.name << "in"
                                << std::chrono::duration<double, std::milli>(took).count()
                                << "ms, longer than its refresh period";
            }
        } else {
            if (m_ordinaryRecoveryRequested) {
                m_scheduler.suspend();
                settleOrdinaryRecovery();
                return;
            }
            if (m_vrrRecoveryRequested
                || (m_vrrPrivatePath && ((m_target && m_target->requiresRecreation())
                        || m_scheduler.timingMode() != render::OutputScheduler::TimingMode::Fixed))) {
                // A final private draw can fail after paint or EGL swap and
                // before the native ioctl. Scene damage is already consumed;
                // the fixed-only failure retry cannot repair a variable or
                // reanchor epoch. Retain the actual native owner and recover
                // through verified blocking Off, never an idle fake success.
                recoverVrr(!m_vrrSecureRecoveryRequested
                           && (m_vrrRecoveryRequested || !targetUnavailable));
                return;
            }
            if (wantedCursorOnly && !attemptedContent) {
                // Authority changed before a content selection. There is
                // no compositor token to discard for this internal work.
                if (nativeEpoch == m_nativeEpoch && m_scheduler.isRendering(frame))
                    m_scheduler.skipped(frame);
                armWakeup();
                return;
            }
            // Only a final failed image, not an intermediate plane rejection
            // whose compositor fallback works, owes another real frame.
            const bool retry = markFailedImage(nativeEpoch);
            std::erase(m_outstanding, frame);
            frameDiscarded(frame);
            if (fifoRequest && fifoRequestEpoch == m_fifoClockEpoch
                && fifoRequestRoute == m_fifoRouteSerial && fifoPacingAvailable())
                m_fifoOpportunityPending = true; // retain the existing retry/backoff
            m_scheduler.failed(frame);
            if (retry)
                requestFailedImageRetry(nativeEpoch);
        }
    }
    frameGuard.reset();
    if (m_ordinaryRecoveryRequested) {
        settleOrdinaryRecovery();
        return;
    }
    if (m_vrrPrivatePath && m_vrrRecoveryRequested) {
        recoverVrr();
        return;
    }
    postVrrContinuation();
    if (!m_vrrPrivatePath) {
        const auto weak = weakPtr();
        drainOrdinaryFlips();
        if (!weak)
            return;
    }
    armWakeup();
}

bool DrmOutput::renderFrame(uint64_t frame, bool modeset, bool &targetUnavailable,
                            bool forceSoftwareCursor)
{
    bool prepared = false;
    // Metadata admission is useful on a route already proven to scan out.
    // Avoid a second whole-scene plan for ordinary GPU/hybrid desktop frames;
    // those and the first direct transition retain their established path.
    const bool metadataEligible = !modeset && !forceSoftwareCursor && !m_secureScanout
            && !blendsColorTransform() && m_directScanoutEnabled && m_scanoutMetadataCallback
            && m_scanout && m_scanoutPlanner && !m_bufferFrame
            && !m_scanoutFrame.planes.empty() && m_scanoutFrame.planes.front().isDirectScanout();
    // Private timing uses the same exact native ownership for direct and
    // composited images, but never acquires a public FIFO selection lease.
    if (m_vrrPrivatePath) {
        if (forceSoftwareCursor)
            return renderAttempt(frame, modeset, false, prepared, targetUnavailable, 0, true, nullptr, nullptr, false);
        const uint64_t nativeEpoch = m_nativeEpoch;
        const uint64_t authorityEpoch = m_vrrAuthorityEpoch;
        const uint64_t secureGeneration = m_secureGeneration;
        const uint64_t topologyEpoch = m_backend ? m_backend->topologyEpoch() : 0;
        const auto current = [&] {
            return !targetUnavailable && !m_vrrRecoveryRequested && !m_vrrRecoveryBlocked && canScheduleImages()
                    && nativeEpoch == m_nativeEpoch && authorityEpoch == m_vrrAuthorityEpoch
                    && secureGeneration == m_secureGeneration && m_scheduler.isRendering(frame)
                    && (!m_backend || m_backend->topologyEpoch() == topologyEpoch);
        };
        bool retryCursor = false, retryDirect = false, metadataDirect = false;
        if (metadataEligible) {
            if (renderAttempt(frame, modeset, true, prepared, targetUnavailable, 0, false, &retryCursor,
                              &retryDirect, true, true, &metadataDirect))
                return true;
            if (!current())
                return false;
        }
        if (!metadataDirect && renderAttempt(frame, modeset, m_directScanoutEnabled, prepared, targetUnavailable, 0, false,
                                             &retryCursor, &retryDirect))
            return true;
        if (!current())
            return false;
        retryDirect |= metadataDirect;
        if (retryDirect) {
            // Direct rejection never installed a native owner. Try the GPU
            // primary with its separately validated hardware cursor, if
            // still eligible. A stale selection forces fresh preparation.
            m_target->invalidate();
            retryCursor = false;
            if (renderAttempt(frame, modeset, false, prepared, targetUnavailable, 0, true, &retryCursor,
                              nullptr, true))
                return true;
        }
        if (!retryCursor || !current())
            return false;
        // A cursor rejection never installed the proposed cursor. Repaint
        // the real GPU image including the software cursor. This is the
        // final bounded retry, not a loop of alternate native commits.
        m_target->invalidate();
        return renderAttempt(frame, modeset, false, prepared, targetUnavailable, 0, true, nullptr, nullptr, false);
    }
    const uint64_t nativeEpoch = m_nativeEpoch;
    const uint64_t fifoSelectionEpoch = m_fifoClockEpoch;
    base::AutoReset<uint64_t> selection(m_fifoSelectingGeneration, frame);
    base::AutoReset<uint64_t> epoch(m_fifoSelectingEpoch, fifoSelectionEpoch);
    base::AutoReset<uint64_t> route(m_fifoSelectingRouteSerial, m_fifoRouteSerial);
    base::AutoReset<bool> image(m_fifoSelectingImage, true);
    base::AutoReset<bool> captured(m_fifoSelectingCaptured, false);
    bool metadataDirect = false;
    if (metadataEligible) {
        const auto secureGeneration = m_secureGeneration;
        const auto topology = m_backend ? m_backend->topologyEpoch() : 0;
        if (renderAttempt(frame, modeset, true, prepared, targetUnavailable, fifoSelectionEpoch, false,
                          nullptr, nullptr, true, true, &metadataDirect))
            return true;
        if (targetUnavailable || m_vrrPrivatePath || m_vrrRecoveryRequested || m_ordinaryRecoveryRequested
            || !canScheduleImages() || nativeEpoch != m_nativeEpoch || !m_scheduler.isRendering(frame)
            || ordinaryPhasePending() || secureGeneration != m_secureGeneration
            || (m_backend && m_backend->topologyEpoch() != topology))
            return false;
    }
    if (!metadataDirect && renderAttempt(frame, modeset, m_directScanoutEnabled, prepared, targetUnavailable, fifoSelectionEpoch))
        return true;
    if (targetUnavailable || (!prepared && !metadataDirect) || m_vrrPrivatePath || m_vrrRecoveryRequested
        || (!m_directScanoutEnabled && !metadataDirect) || !canScheduleImages() || nativeEpoch != m_nativeEpoch || !m_scheduler.isRendering(frame))
        return false;

    // A configuration that passed TEST_ONLY can still fail the real commit; the
    // frame is then composited.
    CF_WARNING(cfDrm) << "Hardware plane commit failed; compositing this frame instead";
    return renderAttempt(frame, modeset, false, prepared, targetUnavailable, fifoSelectionEpoch, true);
}

bool DrmOutput::renderAttempt(uint64_t frame, bool modeset, bool allowPromotion, bool &prepared,
                              bool &targetUnavailable, uint64_t fifoSelectionEpoch, bool retry, bool *retryCursor,
                              bool *retryDirect, bool allowAtomicCursor, bool metadataOnly,
                              bool *metadataDirect)
{
    const uint64_t secureGeneration = m_secureGeneration;
    const uint64_t topologyEpoch = m_backend ? m_backend->topologyEpoch() : 0;
    const bool secureAtPrepare = m_secureScanout;
    if (!canScheduleImages())
        return false;
    if (requestTargetRecovery()) {
        targetUnavailable = true;
        return false;
    }
    const uint64_t nativeEpoch = m_nativeEpoch;
    const uint64_t metadataAuthority = m_vrrAuthorityEpoch;
    const auto metadataCurrent = [&] {
        if (!metadataOnly)
            return true;
        const auto current = [&] {
            return m_scanoutMetadataCallback && m_directScanoutEnabled && !m_secureScanout
                    && !m_bufferFrame && secureGeneration == m_secureGeneration
                    && nativeEpoch == m_nativeEpoch && metadataAuthority == m_vrrAuthorityEpoch
                    && canScheduleImages() && m_scheduler.isRendering(frame) && !ordinaryPhasePending()
                    && (!m_backend || topologyEpoch == m_backend->topologyEpoch());
        };
        const auto veto = m_modeReuseVeto;
        return current() && !(veto && veto()) && current();
    };
    render::OutputRenderContext context;
    render::PresentationSubmission presentation;
    struct ResetCapture {
        render::Renderer *renderer = nullptr;

        ~ResetCapture()
        {
            if (!renderer)
                return;
            renderer->presentationSubmission = nullptr;
            renderer->frameTime = -1;
            renderer->framePeriod = 0;
            renderer->setNativeCursorNode(0);
        }
    } resetCapture;
    if (metadataOnly) {
        if (!m_scanoutMetadataCallback)
            return false;
        if (std::find(m_outstanding.begin(), m_outstanding.end(), frame) == m_outstanding.end())
            m_outstanding.push_back(frame);
        auto prepareMetadata = m_scanoutMetadataCallback;
        auto selectedContext = prepareMetadata(frame);
        if (!selectedContext)
            return false;
        // Do not set renderer state: it may be shared with another output.
        context = std::move(*selectedContext);
    } else {
        ++m_renderAttempts;
        ++m_gpuOutputBegins;
        if (!m_renderer->beginFrame(m_target.get())) {
            targetUnavailable = discardedPoolUnresolved();
            requestTargetRecovery();
            return false;
        }
        resetCapture.renderer = m_renderer;
        m_renderer->setNativeCursorNode(0);
        m_renderer->presentationSubmission = &presentation;
        m_renderer->frameTime = std::chrono::duration<double, std::milli>(
                                        m_scheduler.sampleTime().time_since_epoch()).count();
        m_renderer->framePeriod =
                std::chrono::duration<double, std::milli>(m_scheduler.period()).count();
        ++m_frameCount;
        if (std::find(m_outstanding.begin(), m_outstanding.end(), frame) == m_outstanding.end())
            m_outstanding.push_back(frame);
        if (!prepared && m_prepareCallback)
            m_prepareCallback(*m_renderer, frame);
        prepared = true;
        context = m_renderer->outputContext();
    }
    const auto cancelDraw = [&] {
        if (!metadataOnly)
            m_renderer->cancelFrame();
    };
    if (!metadataCurrent())
        return false;
    if (m_vrrPrivatePath && (secureGeneration != m_secureGeneration
                             || *m_vrrDeviceAuthorityFault || m_vrrRecoveryRequested || m_vrrRecoveryBlocked
                             || !m_sessionActive || !m_sessionActive())) {
        // Preparation can lose the seat or invalidate the secure generation
        // before cursor tint or any native image submission. Cancel GL and
        // leave old native owner references to the normal recovery path.
        cancelDraw();
        m_forceFrame = true;
        if (!m_sessionActive || !m_sessionActive()) {
            invalidateVrrNativeAuthority();
            m_vrrRecoveryRequested = true;
        } else if (vrrTimingActive() || *m_vrrDeviceAuthorityFault) {
            m_vrrRecoveryRequested = true;
        }
        return false;
    }

    // The primary plane's current framebuffer stands in for this frame's: same
    // size, format and modifier.
    PlaneContent composited;
    if (!m_scanoutFrame.planes.empty() && !m_scanoutFrame.planes.front().isDirectScanout())
        composited = m_scanoutFrame.planes.front();

    // Protect both a proposed client attachment and the selected image.
    // Holding its shared_ptr alone does not prevent wl_buffer.release. Take
    // one scanout-use lease per proposed plane *before* the first DRM import
    // or TEST_ONLY, and transfer the selected leases into the frame.
    struct CandidateLeases {
        std::vector<std::shared_ptr<render::ScanoutBuffer>> holds;
        void acquire(const scene::OverlayCandidate &candidate)
        {
            if (candidate.buffer) {
                holds.push_back(candidate.buffer);
                candidate.buffer->onScanoutAcquired();
            }
        }
        bool transfer(const std::shared_ptr<render::ScanoutBuffer> &buffer)
        {
            const auto found = std::find(holds.begin(), holds.end(), buffer);
            if (found == holds.end())
                return false;
            holds.erase(found);
            return true;
        }
        ~CandidateLeases()
        {
            for (const auto &buffer : holds)
                buffer->onScanoutReleased({});
        }
    } candidateLeases;
    SubmittedFrame submitted;
    // On any rejected attempt, release its selected client leases exactly
    // once. Disarm only at the point the frame is installed in a live slot.
    const auto releaseSelected = [](SubmittedFrame *frame) { retire(*frame, {}); };
    std::unique_ptr<SubmittedFrame, decltype(releaseSelected)> selected(&submitted, releaseSelected);
    auto &planes = submitted.planes;
    scene::OverlayPlan plan;
    std::function<void()> directSnapshot;
    uint64_t plannedMutation = 0;
    // A plane the blend cannot reach would show untinted; the cursor's image
    // carries the tint instead.
    const bool blended = blendsColorTransform();
    if (m_cursor)
        m_cursor->setTint(blended ? m_colorTransform : render::ColorTransform());
    auto nativeCursor = !modeset && !blended && allowAtomicCursor
            && (!retry || m_vrrPrivatePath)
            ? prepareAtomicCursor(context) : std::nullopt;
    const uint64_t nativeCursorNode = nativeCursor ? nativeCursor->selection.nodeId : 0;
    context.nativeCursorNode = nativeCursorNode;
    if (nativeCursor && !metadataOnly)
        m_renderer->setNativeCursorNode(nativeCursorNode);
    if ((allowPromotion || m_vrrPrivatePath) && !blended && !m_secureScanout && !modeset
        && m_scanout && m_scanoutPlanner) {
        plan = m_scanoutPlanner(size(), m_scanout->maxOverlays(), nativeCursorNode);
        // A private candidate needs an exact live client source; a
        // planner's node-less classifier can qualify timing but cannot
        // authorize direct scanout. The published route remains the
        // existing experimental VRR eligibility gate.
        const bool privateDirect = m_vrrPrivatePath && allowPromotion && m_directScanoutEnabled && vrrRouteEligible()
                && plan.hasDirectScanout() && plan.overlays.empty()
                && plan.primary.nodeWitness.nodeId && plan.primary.nodeCurrent();
        if (metadataOnly) {
            // Metadata is sufficient only for a single real client primary;
            // it cannot authorize a GPU or hybrid frame without preparation.
            if (!(m_vrrPrivatePath ? privateDirect : plan.hasDirectScanout())
                || !plan.overlays.empty() || !plan.current() || !plan.primary.nodeWitness.nodeId)
                return false;
            if (metadataDirect)
                *metadataDirect = true;
            ++m_renderAttempts;
            ++m_frameCount;
        }
        if ((!m_vrrPrivatePath && allowPromotion) || privateDirect) {
            plannedMutation = scene::Node::mutations();
            candidateLeases.acquire(plan.primary);
            for (const auto &candidate : plan.overlays)
                candidateLeases.acquire(candidate);
            // Capture the selected pixels before any native import or
            // TEST_ONLY callback can reenter the compositor.
            if (plan.hasDirectScanout() && m_acceptedSceneFactory)
                directSnapshot = m_acceptedSceneFactory(context, true);
            if (privateDirect) {
                if (auto primary = m_scanout->preparePrimaryScanout(plan.primary))
                    planes.push_back(std::move(*primary));
                // Exact complete primary+cursor+timing TEST_ONLY is in
                // commitFrame. No provisional incomplete native request.
            } else {
                planes = m_scanout->validate(plan, composited, m_modeBlobId);
            }
            if (!metadataCurrent() || !plan.current() || plannedMutation != scene::Node::mutations()
                || std::ranges::any_of(planes, [](const auto &plane) { return !plane.nodeCurrent(); })) {
                cancelDraw();
                prepared = false; // Retry with fresh preparation, not stale textures.
                if (privateDirect && retryDirect)
                    *retryDirect = true;
                return false;
            }
        }
    }
    bool qualifying = m_vrrPrivatePath && !modeset && vrrRouteEligible()
            && plan.qualifiesForVrr();
    if (m_vrrPrivatePath && !qualifying)
        m_vrrQualifyingFlips = 0;

    // Selected planes may include the same buffer twice. Each occurrence
    // consumes a distinct proposed lease; the rejected candidate leases
    // remain local until after the accepted image (if any) is installed.
    submitted.leasesAcquired = true;
    for (PlaneContent &content : planes)
        if (content.buffer) {
            const bool transferred = candidateLeases.transfer(content.buffer);
            assert(transferred);
            if (!transferred)
                content.buffer->onScanoutAcquired();
        }
    const bool direct = !planes.empty() && planes.front().isDirectScanout();
    if (metadataOnly && !direct)
        return false;
    const bool promoted = std::ranges::any_of(planes, [](const auto &plane) { return plane.buffer != nullptr; });
    auto acceptedScene = direct ? std::move(directSnapshot) : (m_acceptedSceneFactory
            ? m_acceptedSceneFactory(context, false) : std::function<void()>{});
    if (promoted && (plannedMutation != scene::Node::mutations()
                    || std::ranges::any_of(planes, [](const auto &plane) { return !plane.nodeCurrent(); }))) {
        cancelDraw();
        prepared = false;
        if (m_vrrPrivatePath && retryDirect)
            *retryDirect = true;
        return false;
    }
    for (PlaneContent &content : planes) {
        if (!content.node)
            continue;
        content.node->setPromotedToOverlay(true);
        m_promoted.push_back(content.node);
        presentation.add(content.presentation, true);
    }

    const auto promotedMutation = scene::Node::mutations();
    std::unique_ptr<CompositedBuffer> compositedBuffer;
    render::GpuTimer::Mark drawnMark;
    render::SyncFence drawnFence;
    if (direct) {
        if (metadataOnly)
            m_target->invalidate(); // Same GPU age repair as cancelFrame(), without EGL.
        else
            cancelDraw();
    } else {
        // Plane promotion changes pixels without changing scene revisions.
        const auto hasOverlay = [](const std::vector<PlaneContent> &contents) {
            return std::ranges::any_of(contents, [](const auto &content) {
                return content.role == PlaneRole::Overlay;
            });
        };
        if (retry || hasOverlay(planes) || hasOverlay(m_scanoutFrame.planes)) {
            const auto viewport = m_renderer->outputContext().logicalViewport;
            m_renderer->prepareDamage(viewport.isEmpty() ? base::Rect(size()) : viewport,
                                      {});
        }
        // A buffer kept from an earlier frame holds another tint, or none.
        if (blended || m_untintedRepaints > 0)
            m_renderer->invalidateFrame();
        if (m_renderCallback) {
            ++m_gpuRenderPasses;
            m_renderCallback(*m_renderer, frame);
        }
        // After the scene and the captures that copy it, which stay untinted.
        if (blended)
            m_renderer->tintFrame(m_colorTransform);
        if (m_renderer->marksDrawn())
            drawnMark = m_renderer->markDrawn();
        else
            drawnFence = m_renderer->createReleaseFence();
        if (!m_enabled || !m_renderer->endFrame()) {
            targetUnavailable = discardedPoolUnresolved();
            requestTargetRecovery();
            clearPromotions();
            return false;
        }
        ++m_gpuSwaps;
        if (blended)
            m_untintedRepaints = 0;
        else if (m_untintedRepaints > 0)
            --m_untintedRepaints;
        compositedBuffer = m_acquireBuffer();
        if (!compositedBuffer) {
            CF_WARNING(cfDrm) << "Failed to obtain a framebuffer for the composited frame";
            clearPromotions();
            return false;
        }
        PlaneContent primary = compositedBuffer->primary;
        primary.planeId = planes.empty() ? m_config.planeId : planes.front().planeId;
        primary.displayRect = base::Rect(size());
        if (planes.empty())
            planes.push_back(std::move(primary));
        else
            planes.front() = std::move(primary);
    }

    // A render/capture observer may destroy, move or replace a promoted
    // surface. Use lifetime-safe weak pointers only for restoring flags,
    // reject the mixed image, and let the existing full GPU retry repaint.
    if (promoted && (promotedMutation != scene::Node::mutations()
                    || std::ranges::any_of(planes, [](const auto &plane) { return !plane.nodeCurrent(); }))) {
        clearPromotions();
        prepared = false;
        if (m_vrrPrivatePath && retryDirect)
            *retryDirect = true;
        return false;
    }
    if (nativeCursor)
        planes.push_back(std::move(nativeCursor->plane));

    // A prepare/paint observer may have changed the native route. A
    // non-modeset render selected for the old token must not submit now.
    if ((m_backend && m_backend->topologyEpoch() != topologyEpoch)
        || (!modeset && (nativeEpoch != m_nativeEpoch || !canScheduleImages()
                    || !m_scheduler.isRendering(frame) || ordinaryPhasePending()))) {
        clearPromotions();
        return false;
    }
    if (m_vrrPrivatePath) {
        // A capture, topology, lock or scene change during draw cannot qualify
        // the just-prepared image. Epoch changes reject its submission entirely.
        if (secureGeneration != m_secureGeneration) {
            m_forceFrame = true;
            if (vrrTimingActive())
                m_vrrRecoveryRequested = true;
            clearPromotions();
            return false;
        }
        qualifying = qualifying && vrrQualifyingScene(nativeCursorNode)
                && (!plan.scaledFullscreen || plan.scaledFullscreen->current());
        if (!qualifying)
            m_vrrQualifyingFlips = 0;
        if (direct && (!m_directScanoutEnabled || !qualifying)) {
            clearPromotions();
            prepared = false;
            if (retryDirect)
                *retryDirect = true;
            return false;
        }
    }
    const bool queue = !modeset && m_bufferFrame != 0;
    if (m_vrrPrivatePath && (queue || !vrrNativeFramesPrivate()
                             || bool(compositedBuffer) == direct
                             || !vrrPrivateImage(planes) || m_vrrRecoveryRequested)) {
        m_vrrRecoveryRequested = true;
        clearPromotions();
        return false;
    }
    // Finish the ephemeral scene promotion before invoking any external
    // validation/commit callback. Persistent native ownership consists of
    // buffer leases, not a pointer into the scene graph.
    clearPromotions();
    const auto readyMutation = scene::Node::mutations();
    submitted.secureGeneration = secureGeneration;
    submitted.topologyEpoch = topologyEpoch;
    if (nativeCursor)
        submitted.cursorSelection = std::move(nativeCursor->selection);
    submitted.acceptedScene = std::move(acceptedScene);
    submitted.authorityEpoch = m_vrrAuthorityEpoch;
    submitted.presentation = std::move(presentation);
    submitted.composited = std::move(compositedBuffer);
    submitted.drawnMark = std::move(drawnMark);
    submitted.drawnFence = std::move(drawnFence);
    if (!m_vrrPrivatePath) {
        submitted.fifoSelectionEpoch = fifoSelectionEpoch;
        submitted.fifoRouteSerial = m_fifoSelectingRouteSerial;
        submitted.fifoCaptured = m_fifoSelectingCaptured;
    }
    submitted.secure = secureAtPrepare && secureGeneration == m_secureGeneration
            && isSecureConfiguration(submitted.planes)
            && (!m_secureContentCheck || m_secureContentCheck(m_renderer->frameTime));
    // An older selected image cannot be promoted to a secure image or
    // submitted on a replacement native authority by a reentrant observer.
    if (!metadataCurrent() || secureGeneration != m_secureGeneration
        || submitted.authorityEpoch != m_vrrAuthorityEpoch
        || nativeEpoch != m_nativeEpoch || !canScheduleImages()
        || (m_backend && m_backend->topologyEpoch() != topologyEpoch)
        || (promoted && (readyMutation != scene::Node::mutations()
                        || std::ranges::any_of(planes, [](const auto &plane) { return !plane.nodeCurrent(); })))) {
        retire(submitted, {});
        if (promoted)
            prepared = false;
        return false;
    }
    if (m_vrrPrivatePath && !vrrFrameOwned(submitted)) {
        m_vrrRecoveryRequested = true;
        return false;
    }
    if (!queue) {
        auto accepted = commit(submitted.planes, modeset, frame, qualifying, secureGeneration,
                               topologyEpoch, submitted.cursorSelection ? &*submitted.cursorSelection : nullptr,
                               nativeCursorNode || promoted ? std::optional<uint64_t>(readyMutation) : std::nullopt,
                               retryCursor, retryDirect, false,
                               plan.scaledFullscreen ? &*plan.scaledFullscreen : nullptr);
        if (!accepted) {
            if ((promoted && (readyMutation != scene::Node::mutations()
                              || std::ranges::any_of(planes, [](const auto &plane) { return !plane.nodeCurrent(); })))
                || (nativeCursorNode && readyMutation != scene::Node::mutations()))
                prepared = false;
            retire(submitted, {});
            return false;
        }
        installAccepted(submitted, std::move(*accepted));
        if (m_vrrRecoveryRequested || m_ordinaryRecoveryRequested
            || secureGeneration != m_secureGeneration || submitted.authorityEpoch != m_vrrAuthorityEpoch)
            submitted.secure = false;
        m_presentations.submitted(frame, submitted.presentation,
                                  m_scheduler.frameTiming(frame) != render::OutputScheduler::TimingMode::Fixed);
    }
    selected.release(); // The prepared/accepted owner now leaves local rejection scope.
    if (queue) {
        auto stale = std::exchange(m_queuedFrame, QueuedFrame {frame, std::move(submitted), nativeEpoch});
        if (stale) {
            retire(stale->submitted, {});
            frameDiscarded(stale->frame);
            m_scheduler.failed(stale->frame);
        }
    } else if (modeset) {
        // Blocking replacement accepted: publish the exact new owner and
        // empty the old slots before releasing the predecessor's leases.
        auto previous = std::exchange(m_scanoutFrame, std::move(submitted));
        auto pending = std::exchange(m_pendingFrame, SubmittedFrame());
        auto queued = std::exchange(m_queuedFrame, std::nullopt);
        m_bufferFrame = 0;
        notifyAcceptedScene(m_scanoutFrame);
        m_scanoutFrame.nativeConfirmed = !m_vrrPrivatePath
                || (privateCursorClearKnown() && !m_vrrRecoveryRequested);
        m_lastPresentedSecure = !m_vrrPrivatePath && m_scanoutFrame.secure
                && m_scanoutFrame.authorityEpoch == m_vrrAuthorityEpoch
                && m_scanoutFrame.secureGeneration == m_secureGeneration; // Blocking modeset proof.
        retire(previous, {});
        retire(pending, {});
        if (queued)
            retire(queued->submitted, {});
    } else {
        // KMS has one active nonblocking flip; no older pending owner
        // can be retired merely because this ioctl succeeded.
        assert(m_pendingFrame.planes.empty());
        m_pendingFrame = std::move(submitted);
        m_bufferFrame = frame;
        notifyAcceptedScene(m_pendingFrame);
    }
    return true;
}

bool DrmOutput::notifyOrdinarySubmission(uint64_t frame, bool modeset)
{
    if (m_vrrPrivatePath)
        return true;
    const auto weak = weakPtr();
    const auto current = [&]() -> const SubmittedFrame * {
        if (modeset)
            return m_scanoutFrame.acceptedFrame == frame ? &m_scanoutFrame : nullptr;
        if (m_bufferFrame == frame && m_pendingFrame.acceptedFrame == frame)
            return &m_pendingFrame;
        if (m_queuedFrame && m_queuedFrame->frame == frame)
            return &m_queuedFrame->submitted;
        return nullptr;
    };
    const auto *owner = current();
    if (!owner || m_ordinaryRecoveryRequested)
        return false;
    const auto nativeEpoch = m_nativeEpoch;
    const auto secureGeneration = owner->secureGeneration;
    const auto authority = owner->authorityEpoch;
    if (presentationSubmitted) {
        // The owner (or prepared queue) is installed and all its buffers
        // leased. An observer can no longer cause early release of a
        // framebuffer which KMS has already accepted.
        auto snapshot = owner->presentation;
        auto notify = presentationSubmitted;
        NativeBusyGuard busy(*this);
        notify(snapshot);
    }
    if (!weak)
        return false;
    if (nativeEpoch != m_nativeEpoch || !current())
        return false;
    if (authority != m_vrrAuthorityEpoch || secureGeneration != m_secureGeneration)
        return false;
    return !m_ordinaryRecoveryRequested;
}

bool DrmOutput::notifyVrrSubmission(uint64_t frame, bool modeset)
{
    if (!m_vrrPrivatePath)
        return true;
    const auto epoch = privateEpoch();
    const auto secureGeneration = m_secureGeneration;
    const auto timing = m_scheduler.frameTiming(frame);
    const auto timingMode = m_scheduler.timingMode();
    const auto hint = acceptedVrrHint();
    const auto timeouts = m_flipTimeouts;
    const auto &installed = modeset ? m_scanoutFrame : m_pendingFrame;
    const auto owner = NativeImageWitness::capture(installed);
    const auto event = m_events.find(frame);
    const auto *const token = event == m_events.end() ? nullptr : event->second.get();
    const auto ownsImage = [&] {
        const auto &current = modeset ? m_scanoutFrame : m_pendingFrame;
        const auto found = m_events.find(frame);
        return token && found != m_events.end() && found->second.get() == token
                && token->nativeEpoch == std::get<0>(epoch) && token->vrrEpoch == std::get<1>(epoch)
                && token->authorityEpoch == std::get<2>(epoch)
                && token->secureGeneration == secureGeneration && token->modeset == modeset
                && current.acceptedFrame == frame && current.acceptedNativeEpoch == std::get<0>(epoch)
                && current.authorityEpoch == std::get<2>(epoch) && current.secureGeneration == secureGeneration
                && owner.matches(current) && vrrFrameOwned(current)
                && current.cursorOnly == token->cursorOnly
                && (!token->cursorOnly || (m_cursorOnlyFrame == frame
                    && current.planes.back().role == PlaneRole::Cursor
                    && current.planes.back().framebufferId == token->cursorFramebuffer))
                && vrrNativeFramesPrivate() && (modeset ? m_bufferFrame == 0 : m_bufferFrame == frame)
                && timing && m_scheduler.frameTiming(frame) == timing
                && m_scheduler.timingMode() == timingMode && hint && acceptedVrrHint() == hint
                && std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end();
    };
    if (m_vrrRecoveryRequested || m_vrrRecoveryBlocked || !ownsImage()
        || !privateCursorClearKnown() || !m_sessionActive || !m_sessionActive()) {
        recoverVrr();
        return false;
    }

    const auto weak = weakPtr();
    if (!installed.cursorOnly && presentationSubmitted) {
        // The native owner is installed, but compositor feedback-abandon
        // callbacks may dispatch another layout/seat operation. Keep both
        // the argument and callable stable, and defer all private native
        // mutation until this notification unwinds. The weak guard also
        // cannot reset a flag in a destroyed output.
        struct Busy {
            base::WeakPtr<DrmOutput> output;
            bool oldBusy;
            ~Busy()
            {
                if (output)
                    output->m_vrrFrameBusy = oldBusy;
            }
        } busy {weak, std::exchange(m_vrrFrameBusy, true)};
        const auto snapshot = installed.presentation;
        auto notify = presentationSubmitted;
        notify(snapshot);
    }
    if (!weak)
        return false;
    // A legitimately replaced native/timing epoch owns a different image:
    // never recover or acknowledge it using this old submission.
    if (m_nativeEpoch != std::get<0>(epoch) || m_vrrEpoch != std::get<1>(epoch))
        return false;
    const bool sameAuthority = m_sessionActive && m_sessionActive() && privateCursorClearKnown()
            && m_vrrAuthorityEpoch == std::get<2>(epoch);
    const bool sameOwner = ownsImage();
    const bool sameSecurity = m_secureGeneration == secureGeneration;
    if (!sameAuthority || !sameOwner || !sameSecurity || m_vrrRecoveryRequested
        || m_vrrRecoveryBlocked || !canScheduleImages()) {
        // A security transition alone is intentional (e.g. locking), not a
        // timing fault. A lost timeout/owner/authority is still fault-latched.
        const bool intentional = sameAuthority && sameOwner && !sameSecurity
                && !m_vrrRecoveryBlocked && m_flipTimeouts == timeouts;
        recoverVrr(!intentional);
        return false;
    }
    postVrrContinuation();
    return true;
}

void DrmOutput::dispatchPageFlip(FlipEvent *event, uint32_t crtcId, uint32_t seconds,
                                 uint32_t microseconds, uint32_t sequence)
{
    if (!event)
        return;
    if (!event->output) {
        // A retired cookie may still receive malformed wrong-CRTC callbacks.
        // Only the expected event consumes it, so a later matching event
        // cannot dereference memory freed after the wrong receipt's batch.
        if (event->expectedCrtcId && crtcId == event->expectedCrtcId)
            event->delivered = true;
        return;
    }
    auto *output = event->output.get();
    const auto found = output->m_events.find(event->frame);
    if (found == output->m_events.end() || found->second.get() != event
        || !event->expectedCrtcId || crtcId != event->expectedCrtcId
        || event->expectedCrtcId != output->m_config.crtcId) {
        if (output->m_vrrPrivatePath) {
            // The wrong CRTC cannot establish receipt of the expected
            // event. Keep its cookie retained through recovery: another
            // matching callback could still arrive in this drmHandleEvent
            // batch. Never treat this one as owner-release authority.
            output->m_flipTimeout.stop();
            if (output->privateFrameTransactionActive())
                output->m_vrrRecoveryRequested = true;
            else
                output->recoverVrr();
        }
        return;
    }
    output->onPageFlip(event->frame, seconds, microseconds, sequence);
}

void DrmOutput::dispatchPageFlip(FlipEvent event, uint32_t seconds, uint32_t microseconds,
                                 uint32_t sequence)
{
    if (event.output && !event.output->m_backend)
        event.output->onPageFlip(event.frame, seconds, microseconds, sequence);
}

void DrmOutput::onPageFlip(uint64_t frame, uint32_t seconds, uint32_t microseconds,
                           uint32_t sequence)
{
    if (m_vrrPrivatePath) {
        const auto pending = m_events.find(frame);
        if (pending == m_events.end() || pending->second->delivered)
            return; // Already retired or duplicated: no new real completion.
        // Receipt, not the later owner transfer, ends the wait for a kernel
        // event. Leave the cookie and both native images in the outer owner
        // stack until the continuation or a real retirement.
        pending->second->delivered = true;
        pending->second->receivedAt = m_now();
        pending->second->receipt = FlipEvent::NativeReceipt {
                seconds, microseconds, sequence, *pending->second->receivedAt};
        m_flipTimeout.stop();
        continueVrrFlip(frame);
        return;
    }
    const auto pending = m_events.find(frame);
    if (pending == m_events.end() || pending->second->delivered)
        return;
    // A real receipt ends the kernel wait, not necessarily the physical
    // phase wait. Preserve it once, with its original monotonic bound, and
    // keep both the native image owner and scheduler token until completion.
    auto &event = *pending->second;
    event.delivered = true;
    event.receivedAt = m_now();
    event.receipt = FlipEvent::NativeReceipt {seconds, microseconds, sequence,
                                             *event.receivedAt};
    ++m_completions;
    if (m_monotonicClock && microseconds < 1000000) {
        const auto stamp = render::OutputScheduler::Time(std::chrono::seconds(seconds)
                                                         + std::chrono::microseconds(microseconds));
        if (stamp > *event.receivedAt) {
            const auto phase = classifyNativeFlipTimestamp(
                    m_monotonicClock, stamp, event.fifoSubmitStarted, event.receivedAt,
                    m_lastOrdinaryStamp, m_config.mode, false);
            if ((event.nativeEpoch == m_nativeEpoch || m_scheduler.isRendering(frame))
                && phase.status == FlipTimestampStatus::Future)
                event.ordinaryPhase = phase.stamp;
            else
                event.ordinaryFutureRejected = true;
        }
    }
    if (event.ordinaryPhase)
        m_wakeup.stop(); // Phase completion, not another scheduler draw, wakes this route.
    updateOrdinaryFlipTimeout();
    drainOrdinaryFlips();
}

bool DrmOutput::ordinaryPhasePending() const
{
    return !m_vrrPrivatePath && std::any_of(m_events.begin(), m_events.end(), [&](const auto &entry) {
        return entry.second->nativeEpoch == m_nativeEpoch && entry.second->ordinaryPhase.has_value();
    });
}

void DrmOutput::updateOrdinaryFlipTimeout()
{
    // Delivered phase-waiting cookies are NOT lost events. The watchdog
    // remains available for another outstanding native submission.
    if (std::any_of(m_events.begin(), m_events.end(), [](const auto &entry) {
            return !entry.second->delivered;
        }))
        m_flipTimeout.start();
    else
        m_flipTimeout.stop();
}

void DrmOutput::drainOrdinaryFlips()
{
    if (m_drainingOrdinaryFlips || nativeFrameTransactionActive())
        return;
    const auto weak = weakPtr();
    m_drainingOrdinaryFlips = true;
    struct DrainGuard {
        base::WeakPtr<DrmOutput> output;
        ~DrainGuard()
        {
            if (output) {
                output->m_drainingOrdinaryFlips = false;
                output->settleOrdinaryRecovery();
            }
        }
    } guard {weak};
    while (weak && !m_ordinaryRecoveryRequested) {
        const auto pending = std::find_if(m_events.begin(), m_events.end(), [](const auto &entry) {
            return entry.second->delivered && entry.second->receipt.has_value();
        });
        if (pending == m_events.end())
            return;
        auto &event = *pending->second;
        const uint64_t frame = pending->first;
        // A synchronous native receipt can be dispatched from inside the
        // commit/submission observer, before the outer render has installed
        // the accepted image and submitted this scheduler token.
        if (m_scheduler.state() == render::OutputScheduler::State::Rendering)
            return;
        const bool current = event.nativeEpoch == m_nativeEpoch;
        // A blocking modeset can have a receipt outstanding concurrently
        // with the first real image. Do not let a second actual callback
        // advance its scheduler token, ownership or sequence before the
        // prior current-epoch one. Stale epochs cannot block newer work.
        if (current && std::any_of(m_events.begin(), pending, [&](const auto &entry) {
                return entry.second->nativeEpoch == event.nativeEpoch;
            }))
            return;
        if (current && event.ordinaryPhase && *event.ordinaryPhase > m_now()) {
            if (m_ordinaryDeferredFrame == frame)
                return;
            m_ordinaryDeferredFrame = frame;
            const auto due = [weak, frame] {
                if (auto *output = weak.get(); output && output->m_ordinaryDeferredFrame == frame) {
                    output->m_ordinaryDeferredFrame.reset();
                    output->drainOrdinaryFlips();
                }
            };
            const auto failed = [weak, frame] {
                if (auto *output = weak.get(); output && output->m_ordinaryDeferredFrame == frame) {
                    output->m_ordinaryDeferredFrame.reset();
                    if (const auto receipt = output->m_events.find(frame);
                        receipt != output->m_events.end() && receipt->second->delivered) {
                        receipt->second->ordinaryPhase.reset();
                        receipt->second->ordinaryFutureRejected = true;
                    }
                    output->drainOrdinaryFlips();
                }
            };
            if (deferPresentation(frame, *event.ordinaryPhase, due, failed))
                return;
            // A failed phase timer is not evidence of actual presentation.
            // The unique kernel receipt still retires the native owner.
            m_ordinaryDeferredFrame.reset();
            event.ordinaryPhase.reset();
            event.ordinaryFutureRejected = true;
        }
        if (m_ordinaryDeferredFrame == frame) {
            m_ordinaryDeferredFrame.reset();
            cancelPresentationDeadline(frame);
        }
        auto ready = m_events.extract(pending);
        finishOrdinaryFlip(std::move(ready.mapped()));
    }
}

void DrmOutput::finishOrdinaryFlip(std::unique_ptr<FlipEvent> event)
{
    const auto weak = weakPtr();
    NativeBusyGuard nativeBusy(*this);
    const uint64_t frame = event->frame;
    const auto &[seconds, microseconds, sequence, receivedAt] = *event->receipt;
    const auto receiptMs = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    receivedAt.time_since_epoch()).count());
    bool rejectedPhase = event->ordinaryFutureRejected
            || (event->ordinaryPhase && *event->ordinaryPhase > m_now());
    if (event->nativeEpoch != m_nativeEpoch || event->authorityEpoch != m_vrrAuthorityEpoch) {
        ++m_kernelUnclassified;
        // A retired epoch cannot advance the current owner or certify the
        // replacement route. A still-retained pending image is recovered by
        // a positive native Off, never by this stale receipt.
        if (frame == m_bufferFrame)
            requestOrdinaryRecovery(m_enabled);
        m_presentations.abandon(frame);
        return;
    }
    const bool exactPending = !event->modeset && frame == m_bufferFrame
            && m_pendingFrame.acceptedFrame == frame
            && m_pendingFrame.acceptedNativeEpoch == event->nativeEpoch
            && m_pendingFrame.authorityEpoch == event->authorityEpoch;
    const bool exactBlocking = event->modeset && m_scanoutFrame.acceptedFrame == frame
            && m_scanoutFrame.acceptedNativeEpoch == event->nativeEpoch
            && m_scanoutFrame.authorityEpoch == event->authorityEpoch;
    if (!exactPending && !exactBlocking) {
        ++m_kernelUnclassified;
        m_presentations.abandon(frame);
        requestOrdinaryRecovery(m_enabled);
        return;
    }
    const FifoFlip fifoFlip {event->fifoClockEpoch, event->fifoSubmitStarted, receivedAt, sequence};
    if (event->ordinaryPhase && !rejectedPhase) {
        // The preceding token may itself have been waiting at the first
        // receipt. Recheck the immutable bound against the phase and native
        // sequence that actually precede this token in presentation order.
        // This check is only for future phases; reached ordinary event
        // behavior remains unchanged.
        const auto phase = classifyNativeFlipTimestamp(
                m_monotonicClock, event->ordinaryPhase, fifoFlip.submitStarted,
                receivedAt, m_lastOrdinaryStamp, m_config.mode, false);
        rejectedPhase = phase.status != FlipTimestampStatus::Future
                || !nativeFlipSequenceAdvances(sequence, m_epochLastSequence);
    }
    const uint32_t timeMs = rejectedPhase ? receiptMs : seconds * 1000u + microseconds / 1000u;
    const bool currentNativeEvent =
            std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end();
    // virtio-gpu stamps every flip with sequence 0 under a made-up refresh.
    // Consecutive zeros must be in the same modeset epoch.
    if (!m_unsynced && currentNativeEvent && sequence == 0 && m_epochLastSequence == 0
        && !m_device->flipTimesMarkRefresh() && fifoFlip.epoch == m_fifoClockEpoch
        && (!m_fifoLastPresented || m_fifoLastSequence == 0)) {
        m_unsynced = true;
        const bool changed = invalidateFifoPacing(false);
        if (changed)
            core::mainLoop()->post([weak] {
                if (auto *output = weak.get())
                    output->fifoPacingAvailabilityChanged();
            });
        m_scheduler.setPeriod(framePeriod(pacingRate()));
        CF_INFO(cfDrm) << m_config.name << "has no vblank; pacing at" << pacingRate()
                       << "Hz instead of the mode's" << refreshRate();
    }
    m_epochLastSequence = sequence;
    // Classify only the unique callback's matching current-epoch image,
    // before presentation callbacks or finishFlip can advance it.
    if (frame == m_bufferFrame && !m_pendingFrame.planes.empty()) {
        if (m_pendingFrame.composited)
            ++m_kernelComposited;
        else
            ++m_kernelDirect;
        if (std::ranges::any_of(m_pendingFrame.planes, [](const auto &content) {
                return content.role == PlaneRole::Overlay;
            }))
            ++m_kernelOverlay;
    } else {
        ++m_kernelUnclassified;
    }
    m_lastSequence = sequence;
    m_lastTimeMs = timeMs;
    // Preserve ordinary reached-event behavior, but never turn a gross
    // future stamp (or an unsuccessful phase wait) into a VSync/HW-clock
    // presentation. Its real receipt can still retire the exact image and
    // release frame callbacks, using the local receipt only for progress.
    std::optional<render::OutputScheduler::Time> presented;
    if (!rejectedPhase && m_monotonicClock && microseconds < 1000000) {
        presented = render::OutputScheduler::Time(std::chrono::seconds(seconds)
                                                  + std::chrono::microseconds(microseconds));
        if (event->nativeEpoch == m_nativeEpoch
            && (!m_lastOrdinaryStamp || *presented > *m_lastOrdinaryStamp))
            m_lastOrdinaryStamp = presented;
    }
    // The receipt identifies the exact owner independently of whether
    // its physical timestamp supplies a trustworthy phase. Install it and
    // retire its predecessor before any client-facing notifications.
    finishFlip(frame, timeMs, presented, fifoFlip, rejectedPhase, event.get());
}

void DrmOutput::countAbandonedVrrFlip(FlipEvent &event)
{
    if (event.delivered && !event.recoveryCallbackCounted) {
        event.recoveryCallbackCounted = true;
        ++m_completions;
        ++m_kernelUnclassified;
    }
}

bool DrmOutput::deferPresentation(uint64_t frame, render::OutputScheduler::Time stamp,
                                  std::function<void()> due, std::function<void()> failed)
{
    if (!m_presentationDeadlines.emplace(frame,
            PresentationDeadline {stamp, std::move(due), std::move(failed)}).second)
        return false;
    if (armPresentationTimer())
        return true;
    // The new caller handles its own failure synchronously; all previous
    // waiters receive their separate fail-closed continuation.
    m_presentationDeadlines.erase(frame);
    failPresentationDeadlines();
    return false;
}

void DrmOutput::stopPresentationTimer()
{
    if (m_presentationWatch)
        core::mainLoop()->unwatch(std::exchange(m_presentationWatch, 0));
    m_presentationTimer.reset();
}

void DrmOutput::cancelPresentationDeadline(uint64_t frame)
{
    if (m_presentationDeadlines.erase(frame) && !armPresentationTimer())
        failPresentationDeadlines();
}

void DrmOutput::cancelPresentationDeadlines()
{
    m_presentationDeadlines.clear();
    stopPresentationTimer();
}

bool DrmOutput::armPresentationTimer()
{
    if (m_presentationDeadlines.empty()) {
        stopPresentationTimer();
        return true;
    }
    if (!m_presentationTimer.isValid()) {
        m_presentationTimer.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!m_presentationTimer.isValid())
            return false;
        m_presentationWatch = core::mainLoop()->watch(m_presentationTimer.get(), EPOLLIN,
                [weak = weakPtr()](uint32_t events) {
            if (auto *output = weak.get())
                output->onPresentationTimer(events);
        });
        if (!m_presentationWatch) {
            stopPresentationTimer();
            return false;
        }
    }
    const auto first = std::min_element(m_presentationDeadlines.begin(), m_presentationDeadlines.end(),
            [](const auto &a, const auto &b) { return a.second.stamp < b.second.stamp; });
    using namespace std::chrono;
    // Use an absolute CLOCK_MONOTONIC one-shot. Translating the remaining
    // phase to the real clock also supports the injected test clock; the
    // unmodified production clock shares the same monotonic domain.
    const auto remaining = std::max(first->second.stamp - m_now(),
                                    render::OutputScheduler::Duration::zero());
    const auto deadline = steady_clock::now() + remaining;
    const auto sec = floor<seconds>(deadline.time_since_epoch());
    itimerspec spec {};
    spec.it_value.tv_sec = sec.count();
    spec.it_value.tv_nsec = duration_cast<nanoseconds>(deadline.time_since_epoch() - sec).count();
    int result;
    do {
        result = ::timerfd_settime(m_presentationTimer.get(), TFD_TIMER_ABSTIME, &spec, nullptr);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

void DrmOutput::failPresentationDeadlines()
{
    auto failed = std::exchange(m_presentationDeadlines, {});
    stopPresentationTimer();
    // Do not synchronously nest recovery under a native configuration or
    // ownership guard. The captured callback must recheck token and epochs.
    core::mainLoop()->post([weak = weakPtr(), failed = std::move(failed)]() mutable {
        for (auto &[frame, entry] : failed) {
            if (!weak)
                break;
            if (entry.failed)
                entry.failed();
        }
    });
}

void DrmOutput::onPresentationTimer(uint32_t events)
{
    if (!m_presentationTimer.isValid())
        return;
    if (events & (EPOLLERR | EPOLLHUP)) {
        failPresentationDeadlines();
        return;
    }
    uint64_t expirations = 0;
    ssize_t bytes;
    do {
        bytes = ::read(m_presentationTimer.get(), &expirations, sizeof(expirations));
    } while (bytes < 0 && errno == EINTR);
    if (bytes < 0 && errno == EAGAIN)
        return; // Event for an already cancelled/rearmed timer.
    if (bytes != ssize_t(sizeof(expirations)) || !expirations) {
        failPresentationDeadlines();
        return;
    }
    const auto now = m_now();
    std::vector<PresentationDeadline> due;
    for (auto it = m_presentationDeadlines.begin(); it != m_presentationDeadlines.end();) {
        if (it->second.stamp <= now) {
            due.push_back(std::move(it->second));
            it = m_presentationDeadlines.erase(it);
        } else {
            ++it;
        }
    }
    if (due.empty()) {
        // A real CLOCK_MONOTONIC one-shot cannot expire before its earliest
        // deadline. If the injected/observed clock did not progress, fail
        // closed rather than repeatedly poll a frozen or inconsistent clock.
        failPresentationDeadlines();
        return;
    }
    if (!armPresentationTimer())
        failPresentationDeadlines();
    // Detach due state before observer reentrancy. No callback owns the old
    // timer or can use the previous event to prove a replacement native route.
    const auto weak = weakPtr();
    for (auto &entry : due) {
        if (!weak)
            break;
        if (entry.due)
            entry.due();
    }
}

void DrmOutput::cancelVrrPresentation()
{
    if (const auto pending = std::exchange(m_vrrPresentation, std::nullopt))
        cancelPresentationDeadline(pending->event.frame);
}

void DrmOutput::postVrrContinuation()
{
    if (!m_vrrPrivatePath || m_vrrContinuationPosted || privateFrameTransactionActive()
        || m_vrrRecoveryBlocked || m_vrrRecoveryRequested)
        return;
    const bool due = m_vrrPresentation && m_vrrPresentation->stamp <= m_now();
    const bool received = !m_events.empty() && m_events.begin()->second->delivered;
    if (!due && !received)
        return;
    m_vrrContinuationPosted = true;
    const auto epoch = privateEpoch();
    core::mainLoop()->post([weak = weakPtr(), epoch] {
        auto *output = weak.get();
        if (!output)
            return;
        output->m_vrrContinuationPosted = false;
        if (output->privateEpoch() != epoch || output->privateFrameTransactionActive()) {
            // The outer native stack, not a repeated poll/post loop, will
            // schedule any still-relevant continuation when it settles.
            output->postVrrContinuation();
            return;
        }
        if (output->m_vrrPresentation)
            output->finishVrrPresentation(output->m_vrrPresentation->event.frame);
        else if (!output->m_events.empty() && output->m_events.begin()->second->delivered)
            output->continueVrrFlip(output->m_events.begin()->first);
    });
}

void DrmOutput::continueVrrFlip(uint64_t frame)
{
    const auto pending = m_events.find(frame);
    if (pending == m_events.end() || !pending->second->delivered)
        return;
    if (privateFrameTransactionActive()) {
        if (m_vrrRecoveryRequested)
            countAbandonedVrrFlip(*pending->second);
        // commit() may still use the actual cookie. Only the outer owner or
        // configuration's settled continuation may consume the receipt.
        return;
    }
    auto event = m_events.extract(pending);
    if (m_vrrRecoveryRequested || event.mapped()->recoveryCallbackCounted) {
        countAbandonedVrrFlip(*event.mapped());
        recoverVrr();
        return;
    }
    finishVrrFlip(*event.mapped());
}

void DrmOutput::finishVrrFlip(FlipEvent event)
{
    const uint64_t frame = event.frame;
    ++m_completions;
    ++m_kernelUnclassified;
    const auto timing = m_scheduler.frameTiming(frame);
    if (m_vrrRecoveryBlocked)
        return;

    // Session/cursor checks and release callbacks are external code. Protect
    // the entire native verification/owner-transfer transaction, not just
    // the move at its end, and recheck pure state after every final callback.
    const auto weak = weakPtr();
    struct Busy {
        base::WeakPtr<DrmOutput> output;
        bool oldBusy;
        void release()
        {
            if (output)
                output->m_vrrFrameBusy = oldBusy;
            output = nullptr;
        }
        ~Busy() { release(); }
    } ownerGuard {weak, std::exchange(m_vrrFrameBusy, true)};
    const auto recover = [&](bool fault = true) {
        ownerGuard.release();
        if (weak)
            weak->recoverVrr(fault);
    };

    const auto &initialOwner = event.modeset ? m_scanoutFrame : m_pendingFrame;
    const auto owner = NativeImageWitness::capture(initialOwner);
    const auto exactOwner = [&] {
        const auto &current = event.modeset ? m_scanoutFrame : m_pendingFrame;
        return current.acceptedFrame == frame && current.acceptedNativeEpoch == event.nativeEpoch
                && current.authorityEpoch == event.authorityEpoch
                && owner.matches(current) && vrrFrameOwned(current)
                && current.cursorOnly == event.cursorOnly
                && (!event.cursorOnly || (m_cursorOnlyFrame == frame
                    && current.planes.back().role == PlaneRole::Cursor
                    && current.planes.back().framebufferId == event.cursorFramebuffer))
                && (event.modeset ? m_bufferFrame == 0 : m_bufferFrame == frame)
                && vrrNativeFramesPrivate();
    };
    const auto authorityMatches = [&] {
        return event.nativeEpoch == m_nativeEpoch && event.vrrEpoch == m_vrrEpoch
                && event.authorityEpoch == m_vrrAuthorityEpoch
                && event.expectedCrtcId == m_config.crtcId
                && m_vrrCursorCleared && m_vrrCursorClearEpoch == m_vrrAuthorityEpoch
                && m_enabled && !m_blanked && !m_retiring && !m_vrrRecoveryBlocked
                && !*m_vrrDeviceAuthorityFault;
    };
    const auto eventMatches = [&] {
        // The unique delivered cookie was extracted before this guarded
        // continuation. A competing native token is never admissible here.
        return timing && event.receipt && event.submitStart && event.receivedAt
                && event.receipt->microseconds < 1000000u
                && nativeFlipSequenceAdvances(event.receipt->sequence, m_vrrLastSequence)
                && m_events.empty() && !m_vrrPresentation && exactOwner()
                && m_scheduler.pendingFrames() == 1 && m_scheduler.frameTiming(frame) == timing
                && std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end();
    };
    const auto authorityCallback = [&] {
        // privateCursorClearKnown() includes the actual session-active query.
        // Nothing after this callback may trust an earlier authority read.
        return privateCursorClearKnown();
    };
    bool cursorKnown = authorityCallback();
    if (!weak)
        return;
    if (!cursorKnown || !authorityMatches() || !eventMatches()) {
        recover();
        return;
    }
    if (event.secureGeneration != m_secureGeneration || m_vrrRecoveryRequested) {
        recover(event.secureGeneration == m_secureGeneration);
        return;
    }

    const auto receipt = *event.receipt;
    const auto phase = classifyNativeFlipTimestamp(m_monotonicClock, receipt.seconds,
            receipt.microseconds, event.submitStart, receipt.receivedAt,
            m_vrrLastPresentation, m_config.mode, *timing != render::OutputScheduler::TimingMode::Fixed);
    if (!event.modeset && !event.cursorOnly && m_pendingFrame.composited) {
        if (const auto done = m_renderer ? m_renderer->drawnAt(m_pendingFrame.drawnMark)
                                         : std::nullopt)
            m_scheduler.drawn(frame, *done);
        else if (const auto done = m_pendingFrame.drawnFence.signalTimeNs())
            m_scheduler.drawn(frame, render::OutputScheduler::Time(std::chrono::nanoseconds(*done)));
    }
    if (!weak)
        return;
    cursorKnown = authorityCallback();
    if (!weak)
        return;
    // Last actual session callback may invalidate secure/native authority
    // even if it returns true. Require the exact event/owner/map again, with
    // no intervening callback before transferring the native framebuffer.
    if (!cursorKnown || !authorityMatches() || !eventMatches()) {
        recover();
        return;
    }
    if (event.secureGeneration != m_secureGeneration || m_vrrRecoveryRequested) {
        recover(event.secureGeneration == m_secureGeneration);
        return;
    }

    // Install the landed owner before running its predecessor's release
    // observers. The local old owner/fence survive any observer reentrancy;
    // no subsequent callback can move the pending native image out of us.
    SubmittedFrame previous;
    render::SyncFence releaseFence;
    if (!event.modeset) {
        m_pendingFrame.drawnMark = {};
        m_pendingFrame.drawnFence.reset();
        previous = std::move(m_scanoutFrame);
        releaseFence = std::move(m_pendingFrame.releaseFence);
        m_scanoutFrame = std::move(m_pendingFrame);
        m_pendingFrame = SubmittedFrame();
        m_bufferFrame = 0;
    }
    m_scanoutFrame.nativeConfirmed = true;
    m_lastPresentedSecure = false;
    m_vrrLastSequence = receipt.sequence;
    m_lastSequence = receipt.sequence;
    if (!event.modeset)
        retire(previous, releaseFence);
    if (!weak)
        return;
    cursorKnown = authorityCallback();
    if (!weak)
        return;
    const bool landedOwnerCurrent = m_scanoutFrame.acceptedFrame == frame
            && m_scanoutFrame.acceptedNativeEpoch == event.nativeEpoch
            && owner.matches(m_scanoutFrame) && vrrFrameOwned(m_scanoutFrame)
            && m_scanoutFrame.cursorOnly == event.cursorOnly
            && (!event.cursorOnly || (m_cursorOnlyFrame == frame
                && m_scanoutFrame.planes.back().role == PlaneRole::Cursor
                && m_scanoutFrame.planes.back().framebufferId == event.cursorFramebuffer))
            && m_scanoutFrame.nativeConfirmed && !m_bufferFrame && m_pendingFrame.planes.empty()
            && m_events.empty() && m_scheduler.frameTiming(frame) == timing;
    if (!cursorKnown || !authorityMatches() || !landedOwnerCurrent) {
        recover();
        return;
    }
    if (m_vrrRecoveryRequested || event.secureGeneration != m_secureGeneration) {
        recover(event.secureGeneration == m_secureGeneration);
        return;
    }
    ownerGuard.release();
    if (!phase.stamp) {
        // Exact native image landed, yet its phase cannot be trusted. No
        // scheduler sample or presentation feedback is invented. A distinct
        // persistent timing fault inhibits readmission across reprobe without
        // falsely classifying the already-proved native ownership as lost.
        recoverVrrTimingFault();
        return;
    }
    if (!event.modeset) {
        --m_kernelUnclassified;
        if (event.cursorOnly)
            ++m_kernelCursorOnly;
        else if (m_scanoutFrame.composited)
            ++m_kernelComposited;
        else
            ++m_kernelDirect;
    }
    m_vrrPresentation = PendingVrrPresentation {event, *phase.stamp, *timing, owner};
    if (*phase.stamp <= m_now()) {
        finishVrrPresentation(frame);
        return;
    }
    const auto epoch = privateEpoch();
    if (!deferPresentation(frame, *phase.stamp,
            [weak = weakPtr(), frame, epoch] {
                if (auto *output = weak.get(); output && output->privateEpoch() == epoch)
                    output->finishVrrPresentation(frame);
            },
            [weak = weakPtr(), frame, epoch] {
                auto *output = weak.get();
                if (!output || output->privateEpoch() != epoch || !output->m_vrrPresentation
                    || output->m_vrrPresentation->event.frame != frame)
                    return;
                if (output->privateFrameTransactionActive()) {
                    *output->m_vrrTimingFault = true;
                    output->m_vrrRecoveryRequested = true;
                } else {
                    output->recoverVrrTimingFault();
                }
            })) {
        recoverVrrTimingFault();
    }
}

void DrmOutput::finishVrrPresentation(uint64_t frame)
{
    if (!m_vrrPresentation || m_vrrPresentation->event.frame != frame)
        return;
    if (privateFrameTransactionActive())
        return; // The settled outer guard will post the due continuation.

    const auto weak = weakPtr();
    struct Busy {
        base::WeakPtr<DrmOutput> output;
        bool oldBusy;
        void release()
        {
            if (output)
                output->m_vrrFrameBusy = oldBusy;
            output = nullptr;
        }
        ~Busy() { release(); }
    } ownerGuard {weak, std::exchange(m_vrrFrameBusy, true)};
    const auto recover = [&](bool fault = true) {
        ownerGuard.release();
        if (weak)
            weak->recoverVrr(fault);
    };
    const auto now = m_now();
    if (!weak)
        return;
    if (!m_vrrPresentation || m_vrrPresentation->event.frame != frame) {
        if (m_vrrRecoveryRequested)
            recover();
        return;
    }
    if (m_vrrPresentation->stamp > now)
        return; // Never acknowledge ahead of the validated actual phase.

    auto pending = std::exchange(m_vrrPresentation, std::nullopt).value();
    cancelPresentationDeadline(frame);
    const auto &event = pending.event;
    const auto &receipt = *event.receipt;
    const auto stamp = pending.stamp;
    const auto epochMatches = [&] {
        return event.nativeEpoch == m_nativeEpoch && event.vrrEpoch == m_vrrEpoch
                && event.authorityEpoch == m_vrrAuthorityEpoch;
    };
    const auto authorityMatches = [&] {
        return epochMatches() && m_vrrCursorCleared
                && m_vrrCursorClearEpoch == m_vrrAuthorityEpoch
                && m_enabled && !m_blanked && !m_retiring && !m_vrrRecoveryBlocked
                && !*m_vrrDeviceAuthorityFault;
    };
    const auto landedOwnerMatches = [&] {
        return !m_bufferFrame && m_scanoutFrame.nativeConfirmed
                && m_scanoutFrame.acceptedFrame == frame
                && m_scanoutFrame.acceptedNativeEpoch == event.nativeEpoch
                && pending.owner.matches(m_scanoutFrame) && vrrFrameOwned(m_scanoutFrame)
                && m_scanoutFrame.cursorOnly == event.cursorOnly
                && (!event.cursorOnly || (m_cursorOnlyFrame == frame
                    && m_scanoutFrame.planes.back().role == PlaneRole::Cursor
                    && m_scanoutFrame.planes.back().framebufferId == event.cursorFramebuffer))
                && m_pendingFrame.planes.empty() && vrrNativeFramesPrivate() && m_events.empty()
                && std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end();
    };
    bool cursorKnown = privateCursorClearKnown();
    if (!weak)
        return;
    if (!cursorKnown || !authorityMatches() || !landedOwnerMatches()
        || m_scheduler.pendingFrames() != 1 || m_scheduler.frameTiming(frame) != pending.timing) {
        recover();
        return;
    }
    if (m_vrrRecoveryRequested || event.secureGeneration != m_secureGeneration) {
        recover(event.secureGeneration == m_secureGeneration);
        return;
    }
    const bool completed = m_scheduler.complete(frame, stamp);
    if (!weak)
        return;
    cursorKnown = privateCursorClearKnown();
    if (!weak)
        return;
    if (!cursorKnown || !authorityMatches() || !landedOwnerMatches()) {
        recover();
        return;
    }
    if (m_vrrRecoveryRequested || event.secureGeneration != m_secureGeneration) {
        recover(event.secureGeneration == m_secureGeneration);
        return;
    }
    if (!completed) {
        ownerGuard.release();
        recoverVrrTimingFault();
        return;
    }

    const bool eligible = vrrRouteEligible();
    if (!weak)
        return;
    cursorKnown = privateCursorClearKnown();
    if (!weak)
        return;
    if (!cursorKnown || !authorityMatches() || !landedOwnerMatches()) {
        recover();
        return;
    }
    if (m_vrrRecoveryRequested || event.secureGeneration != m_secureGeneration) {
        recover(event.secureGeneration == m_secureGeneration);
        return;
    }
    // The exact phase, native owner and current security were checked again
    // after the final external callback, so acknowledgement is now safe.
    m_lastPresentedSecure = m_scanoutFrame.secure;
    m_vrrLastPresentation = stamp;
    const uint32_t timeMs = receipt.seconds * 1000u + receipt.microseconds / 1000u;
    m_lastTimeMs = timeMs;
    if (event.cursorOnly) {
        // The cursor plane really reached the display and the scheduler has
        // completed its clock slot. There is no new content image, no
        // client presentation or FIFO latch, and no VRR qualification sample.
        std::erase(m_outstanding, frame);
        m_cursorOnlyFrame.reset();
        ownerGuard.release();
        armWakeup();
        return;
    }
    if (!event.modeset && event.qualifying && eligible
        && pending.timing == render::OutputScheduler::TimingMode::Fixed)
        m_vrrQualifyingFlips = std::min(3u, m_vrrQualifyingFlips + 1);
    else if (!event.qualifying || !eligible)
        m_vrrQualifyingFlips = 0;

    ownerGuard.release();
    const auto epoch = privateEpoch();
    m_presentations.complete(frame, receipt.seconds, receipt.microseconds, receipt.sequence,
                             true, pacingRate(), presentationOutput);
    if (!weak)
        return;
    if (epoch != privateEpoch() || m_vrrRecoveryBlocked
        || std::find(m_outstanding.begin(), m_outstanding.end(), frame) == m_outstanding.end()) {
        armWakeup();
        return;
    }
    const auto completionCurrent = [&] {
        // A session observer may replace the native route. Use immutable
        // epoch identity as the final check, before any access to its state.
        const bool active = m_sessionActive && m_sessionActive();
        return weak && active && epoch == privateEpoch() && !m_vrrRecoveryRequested
                && event.secureGeneration == m_secureGeneration;
    };
    if (!completionCurrent()) {
        if (!weak || epoch != privateEpoch())
            return; // Never recover a replacement owner using an old token.
        recoverVrr(event.secureGeneration == m_secureGeneration);
        return;
    }
    std::erase(m_outstanding, frame);
    imagePresented(frame, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           stamp.time_since_epoch()).count()));
    if (!weak)
        return;
    const bool current = epoch == privateEpoch() && !m_vrrRecoveryBlocked && completionCurrent();
    if (!weak)
        return;
    if (current)
        framePresented(timeMs, frame);
    else
        frameDiscarded(frame);
    if (weak)
        armWakeup();
}

void DrmOutput::finishFlip(uint64_t frame, uint32_t timeMs,
                           std::optional<render::OutputScheduler::Time> presented,
                           std::optional<FifoFlip> fifoFlip, bool unmeasured,
                           const FlipEvent *nativeReceipt)
{
    const auto weak = weakPtr();
    const uint64_t nativeAtFinish = m_nativeEpoch;
    const bool outstanding = std::find(m_outstanding.begin(), m_outstanding.end(), frame)
            != m_outstanding.end();
    uint64_t queuedAccepted = 0;
    if (!nativeReceipt || nativeReceipt->nativeEpoch != nativeAtFinish
        || nativeReceipt->authorityEpoch != m_vrrAuthorityEpoch)
        return;
    const auto authority = m_vrrAuthorityEpoch;
    const auto secureGeneration = nativeReceipt->secureGeneration;
    updateOrdinaryFlipTimeout();
    if (!nativeReceipt->modeset && frame == m_bufferFrame
        && m_pendingFrame.acceptedFrame == frame && !m_pendingFrame.planes.empty()) {
        if (const auto done = m_renderer ? m_renderer->drawnAt(m_pendingFrame.drawnMark)
                                         : std::nullopt) {
            m_scheduler.drawn(frame, *done);
        } else if (const auto done = m_pendingFrame.drawnFence.signalTimeNs()) {
            m_scheduler.drawn(frame,
                              render::OutputScheduler::Time(std::chrono::nanoseconds(*done)));
        }
        m_pendingFrame.drawnMark = {};
        m_pendingFrame.drawnFence.reset();
        // The commit that just landed is what stopped the previous frame's
        // buffers being read, so its out-fence is their release fence.
        // Install the landed owner before releasing its predecessor. The
        // old buffers and exact fence are local because a release observer
        // may reenter configuration or destroy this output.
        auto previous = std::move(m_scanoutFrame);
        auto releaseFence = std::move(m_pendingFrame.releaseFence);
        m_scanoutFrame = std::move(m_pendingFrame);
        // The actual receipt proves the native owner landed. Keep strict
        // clock proof for the retained-mode/FIFO optimizations separately.
        const auto submittedAt = m_scanoutFrame.nativeSubmitStart;
        // DRM's timestamp has microsecond precision. Require the correlated
        // real event to be no earlier than this actual ioctl's start at
        // that precision, and no later than the monotonic clock now.
        m_scanoutFrame.nativeConfirmed = nativeAtFinish == m_nativeEpoch
                && presented && submittedAt && !m_unsynced
                && *presented >= std::chrono::floor<std::chrono::microseconds>(*submittedAt)
                && *presented <= m_now();
        m_lastPresentedSecure = !unmeasured && m_scanoutFrame.nativeConfirmed
                && m_scanoutFrame.secure && authority == m_vrrAuthorityEpoch
                && secureGeneration == m_secureGeneration;
        if (m_scanoutFrame.secure && !m_lastPresentedSecure
            && authority == m_vrrAuthorityEpoch && secureGeneration == m_secureGeneration)
            requestOrdinaryRecovery(m_enabled); // no lock ACK on an unproved phase
        m_pendingFrame = SubmittedFrame();
        m_bufferFrame = 0;
        // Before anyone hears of this completion: the next frame is already
        // drawn, and every microsecond it waits here is latency.
        retire(previous, releaseFence);
        if (!weak)
            return;
    }
    if (m_cursor && m_events.empty())
        m_cursor->setFlipPending(false);
    if (!weak)
        return;
    const auto current = [&] {
        return nativeAtFinish == m_nativeEpoch && authority == m_vrrAuthorityEpoch
                && secureGeneration == m_secureGeneration && !m_ordinaryRecoveryRequested;
    };
    if (!current() || unmeasured)
        m_presentations.abandon(frame);
    else {
        const auto &receipt = *nativeReceipt->receipt;
        m_presentations.complete(frame, receipt.seconds, receipt.microseconds,
                                 receipt.sequence, m_monotonicClock,
                                 pacingRate(), presentationOutput);
    }
    if (!weak)
        return;
    // A queued selection has its own immutable security/authority epochs;
    // stale content is rejected by commitQueued before the ioctl.
    if (!m_bufferFrame && nativeAtFinish == m_nativeEpoch
        && authority == m_vrrAuthorityEpoch && !m_ordinaryRecoveryRequested)
        queuedAccepted = commitQueued();
    if (!weak)
        return;
    // A device without vblank stamps when the host finished, which is no
    // refresh to lay the slots on.
    const bool completed = unmeasured
            ? m_scheduler.completeUnmeasured(frame)
            : m_scheduler.complete(frame, m_unsynced ? std::nullopt : presented);
    if (completed) {
        std::erase(m_outstanding, frame);
        // Buffer retirement, queued commit and presentation observers can
        // change the route, including secure true -> false. Revalidate both
        // the event's exact ioctl epoch and current accepted selection here,
        // after those callbacks and exact scheduler completion.
        if (fifoFlip && fifoFlip->epoch == m_fifoClockEpoch) {
            if (validFifoFlip(*fifoFlip, presented)) {
                const bool newProof = !m_fifoLastPresented;
                m_fifoLastPresented = presented;
                m_fifoLastSequence = fifoFlip->sequence;
                if (newProof)
                    fifoPacingAvailabilityChanged();
                if (!weak)
                    return;
                if (!newProof && queuedAccepted && fifoFlip->epoch == m_fifoClockEpoch)
                    acceptFifoSelection(queuedAccepted);
            } else {
                invalidateFifoPacing();
            }
        }
        if (!weak)
            return;
        if (current()) {
            imagePresented(frame,
                           !unmeasured && presented ? uint64_t(std::chrono::nanoseconds(
                                                       presented->time_since_epoch()).count())
                                     : 0);
            if (!weak)
                return;
        }
        if (current() && !unmeasured)
            framePresented(timeMs, frame);
        else
            frameDiscarded(frame);
    } else if (outstanding && fifoFlip && fifoFlip->epoch == m_fifoClockEpoch) {
        // An out-of-order completion cannot certify this incarnation.
        invalidateFifoPacing();
    }
    if (!weak)
        return;
    recheckFifoIdleAfterRetirement();
    if (weak) {
        if (!m_flipTimeout.isActive())
            updateOrdinaryFlipTimeout();
        armWakeup();
    }
}

void DrmOutput::settlePrivateConfiguration()
{
    postDeferredColorTransform();
    if (!m_vrrPrivatePath) {
        if (m_ordinaryRecoveryRequested)
            settleOrdinaryRecovery();
        else if (!m_retiring && !nativeFrameTransactionActive()) {
            drainOrdinaryFlips();
            armWakeup();
        }
        return;
    }
    if (m_retiring || m_vrrRecoveryBlocked)
        return;
    if (!m_vrrRecoveryRequested) {
        postVrrLocalResume();
        postVrrContinuation();
        // A nested dispatch may also have consumed the ordinary one-shot
        // wakeup while m_configuring prevented it from beginning the frame.
        if (m_enabled && !m_blanked)
            armWakeup();
        return;
    }
    const auto key = privateEpoch();
    if (m_postedPrivateRecovery == key)
        return;
    m_postedPrivateRecovery = key;
    core::mainLoop()->post([weak = weakPtr(), key] {
        auto *output = weak.get();
        if (!output || output->m_postedPrivateRecovery != key)
            return;
        output->m_postedPrivateRecovery.reset();
        if (output->privateEpoch() != key || output->m_retiring
            || output->m_vrrRecoveryBlocked || !output->m_vrrRecoveryRequested)
            return;
        // If dispatched inside the next native transaction, its owner drains
        // the request on return. Never nest a blocking native off here.
        if (!output->privateFrameTransactionActive())
            output->recoverVrr();
    });
}

void DrmOutput::onFlipTimeout()
{
    if (!m_vrrPrivatePath && m_drainingOrdinaryFlips)
        return; // Its completion rearms any outstanding native watchdog.
    if (!m_vrrPrivatePath && std::any_of(m_events.begin(), m_events.end(), [](const auto &entry) {
            return entry.second->delivered;
        })) {
        const auto weak = weakPtr();
        drainOrdinaryFlips();
        if (!weak || m_flipTimeout.isActive())
            return; // Phase retirement may have armed a new native wait.
    }
    const auto oldest = std::find_if(m_events.begin(), m_events.end(), [](const auto &entry) {
        return !entry.second->delivered;
    });
    if (oldest == m_events.end())
        return; // A delivered receipt may still await its real phase.
    if (!m_vrrPrivatePath && std::any_of(m_events.begin(), oldest, [&](const auto &entry) {
            return entry.second->nativeEpoch == oldest->second->nativeEpoch
                    && entry.second->delivered;
        })) {
        // Do not synthesize timeout completion ahead of a received earlier
        // token. Its bounded phase continuation rearms the native watchdog.
        return;
    }
    ++m_flipTimeouts;
    if (m_vrrPrivatePath) {
        if (privateFrameTransactionActive()) {
            // A nested loop can observe the timeout after the ioctl has
            // accepted an image but before the local native owner is installed.
            // The render owner recovers after installation. A rejected or
            // TEST_ONLY configuration posts recovery after its guards unwind.
            m_vrrRecoveryRequested = true;
            return;
        }
        recoverVrr(); // No fabricated finishFlip or ownership transfer.
        return;
    }
    CF_WARNING(cfDrm) << "No page flip event on" << m_config.name
                      << "; resolving native ownership before another frame";
    requestOrdinaryRecovery(m_enabled);
    if (!nativeFrameTransactionActive())
        recoverOrdinary();
}

void DrmOutput::retireEvent(std::unique_ptr<FlipEvent> event)
{
    if (m_vrrPrivatePath && event->delivered) {
        // The kernel already delivered this cookie. If its continuation lost
        // to a lock/Off/modeset, count only its actual unclassified receipt.
        // Neither the cookie nor its deferred task can transfer native owners.
        countAbandonedVrrFlip(*event);
        return;
    }
    if (event->delivered && event->receipt) {
        // The ordinary receipt was counted when it arrived. Its deferred
        // phase never transfers native ownership after retirement.
        cancelPresentationDeadline(event->frame);
        if (m_ordinaryDeferredFrame == event->frame)
            m_ordinaryDeferredFrame.reset();
        ++m_kernelUnclassified;
        return;
    }
    event->output = nullptr;
    if (m_backend)
        m_backend->retainFlipEvent(std::move(event));
    else if (m_retireEvent)
        m_retireEvent(std::move(event));
}

void DrmOutput::reportStats() const
{
    CF_INFO(base::LogCategory::defaultCategory()) << statsLine();
}

std::string DrmOutput::statsLine() const
{
    const auto &s = m_scheduler.stats();
    const auto ms = [](std::chrono::steady_clock::duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
    };
    std::string line;
    const auto add = [&line](const auto &value) {
        if (!line.empty())
            line += ' ';
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, bool>)
            line += value ? "true" : "false";
        else if constexpr (std::is_floating_point_v<Value>)
            line += base::strings::number(double(value));
        else if constexpr (std::is_arithmetic_v<Value>)
            line += std::to_string(value);
        else
            line += value;
    };
    add("Output scheduling");
    add('"' + m_config.name + '"');
    add("duration-ms");
    add(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                              - m_statsStart)
                .count());
    add("process-CPU-ms");
    add(1000.0 * (std::clock() - m_cpuStart) / CLOCKS_PER_SEC);
    add("refresh-Hz");
    add(refreshRate());
    add("pacing-Hz");
    add(pacingRate());
    add("vrr-kms-capable");
    add(vrrKmsCapable());
    add("vrr-last-accepted-hint");
    const auto vrr = acceptedVrrHint();
    add(vrr ? (*vrr ? "enabled" : "disabled") : "unknown");
    add("experimental-vrr-private");
    add(m_vrrPrivatePath);
    add("experimental-vrr-cursor-clear-known");
    add(privateCursorClearKnown());
    add("experimental-vrr-qualified-flips");
    add(m_vrrQualifyingFlips);
    add("experimental-vrr-inhibited");
    add(m_vrrInhibited);
    add("experimental-vrr-lifetime-fault");
    add(*m_vrrLifetimeFault);
    add("experimental-vrr-timing-fault");
    add(*m_vrrTimingFault);
    add("experimental-vrr-device-authority-fault");
    add(*m_vrrDeviceAuthorityFault);
    add("experimental-vrr-local-resume-pending");
    add(hasPendingVrrLocalResume());
    add("experimental-vrr-local-resume-failed");
    add(hasFailedVrrLocalResume());
    add("experimental-vrr-recovery");
    add(m_vrrRecoveryBlocked);
    add("period-ns");
    add(std::chrono::duration_cast<std::chrono::nanoseconds>(m_scheduler.period()).count());
    for (const auto &[label, value] : {std::pair<const char *, uint64_t> {"renders", m_frameCount},
                                       {"KMS-commits", m_commits},
                                       {"normal-commits", m_flipCommits},
                                       {"render-attempts", m_renderAttempts},
                                       {"gpu-output-begins", m_gpuOutputBegins},
                                       {"gpu-render-passes", m_gpuRenderPasses},
                                       {"gpu-swaps", m_gpuSwaps},
                                       {"accepted-composited-frames", m_acceptedCompositedFrames},
                                       {"accepted-direct-frames", m_acceptedDirectFrames},
                                       {"accepted-overlay-frames", m_overlayFrames},
                                       {"accepted-cursor-only-commits", m_acceptedCursorOnlyCommits},
                                       {"unique-completions", m_completions},
                                       {"kernel-composited-events", m_kernelComposited},
                                       {"kernel-direct-events", m_kernelDirect},
                                       {"kernel-overlay-events", m_kernelOverlay},
                                       {"kernel-cursor-only-events", m_kernelCursorOnly},
                                       {"kernel-unclassified-events", m_kernelUnclassified},
                                       {"flip-timeouts", m_flipTimeouts},
                                       {"missed-slots", s.missed},
                                       {"late-demand", s.lateDemand},
                                       {"requests", s.requests},
                                       {"coalesced", s.coalesced},
                                       {"failures", s.failures},
                                       {"stale-completions", s.staleCompletions},
                                       {"skipped", s.skips},
                                       {"callbacks-only-skips", m_callbacksOnlySkips},
                                       {"direct-scanout-frames", m_directScanoutFrames},
                                       {"overlay-frames", m_overlayFrames},
                                       {"plane-test-failures",
                                        m_scanout ? m_scanout->testFailures() : 0},
                                       {"scanout-import-failures",
                                        m_scanout ? m_scanout->importFailures() : 0}}) {
        add(label);
        add(value);
    }
    add("hardware-cursor");
    add(m_cursor != nullptr || std::ranges::any_of(m_scanoutFrame.planes, [](const auto &content) {
        return content.role == PlaneRole::Cursor;
    }));
    add("last-kernel-sequence");
    add(m_lastSequence);
    add("last-kernel-time-ms");
    add(m_lastTimeMs);
    add("draw-budget-ms");
    add(ms(m_scheduler.drawBudget()));
    add("slowest-draw-ms");
    add(ms(m_scheduler.slowestDrawTime()));
    const auto timing = m_scheduler.drawCompletionStats();
    add("draw-completion-samples");
    add(timing.samples);
    add("draw-completion-p50-ms");
    if (timing.samples)
        add(ms(timing.p50));
    else
        add("unavailable");
    add("draw-completion-p95-ms");
    if (timing.samples)
        add(ms(timing.p95));
    else
        add("unavailable");
    add("reasons startup/resume/scene/surface/decoration");
    for (size_t i = 0; i < static_cast<size_t>(Reason::InteractiveAnimation); ++i)
        add(s.reasons[i]);
    add("interactive-animation-requests");
    add(s.reasons[static_cast<size_t>(Reason::InteractiveAnimation)]);
    return line;
}

std::optional<DrmOutput::AcceptedCommit> DrmOutput::commit(const std::vector<PlaneContent> &planes, bool modeset, uint64_t frame,
                       bool qualifying, uint64_t secureGeneration, uint64_t topologyEpoch,
                       const CursorSelection *cursorSelection,
                       std::optional<uint64_t> cursorReadyMutation, bool *retryCursor, bool *retryDirect,
                       bool cursorOnly, const scene::FullscreenTimingWitness *scaledTiming)
{
    const uint64_t nativeCursorNode = cursorSelection ? cursorSelection->nodeId : 0;
    // The classifier selects an image for adaptive timing, not a plane.
    // Keep that same observation valid until the synchronous native commit.
    const auto timingSelectionCurrent = [&] { return !scaledTiming || scaledTiming->current(); };
    if (qualifying && !timingSelectionCurrent()) {
        qualifying = false;
        m_vrrQualifyingFlips = 0;
    }
    const bool directPrimary = !planes.empty() && planes.front().isDirectScanout();
    const auto selectionCurrent = [&] {
        return (!cursorReadyMutation || *cursorReadyMutation == scene::Node::mutations())
                && std::ranges::all_of(planes, [](const auto &plane) { return plane.nodeCurrent(); });
    };
    if (!m_scanout)
        return std::nullopt;
    if (m_vrrPrivatePath && *m_vrrDeviceAuthorityFault) {
        m_vrrRecoveryRequested = true;
        return std::nullopt;
    }

    std::optional<bool> timingHint;
    const bool secureAtCommit = m_secureScanout;
    const auto authorityAtCommit = m_vrrAuthorityEpoch;
    const auto nativeAtCommit = m_nativeEpoch;
    const auto predecessorFrame = m_scanoutFrame.acceptedFrame;
    const auto cursorOnlyOwner = [&] {
        return !cursorOnly || (m_vrrPrivatePath && !modeset && cursorSelection && nativeCursorNode
                && m_cursorOnlyFrame == frame && !m_bufferFrame && m_pendingFrame.planes.empty()
                && !m_queuedFrame && m_scanoutFrame.nativeConfirmed && m_scanoutFrame.composited
                && m_scanoutFrame.cursorSelection && !m_scanoutFrame.secure
                && m_scanoutFrame.acceptedFrame == predecessorFrame
                && m_scanoutFrame.acceptedNativeEpoch == nativeAtCommit
                && m_scanoutFrame.authorityEpoch == authorityAtCommit
                && m_scanoutFrame.secureGeneration == secureGeneration
                && m_scanoutFrame.planes.size() == 2 && planes.size() == 2
                && !m_scanoutFrame.planes.front().buffer && !planes.front().buffer
                && m_scanoutFrame.planes.front().framebufferId == planes.front().framebufferId
                && m_scanoutFrame.planes.back().role == PlaneRole::Cursor
                && planes.back().role == PlaneRole::Cursor);
    };
    if (!cursorOnlyOwner())
        return std::nullopt;
    if (m_vrrPrivatePath && !modeset && !cursorOnly) {
        if (acceptedVrrHint() == true && !qualifying)
            timingHint = false;
        else if (acceptedVrrHint() == false && qualifying && m_vrrQualifyingFlips >= 3
                 && !m_scanoutFrame.planes.empty()
                 && m_scheduler.timingMode() == render::OutputScheduler::TimingMode::Fixed)
            timingHint = true;
        if (!acceptedVrrHint() || (timingHint && !m_scheduler.canChangeTimingHint(frame, *timingHint))) {
            m_vrrRecoveryRequested = true;
            return std::nullopt;
        }
    }
    const auto validOrdinaryImage = [&] {
        const bool active = m_sessionActive && m_sessionActive();
        return active && !m_retiring && (modeset || (m_enabled && !m_blanked))
                && !m_ordinaryRecoveryRequested && secureGeneration == m_secureGeneration
                && secureAtCommit == m_secureScanout && nativeAtCommit == m_nativeEpoch
                && authorityAtCommit == m_vrrAuthorityEpoch
                && (!m_backend || topologyEpoch == m_backend->topologyEpoch());
    };
    const auto validPrivateImage = [&] {
        // Classifier/query code may run callbacks. Finish by checking exact
        // security generation and authority immediately before the ioctl.
        const bool sceneAllowed = (!qualifying || vrrQualifyingScene(nativeCursorNode))
                && (!cursorOnly || acceptedVrrHint() != true || vrrQualifyingScene(nativeCursorNode))
                && cursorSelectionStillAllowed(cursorSelection)
                && (!directPrimary || (m_directScanoutEnabled && qualifying && vrrRouteEligible()
                        && planes.front().nodeWitness.nodeId && planes.front().nodeCurrent()));
        return sceneAllowed && !*m_vrrDeviceAuthorityFault && m_enabled && !m_blanked && !m_retiring
                && !m_vrrRecoveryRequested && !m_vrrRecoveryBlocked
                && m_sessionActive && m_sessionActive()
                && vrrNativeFramesPrivate() && vrrPrivateImage(planes)
                && (!modeset || checkAssignedCursorPlanes(CursorPlaneCheck::CanDetach))
                && (!timingHint || m_scheduler.canChangeTimingHint(frame, *timingHint))
                && secureGeneration == m_secureGeneration && m_secureScanout == secureAtCommit
                && authorityAtCommit == m_vrrAuthorityEpoch && nativeAtCommit == m_nativeEpoch
                && (!m_backend || topologyEpoch == m_backend->topologyEpoch())
                && !*m_vrrDeviceAuthorityFault && m_scheduler.isRendering(frame)
                && selectionCurrent() && cursorOnlyOwner()
                && (!directPrimary || m_directScanoutEnabled)
                && (!qualifying || timingSelectionCurrent());
    };

    FlipEvent *token = nullptr;
    if (frame) {
        auto event = std::make_unique<FlipEvent>(FlipEvent {weakPtr(), frame});
        event->expectedCrtcId = m_config.crtcId;
        event->nativeEpoch = m_nativeEpoch + (modeset ? 1 : 0);
        event->authorityEpoch = authorityAtCommit;
        event->secureGeneration = secureGeneration;
        event->modeset = modeset;
        event->cursorOnly = cursorOnly;
        if (cursorOnly)
            event->cursorFramebuffer = planes.back().framebufferId;
        if (m_vrrPrivatePath) {
            event->vrrEpoch = m_vrrEpoch + (modeset ? 1 : 0);
            event->qualifying = qualifying && !modeset;
        }
        token = event.get();
        m_events.emplace(frame, std::move(event));
    }

    render::SyncFence releaseFence;
    auto ioctlStart = m_now();
    const auto validOrdinarySelection = [&] {
        return validOrdinaryImage() && selectionCurrent();
    };
    const std::function<bool()> stillValid = m_vrrPrivatePath
            ? std::function<bool()>(validPrivateImage) : std::function<bool()>(validOrdinarySelection);
    const auto aboutToCommit = [&] {
        ioctlStart = m_now();
        // Both clocks bind their submission floor to the real ioctl, never
        // TEST_ONLY or userspace queueing. Only the ordinary public lane may
        // carry a FIFO epoch; the private lane has its own native proof.
        if (const auto event = m_events.find(frame); event != m_events.end()) {
            if (m_vrrPrivatePath)
                event->second->submitStart = ioctlStart;
            else {
                event->second->fifoClockEpoch = m_fifoClockEpoch;
                event->second->fifoSubmitStarted = ioctlStart;
            }
        }
    };
    const bool cursorTransaction = nativeCursorNode || std::ranges::any_of(
            m_scanoutFrame.planes, [](const auto &content) {
                return content.role == PlaneRole::Cursor;
            });
    // A private direct replacement, including transition back to GPU
    // after a client primary, uses the exact typed TEST/real contract just
    // like a cursor transition. Ordinary established legacy behavior stays.
    const bool directTransaction = m_vrrPrivatePath
            && (directPrimary || (!m_scanoutFrame.planes.empty()
                                 && m_scanoutFrame.planes.front().isDirectScanout()));
    auto result = ScanoutController::CommitResult::CommitRejected;
    if (cursorTransaction || directTransaction) {
        const auto set = m_scanout->planeSet(planes);
        if (set)
            result = m_scanout->commitFrame(*set, modeset, token, m_modeBlobId,
                                           modeset ? nullptr : &releaseFence, secureAtCommit,
                                           timingHint, stillValid, aboutToCommit);
        else
            result = ScanoutController::CommitResult::InvalidPlaneSet;
    } else if (m_scanout->commit(planes, modeset, token, m_modeBlobId,
                                 modeset ? nullptr : &releaseFence, secureAtCommit,
                                 timingHint, stillValid, aboutToCommit)) {
        result = ScanoutController::CommitResult::Accepted;
    }
    if (result != ScanoutController::CommitResult::Accepted) {
        if (frame) {
            if (token->delivered) {
                if (m_vrrPrivatePath)
                    countAbandonedVrrFlip(*token);
                else
                    ++m_kernelUnclassified;
            }
            m_events.erase(frame);
        }
        const auto retryAuthority = [&] {
            return nativeAtCommit == m_nativeEpoch && authorityAtCommit == m_vrrAuthorityEpoch
                    && secureGeneration == m_secureGeneration && secureAtCommit == m_secureScanout
                    && (!m_backend || topologyEpoch == m_backend->topologyEpoch())
                    && !m_vrrRecoveryRequested && !m_vrrRecoveryBlocked
                    && canScheduleImages() && m_scheduler.isRendering(frame)
                    && nativeAtCommit == m_nativeEpoch && authorityAtCommit == m_vrrAuthorityEpoch
                    && secureGeneration == m_secureGeneration;
        };
        if (m_vrrPrivatePath && directPrimary && retryDirect && retryAuthority()) {
            // Native TEST/real rejection installed no image. A policy or
            // scene veto is also safe to replan while exact native authority
            // remains current. Do not fault VRR just because direct scanout
            // was rejected, and do not blame the hardware cursor until its
            // own GPU-primary transaction actually fails.
            *retryDirect = true;
            return std::nullopt;
        }
        if (nativeCursorNode && retryCursor && retryAuthority()) {
            // A capture or cursor-policy change can veto TEST_ONLY without
            // invalidating the native route. Only retry a veto as software if
            // that policy actually withdrew the cursor and authority agrees.
            const bool policyVeto = result == ScanoutController::CommitResult::Invalidated
                    && (!cursorSelectionStillAllowed(cursorSelection)
                        || (cursorReadyMutation && *cursorReadyMutation != scene::Node::mutations()));
            if ((result != ScanoutController::CommitResult::Invalidated || policyVeto)
                && retryAuthority()) {
                *retryCursor = true;
                if (!policyVeto)
                    m_cursorRejection = CursorRejection {nativeAtCommit,
                            cursorSelection->plan.image, cursorSelection->plan.nativeHotspot,
                            result == ScanoutController::CommitResult::InvalidPlaneSet};
                if (m_atomicCursor)
                    m_atomicCursor->clearCache();
                return std::nullopt;
            }
        }
        if (m_vrrPrivatePath && (cursorTransaction || directTransaction)
            && !nativeCursorNode && secureAtCommit
            && m_secureScanout && secureGeneration == m_secureGeneration
            && nativeAtCommit == m_nativeEpoch && authorityAtCommit == m_vrrAuthorityEpoch) {
            // The required secure image would detach the old client primary
            // or atomic cursor. A known rejection cannot leave that unsecure
            // image lit indefinitely on a fixed-timing private output. Retain
            // its exact owner and prove blocking Off before secure recovery.
            m_vrrSecureRecoveryRequested = true;
            m_vrrRecoveryRequested = true;
            return std::nullopt;
        }
        if (m_vrrPrivatePath) {
            m_vrrQualifyingFlips = 0;
            if (timingHint && *timingHint)
                m_vrrInhibited = true;
            else if (vrrTimingActive())
                m_vrrRecoveryRequested = true;
        }
        CF_WARNING(cfDrm).printf("Atomic commit failed (%s): %s", modeset ? "modeset" : "flip",
                                 strerror(errno));
        return std::nullopt;
    }

    if (!m_vrrPrivatePath)
        m_ordinaryNativeEverUsed = true; // Native image accepted, before any later retirement.
    if (timingHint) {
        // The same native image and hint were accepted. Even if internal
        // admission is unexpectedly invalid, report actual acceptance to the
        // caller so it first retains the newly submitted private framebuffer.
        if (!m_scheduler.acceptTimingHint(frame, *timingHint))
            m_vrrRecoveryRequested = true;
    }
    if (m_vrrPrivatePath) {
        m_vrrNativeDark = false;
        if (modeset && !recordPrivateCursorClear(authorityAtCommit, false))
            m_vrrRecoveryRequested = true;
        // Actual acceptance happened. Keep the new owner even on invalidation;
        // the outer frame path will establish verified darkness, never report it.
        const bool stillQualifying = (qualifying || (cursorOnly && acceptedVrrHint() == true))
                && vrrQualifyingScene(nativeCursorNode) && timingSelectionCurrent();
        const bool sceneChanged = !selectionCurrent() || !cursorSelectionStillAllowed(cursorSelection)
                || (acceptedVrrHint() == true && !stillQualifying)
                || (directPrimary && !m_directScanoutEnabled)
                || (qualifying && !timingSelectionCurrent());
        if (!m_sessionActive || !m_sessionActive() || *m_vrrDeviceAuthorityFault
            || secureGeneration != m_secureGeneration || secureAtCommit != m_secureScanout
            || nativeAtCommit != m_nativeEpoch || authorityAtCommit != m_vrrAuthorityEpoch
            || (m_backend && topologyEpoch != m_backend->topologyEpoch()))
            m_vrrRecoveryRequested = true;
        else if (sceneChanged) {
            // A successful ioctl owns this exact earlier image. Its real
            // receipt can retire the previous lease, then the next actual
            // image repairs the scene/policy using the normal scheduler.
            // A benign new surface/damage/capture is not an authority fault.
            m_scheduler.request(Reason::Scene, true, true);
        }
        if (token)
            token->qualifying = !cursorOnly && stillQualifying && !sceneChanged;
    }
    if (!m_vrrPrivatePath && !validOrdinaryImage()) {
        // The ioctl succeeded; the returned owner must be installed even
        // after reentrant invalidation. Recovery will retire it with proof.
        requestOrdinaryRecovery(m_enabled || modeset);
    } else if (!m_vrrPrivatePath && !selectionCurrent()) {
        m_scheduler.request(Reason::Scene, true, true);
    }
    if (modeset)
        resetVrrEpoch(true);
    if (modeset && m_cursor)
        m_cursor->invalidatePosition();
    if (frame && m_cursor)
        m_cursor->setFlipPending(true);
    if (frame && !m_flipTimeout.isActive()) {
        if (const auto event = m_events.find(frame);
            event != m_events.end() && !event->second->delivered)
            m_flipTimeout.start();
    }
    if (modeset) {
        resetNativeSequenceEpoch();
        m_presentations.discontinuity();
    }
    ++m_commits;
    if (!modeset)
        ++m_flipCommits;
    return AcceptedCommit {std::move(releaseFence), ioctlStart,
                           nativeAtCommit + (modeset ? 1 : 0),
                           authorityAtCommit, secureGeneration, frame};
}

std::map<uint32_t, std::vector<uint64_t>> DrmOutput::primaryPlaneFormats() const
{
    for (const DrmPlane &plane : m_config.planes) {
        if (plane.id == m_config.planeId)
            return plane.formats;
    }
    return {};
}

std::optional<base::Point> DrmOutput::probedCursor() const
{
    for (const DrmPlane &plane : m_config.planes) {
        if (plane.type != DRM_PLANE_TYPE_CURSOR || plane.properties.value("FB_ID") == 0
            || plane.properties.value("CRTC_ID") != m_config.crtcId)
            continue;
        // Signed properties: an image may hang off the top or left edge.
        return base::Point(int(int64_t(plane.properties.value("CRTC_X"))),
                      int(int64_t(plane.properties.value("CRTC_Y"))));
    }
    return std::nullopt;
}

bool DrmOutput::setCursorImage(const render::CursorImage &image)
{
    if (m_peerCursorPending || m_peerSoftwareCursor)
        return true; // The layout selects software globally, never legacy on a peer.
    if (m_vrrPrivatePath)
        // Before accepted cursor-plane clear, consume the image to avoid a
        // second scene cursor beside the inherited one; never issue legacy IO.
        return !privateSoftwareCursorReady();
    if (m_blanked || !m_enabled)
        return true;
    if (!m_cursor)
        return false;
    // The ordinary cursor may be programmed during a first enable before
    // its image submission completes. Do not promote that allocation later.
    m_ordinaryNativeEverUsed = true;
    return m_cursor->setImage(image.pixels, image.size, image.stride, image.hotspot);
}

void DrmOutput::hideCursor()
{
    if (!m_vrrPrivatePath && !m_vrrAdmissionPending && !m_peerCursorPending && !m_peerSoftwareCursor
        && m_cursor)
        m_cursor->hide();
}

void DrmOutput::moveCursor(const base::PointF &position)
{
    if (!m_vrrPrivatePath && !m_vrrAdmissionPending && !m_peerCursorPending && !m_peerSoftwareCursor
        && m_cursor)
        m_cursor->move(position.toPoint());
}

} // namespace cutefish::backend
