// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_output.h"
#include "render/frame_rate_cap.h"


#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>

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
#include "backend/drm/drm_multi_device_planner.h"
#include "backend/drm/drm_selection.h"
#include "base/auto_reset.h"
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

DrmOutput::DrmOutput(DrmBackend *backend, Config config)
    : DrmOutput(
              backend->device(), std::move(config),
              [backend] {
                  return backend->session() && backend->session()->isActive();
              },
              backend->hasMonotonicPresentationClock())
{
    m_backend = backend;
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
    disable();
    for (auto &entry : m_events)
        retireEvent(std::move(entry.second));
    reportStats();
    m_cursor.reset();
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
    m_prepareCallback = std::move(callback);
}

void DrmOutput::setBeginFrameCallback(std::function<render::FrameDemand(double)> callback)
{
    m_beginFrameCallback = std::move(callback);
}

void DrmOutput::setScanoutPlanner(std::function<scene::OverlayPlan(const base::Size &, size_t)> planner)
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
    if (!m_renderer->beginFrame(m_target.get()))
        return {};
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
    m_lastPresentedSecure = false;
    m_scanoutFrame.secure = false;
    m_pendingFrame.secure = false;
    if (m_queuedFrame)
        m_queuedFrame->submitted.secure = false;
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
}

bool DrmOutput::lastPresentedFrameWasSecure() const
{
    // A DPMS-off or disabled output must not stall a lock waiting for a frame.
    if (!m_enabled || m_blanked)
        return true;
    return m_lastPresentedSecure;
}

bool DrmOutput::isSecureConfiguration(const std::vector<PlaneContent> &planes)
{
    return planes.size() == 1 && !planes.front().isDirectScanout();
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

    m_cursor = DrmCursor::create(m_device, m_config.crtcId);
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
    // established path. An adaptive timing policy must also prove fixed
    // timing before allowing this path.
    if (!change.enabled || change.blanked || !m_enabled || m_blanked || m_retiring
        || m_forceFrame || m_secureScanout || m_lastPresentedSecure
        || m_keepCarriedFrame || m_carryOverWhileSecure || m_carriedFrame
        || !m_target || !m_modeBlobId || !m_scanout || !m_renderer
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
    ++m_nativeEpoch;
    m_epochLastSequence.reset();
}

bool DrmOutput::configure(const std::vector<Configuration> &configuration, bool testOnly,
                          DrmCommitStatus *status, std::string *diagnostic,
                          DrmDeviceApi **failedDevice)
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
                                 false, nullptr);
        auto *backend = change.output->m_backend;
        routes.push_back({change.output->weakPtr(), backend, backend ? backend->topologyEpoch() : 0});
    }
    bool retryFresh = false;
    if (configureImpl(configuration, testOnly, status, diagnostic, failedDevice, true, &retryFresh))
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
    return configureImpl(configuration, testOnly, status, diagnostic, failedDevice, false, nullptr);
}

bool DrmOutput::configureImpl(const std::vector<Configuration> &configuration, bool testOnly,
                              DrmCommitStatus *status, std::string *diagnostic,
                              DrmDeviceApi **failedDevice, bool allowReuse, bool *retryFresh)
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
    std::set<std::pair<DrmDeviceApi *, uint32_t>> connectors, crtcs, primaryPlanes;
    std::map<DrmBackend *, uint64_t> epochs;
    // A real flip can retire a userspace-queued image while a TEST_ONLY
    // callback reenters this transaction. Only rearm its repair once the
    // configuration guard is down and the same native epoch is still live.
    struct Configuring {
        explicit Configuring(DrmOutput &o) : output(o) { output.m_configuring = true; }
        ~Configuring()
        {
            output.m_configuring = false;
            if (auto epoch = std::exchange(output.m_configurationRetryEpoch, std::nullopt))
                output.requestFailedImageRetry(*epoch);
        }
        DrmOutput &output;
    };
    std::vector<std::unique_ptr<Configuring>> guards;
    for (const auto &change : configuration) {
        auto *output = change.output;
        if (!output || !output->m_scanout || !output->m_device || output->m_configuring
            || connectors.contains({output->m_device, output->m_config.connectorId})
            || crtcs.contains({output->m_device, output->m_config.crtcId})
            || primaryPlanes.contains({output->m_device, output->m_config.planeId}))
            return report(DrmCommitStatus::InvalidRequest);
        device = output->m_device;
        if (output->m_enabled && output->m_config.crtcProperties.id("VRR_ENABLED")
            && !output->m_scanout->acceptedVrrHint().has_value()) {
            // A failed compensation invalidated our knowledge of this CRTC.
            // We cannot prepare an ordinary rollback with an invented old
            // value; recovery must reprobe and establish the fixed baseline.
            detail = "CRTC " + std::to_string(output->m_config.crtcId)
                    + " has no confirmed refresh hint; reprobe required";
            return report(DrmCommitStatus::Invalidated);
        }
        connectors.insert({device, output->m_config.connectorId});
        crtcs.insert({device, output->m_config.crtcId});
        primaryPlanes.insert({device, output->m_config.planeId});
        if (output->m_backend)
            epochs[output->m_backend] = output->m_backend->topologyEpoch();
        guards.push_back(std::make_unique<Configuring>(*output));
    }
    const auto routesValid = [&] {
        for (const auto &[backend, epoch] : epochs)
            if (backend->topologyEpoch() != epoch)
                return false;
        return std::all_of(configuration.begin(), configuration.end(), [](const auto &change) {
            return !change.output->m_retiring && change.output->m_sessionActive
                    && change.output->m_sessionActive();
        });
    };
    if (!device)
        return report(DrmCommitStatus::InvalidRequest);
    if (!routesValid())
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
        bool reuse = false;
        std::optional<ReuseIdentity> retained;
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
        auto item = std::make_unique<Prepared>();
        item->output = output;
        item->mode = change.mode;
        item->enabled = change.enabled;
        item->blanked = change.enabled && change.blanked;
        std::vector<PlaneContent> planes;
        if (change.enabled) {
            const base::Size size(change.mode.hdisplay, change.mode.vdisplay);
            if (size.isEmpty() || (!output->m_backend && !output->m_createTarget)
                || !device->createPropertyBlob(&change.mode, sizeof(change.mode), &item->blob))
                return false;
            item->reuse = allowReuse && output->canReuseForMode(change);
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
                                                  !item->blanked && !testOnly))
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
        const auto request = output->m_scanout->buildRequest(
                planes, true, item->blob, !change.enabled, output->m_secureScanout);
        batch->candidate.properties.insert(batch->candidate.properties.end(),
                                           request.properties.begin(), request.properties.end());
        auto oldPlanes = output->m_pendingFrame.planes.empty() ? output->m_scanoutFrame.planes
                                                               : output->m_pendingFrame.planes;
        if (!output->m_enabled && oldPlanes.empty()) {
            PlaneContent disabled;
            disabled.planeId = output->m_config.planeId;
            oldPlanes.push_back(disabled);
        }
        // Compensation restores the prior owned route and its last accepted
        // hint, not the property snapshot from another DRM master. An
        // inactive route always restores disabled with fixed refresh.
        const auto acceptedVrr = output->m_scanout->acceptedVrrHint();
        const bool previousVrr = output->m_enabled && acceptedVrr && *acceptedVrr;
        const auto previous = output->m_scanout->buildRequest(oldPlanes, true, output->m_modeBlobId,
                                                              !output->m_enabled, false,
                                                              previousVrr);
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
        });
    };
    // Other outputs' preparation may have altered our retained image,
    // security policy, or pending frame demand. Recheck before the first
    // KMS request, before/after TEST_ONLY, and before every real commit.
    if (!valid()) {
        detail = "Retained mode image or display route changed during preparation";
        return report(DrmCommitStatus::Invalidated);
    }

    DrmCommitStatus outcome = DrmCommitStatus::Success;
    const auto allowFreshRetry = [&] {
        if (retryFresh && outcome == DrmCommitStatus::TestFailed && valid()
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
                                          nullptr, valid);
            if (outcome != DrmCommitStatus::Success)
                break;
        }
        allowFreshRetry();
        return report(outcome);
    }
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
                                                               nullptr, valid);
                                 return outcome == DrmCommitStatus::Success;
                             },
                             [&, batch] {
                                 device = batch->device;
                                 if (!valid()) {
                                     outcome = DrmCommitStatus::Invalidated;
                                     return false;
                                 }
                                 batch->attempted = true;
                                 batch->committed = batch->device->atomicCommit(
                                         batch->candidate, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 if (!batch->committed)
                                     outcome = DrmCommitStatus::CommitFailed;
                                 return batch->committed;
                             },
                             [&, batch] {
                                 // A previously accepted retained candidate must not
                                 // reinstall its old image after security, capture,
                                 // ownership or session eligibility was lost.
                                 const bool hasReuse = std::any_of(prepared.begin(), prepared.end(),
                                         [&](const auto &item) {
                                             return item->reuse && item->output->m_device == batch->device;
                                         });
                                 if (hasReuse && (!routesValid()
                                     || !std::all_of(prepared.begin(), prepared.end(), [&](const auto &item) {
                                            return !item->reuse || item->output->m_device != batch->device
                                                    || retainedValid(*item);
                                        })))
                                     return false;
                                 batch->restored = batch->device->atomicCommit(
                                         batch->previous, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 return batch->restored;
                             }});
    }
    const auto committed = DrmMultiDeviceCommitCoordinator::run(transactions, 0, [&] {
        return valid() ? 0 : 1;
    });
    // A successful native modeset (including compensation) can reset cursor
    // placement. An actually restored timing also needs a new sequence epoch.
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
        const bool confirmed = !item->reuse || retainedValid(*item);
        output->resetNativeSequenceEpoch();
        output->m_presentations.discontinuity();
        if (item->reuse) {
            // A genuine restored blocking modeset proves the retained image
            // only while its identity and authority still match. Do not
            // overwrite the batch's actual compensation result for peers.
            if (!confirmed) {
                output->m_scanoutFrame.nativeConfirmed = false;
                output->m_wakeup.stop();
                output->m_scheduler.suspend();
                retainedStateInvalidated = true;
            } else {
                output->m_scanoutFrame.nativeConfirmed = true;
                output->rebaseRetainedMode(true);
            }
        } else if (output->canScheduleImages() && output->m_target
                   && output->m_scheduler.state() != render::OutputScheduler::State::Suspended) {
            // Fresh compensation actually restored the old route, but a
            // userspace image selected before this modeset has an obsolete
            // epoch and may already have consumed the last scene damage.
            // Keep native ownership/old pending tokens until retirement;
            // ask the restored route for a new real full image instead.
            output->m_forceFrame = true;
            output->m_target->invalidate();
            output->m_scheduler.request(Reason::Scene, true, true);
            output->armWakeup();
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
        if (outcome != DrmCommitStatus::RollbackFailed) {
            allowFreshRetry();
            notifyFifoInvalidations();
            return report(outcome);
        }
    }
    std::vector<std::pair<DrmOutput *, uint64_t>> discarded;
    for (auto &item : prepared) {
        auto *output = item->output;
        auto *batch = batchFor(output->m_device);
        if (!committed.succeeded && (!batch->committed || batch->restored))
            continue;
        if (item->reuse) {
            // All devices accepted, or this one kept its candidate after
            // failed compensation. Never retire the retained compositor FB.
            const bool confirmed = identityMatches(*item);
            output->resetNativeSequenceEpoch();
            output->m_presentations.discontinuity();
            if (!confirmed) {
                output->m_scanoutFrame.nativeConfirmed = false;
                output->m_scanout->m_acceptedVrrHint.reset();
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
        for (const uint64_t frame : output->dropOutstandingFrames())
            discarded.push_back({output, frame});
        output->releaseScanoutBuffers();
        output->m_bufferFrame = 0;
        output->destroyModeBlob();
        output->m_enabled = item->enabled;
        output->m_blanked = item->blanked;
        if (!item->enabled || item->blanked)
            output->hideCursor();
        output->m_scanout->m_activePlanes.clear();
        if (committed.succeeded)
            output->m_scanout->recordFixedRefresh();
        else
            output->m_scanout->m_acceptedVrrHint.reset(); // Native recovery is required.
        if (!item->enabled)
            continue;
        output->m_renderer->releaseTarget(output->m_target.get());
        output->m_target.reset();
        if (output->m_gbmSurface)
            gbm_surface_destroy(output->m_gbmSurface);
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
        output->m_scanoutFrame.nativeConfirmed = committed.succeeded;
        output->m_scanoutFrame.secure =
                output->m_secureScanout && isSecureConfiguration(output->m_scanoutFrame.planes);
        output->m_lastPresentedSecure = output->m_scanoutFrame.secure;
        output->m_scheduler.setPeriod(framePeriod(output->pacingRate()));
        if (committed.succeeded && !item->blanked) {
            output->m_scheduler.resume();
            output->m_forceFrame = true;
            output->scheduleFrame(Reason::Scene);
        }
    }
    // Observers must see every route updated before any completion notification.
    notifyFifoInvalidations();
    for (const auto &[output, frame] : discarded)
        output->frameDiscarded(frame);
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
    if (!m_renderer->beginFrame(target))
        return false;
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
    return m_renderer->endFrame();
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
    if (m_enabled)
        return true;
    if (!m_target || !m_renderer || !m_scanout || !m_acquireBuffer || !createModeBlob())
        return false;
    if (!m_pendingFrame.planes.empty() || !m_scanoutFrame.planes.empty()) {
        // Resume without requiring a third GBM buffer while both old frames may
        // still be held. A blocking modeset first establishes known scanout.
        const bool keepPending = !m_pendingFrame.planes.empty();
        SubmittedFrame &retained = keepPending ? m_pendingFrame : m_scanoutFrame;
        m_scheduler.resume();
        const auto frame = m_scheduler.begin();
        if (!frame || !commit(retained.planes, true, frame)) {
            m_scheduler.suspend();
            return false;
        }
        m_presentations.submitted(frame, retained.presentation);
        if (keepPending) {
            retire(m_scanoutFrame, render::SyncFence());
            m_scanoutFrame = std::move(m_pendingFrame);
            m_pendingFrame = SubmittedFrame();
        }
        m_bufferFrame = 0;
        m_scanoutFrame.nativeConfirmed = true; // Accepted blocking resume modeset.
        m_enabled = true;
        m_outstanding.push_back(frame);
        m_scheduler.submitted(frame);
        scheduleFrame(Reason::Resume);
        CF_INFO(cfDrm) << "Output resumed with retained scanout:" << m_config.name;
        return true;
    }
    m_enabled = true;
    m_scheduler.resume();
    const auto frame = m_scheduler.begin();
    if (!frame || !renderFrame(frame, true)) {
        if (frame)
            frameDiscarded(frame);
        std::erase(m_outstanding, frame);
        m_enabled = false;
        m_scheduler.suspend();
        return false;
    }
    m_scheduler.submitted(frame);
    frameDrawn(frame, aimedNs());
    CF_INFO(cfDrm) << "Output enabled:" << m_config.name;
    return true;
}

bool DrmOutput::retireForReprobe(bool connectorExists, bool keepRoute)
{
    m_retiring = true;
    invalidateFifoPacing();
    m_wakeup.stop();
    m_flipTimeout.stop();
    m_scheduler.suspend();
    hideCursor();
    if (!m_sessionActive || !m_sessionActive())
        return false;
    const auto showsClientBuffer = [this] {
        std::vector<const SubmittedFrame *> frames {&m_scanoutFrame, &m_pendingFrame};
        if (m_queuedFrame)
            frames.push_back(&m_queuedFrame->submitted);
        return std::any_of(frames.begin(), frames.end(), [](const SubmittedFrame *frame) {
            return std::any_of(frame->planes.begin(), frame->planes.end(),
                               [](const PlaneContent &content) {
                                   return content.isDirectScanout();
                               });
        });
    };
    // Keep an unowned former master's route until the new output's first
    // modeset, as before. For our own route do not carry an uncertain hint.
    const bool knownFixed = !m_enabled || !m_config.crtcProperties.id("VRR_ENABLED")
            || acceptedVrrHint() == false;
    if (m_scanout && !(keepRoute && connectorExists && !showsClientBuffer() && knownFixed)) {
        auto request = m_scanout->buildRequest({}, true, 0, true);
        if (!connectorExists) {
            std::erase_if(request.properties, [this](const auto &property) {
                return property.objectId == m_config.connectorId;
            });
        }
        if (!m_device->atomicCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
            return false;
        m_scanout->recordFixedRefresh();
    }
    m_enabled = false;
    resetNativeSequenceEpoch();
    for (const uint64_t frame : dropOutstandingFrames())
        frameDiscarded(frame);
    releaseScanoutBuffers();
    m_bufferFrame = 0;
    destroyModeBlob();
    m_presentations.abandon();
    m_prepareCallback = {};
    m_renderCallback = {};
    m_beginFrameCallback = {};
    m_scanoutPlanner = {};
    m_modeReuseVeto = {};
    presentationSubmitted = {};
    return true;
}

void DrmOutput::disable()
{
    resetNativeSequenceEpoch();
    invalidateFifoPacing();
    m_wakeup.stop();
    m_flipTimeout.stop();
    m_scheduler.suspend();
    for (const uint64_t frame : dropOutstandingFrames())
        frameDiscarded(frame);
    // An inactive session may still have old scanout references; both frames
    // are kept until their flip retires or a modeset replaces them.
    if (m_enabled && m_scanout) {
        if (m_sessionActive && m_sessionActive() && m_scanout->disable()) {
            releaseScanoutBuffers();
            m_bufferFrame = 0;
        } else {
            // We can no longer rely on our hint when another master owns the
            // CRTC or disabling the route failed.
            m_scanout->m_acceptedVrrHint.reset();
        }
    }
    if (m_cursor)
        m_cursor->hide();
    m_enabled = false;
    m_lastPresentedSecure = false;
    destroyModeBlob();
}

void DrmOutput::retire(SubmittedFrame &frame, const render::SyncFence &fence)
{
    for (PlaneContent &content : frame.planes) {
        if (content.buffer)
            content.buffer->onScanoutReleased(fence.duplicate());
    }
    frame.composited.reset();
    frame = SubmittedFrame();
}

void DrmOutput::releaseScanoutBuffers()
{
    if (m_queuedFrame) {
        retire(m_queuedFrame->submitted, render::SyncFence());
        m_queuedFrame.reset();
    }
    retire(m_pendingFrame, render::SyncFence());
    retire(m_scanoutFrame, render::SyncFence());
}

std::vector<uint64_t> DrmOutput::dropOutstandingFrames()
{
    if (m_queuedFrame) {
        retire(m_queuedFrame->submitted, render::SyncFence());
        m_queuedFrame.reset();
    }
    return std::exchange(m_outstanding, {});
}

bool DrmOutput::canScheduleImages() const
{
    return m_enabled && !m_blanked && !m_retiring && m_sessionActive && m_sessionActive();
}

bool DrmOutput::canRetryFailedImage(uint64_t nativeEpoch) const
{
    return nativeEpoch == m_nativeEpoch && canScheduleImages()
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
    const auto submitStart = m_now();
    const uint64_t nativeEpoch = queued.nativeEpoch;
    if (m_configuring || !canRetryFailedImage(nativeEpoch)
        || !commit(queued.submitted.planes, false, queued.frame)) {
        // The selected paint consumed scene damage even when configuration
        // forbade the ioctl altogether. Mark it before discard observers;
        // when the route is stale or inactive markFailedImage rejects it.
        const bool retry = markFailedImage(nativeEpoch);
        retire(queued.submitted, render::SyncFence());
        std::erase(m_outstanding, queued.frame);
        frameDiscarded(queued.frame);
        m_scheduler.failed(queued.frame);
        if (retry)
            requestFailedImageRetry(nativeEpoch);
        return 0;
    }
    queued.submitted.nativeSubmitStart = submitStart;
    m_presentations.submitted(queued.frame, queued.submitted.presentation);
    queued.submitted.releaseFence = std::move(m_lastReleaseFence);
    retire(m_pendingFrame, render::SyncFence());
    m_pendingFrame = std::move(queued.submitted);
    m_bufferFrame = queued.frame;
    return queued.frame;
}

void DrmOutput::clearPromotions()
{
    for (scene::SurfaceNode *node : m_promoted)
        node->setPromotedToOverlay(false);
    m_promoted.clear();
}

void DrmOutput::scheduleFrame(Reason reason, bool critical)
{
    if (m_retiring || m_blanked)
        return;
    if (reason == Reason::Startup || reason == Reason::Resume)
        m_forceFrame = true;
    m_scheduler.request(reason, m_fullRepaintQuery && m_fullRepaintQuery(), critical || m_forceFrame);
    armWakeup();
}

bool DrmOutput::fixedFifoRoute() const
{
    // The current backend never submits asynchronous flips. A future VRR or
    // tearing path must withdraw this proof before changing the timing policy,
    // not silently interpret a variable/unknown hint as fixed.
    return m_enabled && !m_blanked && !m_retiring && !m_secureScanout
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
    if (flip.epoch != m_fifoClockEpoch || !fixedFifoRoute() || !presented
        || *presented <= render::OutputScheduler::Time()
        || flip.submitStarted <= render::OutputScheduler::Time()
        || *presented < std::chrono::floor<std::chrono::microseconds>(flip.submitStarted)
        || *presented > flip.receivedAt
        || (m_fifoLastPresented && *presented <= *m_fifoLastPresented))
        return false;
    // Require a real counter within this incarnation. Zero can be an actual
    // wrap only once an advancing counter was proved. A driver name or two
    // zero-sequence host timestamps cannot establish a fixed display clock.
    if (!m_fifoLastSequence)
        return flip.sequence != 0;
    const uint32_t step = flip.sequence - *m_fifoLastSequence;
    return step != 0 && step < 0x80000000u;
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
    if (!m_pendingFrame.fifoCaptured || m_bufferFrame != frame)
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

void DrmOutput::setFrameRateCap(double hz)
{
    // Validate before the reciprocal and floating-point to integer conversion.
    if (!render::validFrameRateCap(hz))
        return;
    const auto interval = hz == 0 ? render::OutputScheduler::Duration::zero() : framePeriod(hz);
    if (interval == m_scheduler.frameIntervalCap())
        return;
    m_scheduler.setFrameIntervalCap(interval);
    // Unlike ordinary damage, changing policy can move a deadline either way.
    m_wakeup.stop();
    armWakeup();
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
    const auto deadline = m_scheduler.deadline();
    if (!deadline || !canScheduleImages()) {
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
    const auto ms = std::chrono::floor<std::chrono::milliseconds>(remaining).count();
    m_wakeup.start(std::chrono::milliseconds(std::max<int64_t>(0, ms)));
}

uint64_t DrmOutput::aimedNs() const
{
    const auto aimed = m_scheduler.frameTime() + m_scheduler.period();
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(aimed.time_since_epoch())
                           .count());
}

void DrmOutput::wakeup()
{
    // The seat can become inactive after a deadline was armed, including
    // during a failed native ioctl's callbacks. Do not retry that route.
    if (!canScheduleImages())
        return;
    const uint64_t nativeEpoch = m_nativeEpoch;
    const auto frame = m_scheduler.begin();
    const uint64_t fifoRequestEpoch = m_fifoClockEpoch;
    const uint64_t fifoRequestRoute = m_fifoRouteSerial;
    const bool fifoRequest = frame && std::exchange(m_fifoOpportunityPending, false);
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
    if (deferConfiguration())
        return;
    auto demand = render::FrameDemand::Draw;
    if (frame && m_beginFrameCallback) {
        const double timeMs = std::chrono::duration<double, std::milli>(
                m_scheduler.sampleTime().time_since_epoch()).count();
        demand = m_beginFrameCallback(timeMs);
        if (m_forceFrame)
            demand = render::FrameDemand::Draw;
    }
    if (deferConfiguration())
        return;
    // beginFrame advances the compositor and may reenter native layout or
    // seat operations. Its old selection cannot render a replacement route.
    if (frame && (nativeEpoch != m_nativeEpoch || !canScheduleImages()
                  || m_configuring || !m_scheduler.isRendering(frame))) {
        if (nativeEpoch == m_nativeEpoch && m_scheduler.isRendering(frame))
            m_scheduler.skipped(frame); // no callback/presentation: it never drew
        armWakeup();
        return;
    }
    if (frame && demand != render::FrameDemand::Draw) {
        m_scheduler.skipped(frame);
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
        if (renderFrame(frame, false)) {
            m_forceFrame = false;
            const bool submitted = m_scheduler.submitted(frame);
            if (m_bufferFrame == frame) {
                if (!submitted)
                    invalidateFifoPacing();
                else
                    acceptFifoSelection(frame);
            }
            frameDrawn(frame, aimedNs());
            if (compositorChange && compositorFrameDrawn)
                compositorFrameDrawn();
            const auto took = m_now() - started;
            if (took > m_scheduler.period()) {
                CF_DEBUG(cfDrm) << "Composited frame" << frame << "for" << m_config.name << "in"
                                << std::chrono::duration<double, std::milli>(took).count()
                                << "ms, longer than its refresh period";
            }
        } else {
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
    armWakeup();
}

bool DrmOutput::renderFrame(uint64_t frame, bool modeset)
{
    bool prepared = false;
    const uint64_t nativeEpoch = m_nativeEpoch;
    const uint64_t fifoSelectionEpoch = m_fifoClockEpoch;
    base::AutoReset<uint64_t> selection(m_fifoSelectingGeneration, frame);
    base::AutoReset<uint64_t> epoch(m_fifoSelectingEpoch, fifoSelectionEpoch);
    base::AutoReset<uint64_t> route(m_fifoSelectingRouteSerial, m_fifoRouteSerial);
    base::AutoReset<bool> image(m_fifoSelectingImage, true);
    base::AutoReset<bool> captured(m_fifoSelectingCaptured, false);
    if (renderAttempt(frame, modeset, m_directScanoutEnabled, prepared, fifoSelectionEpoch))
        return true;
    if (!m_directScanoutEnabled || !canScheduleImages() || nativeEpoch != m_nativeEpoch
        || !m_scheduler.isRendering(frame))
        return false;

    // A configuration that passed TEST_ONLY can still fail the real commit; the
    // frame is then composited.
    CF_WARNING(cfDrm) << "Hardware plane commit failed; compositing this frame instead";
    return renderAttempt(frame, modeset, false, prepared, fifoSelectionEpoch, true);
}

bool DrmOutput::renderAttempt(uint64_t frame, bool modeset, bool allowPromotion, bool &prepared,
                              uint64_t fifoSelectionEpoch, bool retry)
{
    if (!canScheduleImages() || !m_renderer->beginFrame(m_target.get()))
        return false;

    const uint64_t nativeEpoch = m_nativeEpoch;
    render::PresentationSubmission presentation;

    struct ResetCapture {
        render::Renderer *renderer;

        ~ResetCapture()
        {
            renderer->presentationSubmission = nullptr;
            renderer->frameTime = -1;
            renderer->framePeriod = 0;
        }
    } resetCapture {m_renderer};

    m_renderer->presentationSubmission = &presentation;
    m_renderer->frameTime = std::chrono::duration<double, std::milli>(
                                    m_scheduler.sampleTime().time_since_epoch())
                                    .count();
    m_renderer->framePeriod =
            std::chrono::duration<double, std::milli>(m_scheduler.period()).count();
    ++m_frameCount;
    if (std::find(m_outstanding.begin(), m_outstanding.end(), frame) == m_outstanding.end())
        m_outstanding.push_back(frame);
    if (!prepared && m_prepareCallback)
        m_prepareCallback(*m_renderer, frame);
    prepared = true;

    // The primary plane's current framebuffer stands in for this frame's: same
    // size, format and modifier.
    PlaneContent composited;
    if (!m_scanoutFrame.planes.empty() && !m_scanoutFrame.planes.front().isDirectScanout())
        composited = m_scanoutFrame.planes.front();

    scene::OverlayPlan plan;
    std::vector<PlaneContent> planes;
    // A plane the blend cannot reach would show untinted; the cursor's image
    // carries the tint instead.
    const bool blended = blendsColorTransform();
    if (m_cursor)
        m_cursor->setTint(blended ? m_colorTransform : render::ColorTransform());
    if (allowPromotion && !blended && !m_secureScanout && !modeset && m_scanout
        && m_scanoutPlanner) {
        plan = m_scanoutPlanner(size(), m_scanout->maxOverlays());
        planes = m_scanout->validate(plan, composited, m_modeBlobId);
    }

    const bool direct = !planes.empty() && planes.front().isDirectScanout();
    for (PlaneContent &content : planes) {
        if (!content.node)
            continue;
        content.node->setPromotedToOverlay(true);
        m_promoted.push_back(content.node);
        presentation.add(content.node->presentationContent(), true);
    }

    std::unique_ptr<CompositedBuffer> compositedBuffer;
    render::GpuTimer::Mark drawnMark;
    render::SyncFence drawnFence;
    if (direct) {
        m_renderer->cancelFrame();
    } else {
        // Plane promotion changes pixels without changing scene revisions.
        if (retry || planes.size() > 1 || m_scanoutFrame.planes.size() > 1) {
            const auto viewport = m_renderer->outputContext().logicalViewport;
            m_renderer->prepareDamage(viewport.isEmpty() ? base::Rect(size()) : viewport,
                                      {});
        }
        // A buffer kept from an earlier frame holds another tint, or none.
        if (blended || m_untintedRepaints > 0)
            m_renderer->invalidateFrame();
        if (m_renderCallback)
            m_renderCallback(*m_renderer, frame);
        // After the scene and the captures that copy it, which stay untinted.
        if (blended)
            m_renderer->tintFrame(m_colorTransform);
        if (m_renderer->marksDrawn())
            drawnMark = m_renderer->markDrawn();
        else
            drawnFence = m_renderer->createReleaseFence();
        if (!m_enabled || !m_renderer->endFrame()) {
            clearPromotions();
            return false;
        }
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

    // A prepare/paint observer may have changed the native route. A
    // non-modeset render selected for the old token must not submit now.
    if (!modeset && (nativeEpoch != m_nativeEpoch || !canScheduleImages()
                    || !m_scheduler.isRendering(frame))) {
        clearPromotions();
        return false;
    }
    const bool queue = !modeset && m_bufferFrame != 0;
    const auto submitStart = m_now();
    if (!queue && !commit(planes, modeset, frame)) {
        clearPromotions();
        return false;
    }

    if (direct)
        ++m_directScanoutFrames;
    if (planes.size() > 1)
        ++m_overlayFrames;
    if (presentationSubmitted)
        presentationSubmitted(presentation);
    SubmittedFrame submitted;
    if (!queue)
        submitted.nativeSubmitStart = submitStart;
    submitted.fifoSelectionEpoch = fifoSelectionEpoch;
    submitted.fifoRouteSerial = m_fifoSelectingRouteSerial;
    submitted.fifoCaptured = m_fifoSelectingCaptured;
    submitted.presentation = std::move(presentation);
    if (!queue)
        m_presentations.submitted(frame, submitted.presentation);
    submitted.planes = std::move(planes);
    submitted.composited = std::move(compositedBuffer);
    submitted.drawnMark = std::move(drawnMark);
    submitted.drawnFence = std::move(drawnFence);
    if (!queue)
        submitted.releaseFence = std::move(m_lastReleaseFence);
    submitted.secure = m_secureScanout && isSecureConfiguration(submitted.planes)
            && (!m_secureContentCheck || m_secureContentCheck(m_renderer->frameTime));
    for (PlaneContent &content : submitted.planes) {
        if (content.buffer)
            content.buffer->onScanoutAcquired();
    }

    if (queue) {
        if (m_queuedFrame) {
            const uint64_t stale = m_queuedFrame->frame;
            retire(m_queuedFrame->submitted, render::SyncFence());
            m_queuedFrame.reset();
            frameDiscarded(stale);
            m_scheduler.failed(stale);
        }
        m_queuedFrame = QueuedFrame {frame, std::move(submitted), nativeEpoch};
    } else if (modeset) {
        // A blocking modeset has already taken effect, so the previous frame is
        // done being read the moment it returns.
        releaseScanoutBuffers();
        m_scanoutFrame = std::move(submitted);
        m_scanoutFrame.nativeConfirmed = true; // Accepted blocking modeset.
        m_lastPresentedSecure = m_scanoutFrame.secure;
        m_bufferFrame = 0;
    } else {
        retire(m_pendingFrame, render::SyncFence());
        m_pendingFrame = std::move(submitted);
        m_bufferFrame = frame;
    }

    clearPromotions();
    return true;
}

void DrmOutput::dispatchPageFlip(FlipEvent event, uint32_t seconds, uint32_t microseconds,
                                 uint32_t sequence)
{
    if (event.output)
        event.output->onPageFlip(event.frame, seconds, microseconds, sequence);
}

void DrmOutput::onPageFlip(uint64_t frame, uint32_t seconds, uint32_t microseconds,
                           uint32_t sequence)
{
    const auto event = m_events.extract(frame);
    if (!event)
        return; // One unique kernel event per token.
    ++m_completions; // Lifetime count, not a native timing-epoch sample.
    const uint32_t timeMs = seconds * 1000u + microseconds / 1000u;
    if (event.mapped()->nativeEpoch != m_nativeEpoch) {
        ++m_kernelUnclassified;
        m_presentations.abandon(frame);
        finishFlip(frame, timeMs, std::nullopt);
        return;
    }
    // Capture this actual receipt before any callback can advance the clock.
    // Both FIFO validity checks below use the same immutable upper bound.
    const FifoFlip fifoFlip {event.mapped()->fifoClockEpoch,
                             event.mapped()->fifoSubmitStarted, m_now(), sequence};
    const bool currentNativeEvent =
            std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end();
    // virtio-gpu stamps every flip with sequence 0 under a made-up refresh.
    // Consecutive zeros must be in the same modeset epoch.
    if (!m_unsynced && currentNativeEvent && sequence == 0 && m_epochLastSequence == 0
        && !m_device->flipTimesMarkRefresh() && fifoFlip.epoch == m_fifoClockEpoch
        && (!m_fifoLastPresented || m_fifoLastSequence == 0)) {
        m_unsynced = true;
        invalidateFifoPacing();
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
        if (m_pendingFrame.planes.size() > 1)
            ++m_kernelOverlay;
    } else {
        ++m_kernelUnclassified;
    }
    m_lastSequence = sequence;
    m_lastTimeMs = timeMs;
    // std::steady_clock is CLOCK_MONOTONIC on Linux, the clock a monotonic
    // DRM device stamps its events with.
    std::optional<render::OutputScheduler::Time> presented;
    if (m_monotonicClock && microseconds < 1000000) {
        presented = render::OutputScheduler::Time(std::chrono::seconds(seconds)
                                                  + std::chrono::microseconds(microseconds));
    }
    m_presentations.complete(frame, seconds, microseconds, sequence, m_monotonicClock,
                             pacingRate(), presentationOutput);
    // Completion may run callbacks that replace the mode. Do not let the
    // old event establish ownership or timing in the new epoch.
    if (event.mapped()->nativeEpoch != m_nativeEpoch)
        presented.reset();
    // Presentation callbacks may have synchronously changed the route. Use
    // the exact epoch from the accepted ioctl, not an earlier boolean.
    if (fifoFlip.epoch == m_fifoClockEpoch
        && std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end()
        && !validFifoFlip(fifoFlip, presented))
        invalidateFifoPacing();
    finishFlip(frame, timeMs, presented, fifoFlip);
}

void DrmOutput::finishFlip(uint64_t frame, uint32_t timeMs,
                           std::optional<render::OutputScheduler::Time> presented,
                           std::optional<FifoFlip> fifoFlip)
{
    const bool outstanding = std::find(m_outstanding.begin(), m_outstanding.end(), frame)
            != m_outstanding.end();
    uint64_t queuedAccepted = 0;
    if (m_events.empty())
        m_flipTimeout.stop();
    else
        m_flipTimeout.start();
    // Before commitQueued() puts the next flip in flight.
    if (m_cursor && m_events.empty())
        m_cursor->setFlipPending(false);
    if (frame == m_bufferFrame && !m_pendingFrame.planes.empty()) {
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
        retire(m_scanoutFrame, m_pendingFrame.releaseFence);
        m_scanoutFrame = std::move(m_pendingFrame);
        // The timeout also calls finishFlip, but its synthetic completion is
        // not proof that this specific framebuffer reached the CRTC.
        const auto submittedAt = m_scanoutFrame.nativeSubmitStart;
        // DRM's timestamp has microsecond precision. Require the correlated
        // real event to be no earlier than this actual ioctl's start at
        // that precision, and no later than the monotonic clock now.
        m_scanoutFrame.nativeConfirmed = presented && submittedAt && !m_unsynced
                && *presented >= std::chrono::floor<std::chrono::microseconds>(*submittedAt)
                && *presented <= m_now();
        m_lastPresentedSecure = m_scanoutFrame.secure;
        m_pendingFrame = SubmittedFrame();
        m_bufferFrame = 0;
        // Before anyone hears of this completion: the next frame is already
        // drawn, and every microsecond it waits here is latency.
        queuedAccepted = commitQueued();
    }
    // A device without vblank stamps when the host finished, which is no
    // refresh to lay the slots on.
    if (m_scheduler.complete(frame, m_unsynced ? std::nullopt : presented)) {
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
                if (!newProof && queuedAccepted && fifoFlip->epoch == m_fifoClockEpoch)
                    acceptFifoSelection(queuedAccepted);
            } else {
                invalidateFifoPacing();
            }
        }
        imagePresented(frame,
                              presented ? uint64_t(std::chrono::nanoseconds(
                                                           presented->time_since_epoch())
                                                           .count())
                                        : 0);
        framePresented(timeMs, frame);
    } else if (outstanding && fifoFlip && fifoFlip->epoch == m_fifoClockEpoch) {
        // An out-of-order completion cannot certify this incarnation.
        invalidateFifoPacing();
    }
    recheckFifoIdleAfterRetirement();
    armWakeup();
}

void DrmOutput::onFlipTimeout()
{
    if (m_events.empty())
        return;
    const auto oldest = m_events.begin();
    const uint64_t frame = oldest->first;
    ++m_flipTimeouts;
    CF_WARNING(cfDrm) << "No page flip event on" << m_config.name << "for frame" << frame
                      << "within"
                      << std::chrono::duration_cast<std::chrono::milliseconds>(m_flipTimeout.interval())
                                .count()
                     << "ms; no longer waiting for it";
    const uint64_t oldEpoch = oldest->second->fifoClockEpoch;
    retireEvent(std::move(oldest->second));
    m_events.erase(oldest);
    if (oldEpoch == m_fifoClockEpoch
        && std::find(m_outstanding.begin(), m_outstanding.end(), frame) != m_outstanding.end())
        invalidateFifoPacing();
    m_presentations.abandon(frame);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            m_now().time_since_epoch());
    finishFlip(frame, uint32_t(now.count()), std::nullopt);
}

void DrmOutput::retireEvent(std::unique_ptr<FlipEvent> event)
{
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
    add("period-ns");
    add(std::chrono::duration_cast<std::chrono::nanoseconds>(m_scheduler.period()).count());
    for (const auto &[label, value] : {std::pair<const char *, uint64_t> {"renders", m_frameCount},
                                       {"KMS-commits", m_commits},
                                       {"normal-commits", m_flipCommits},
                                       {"unique-completions", m_completions},
                                       {"kernel-composited-events", m_kernelComposited},
                                       {"kernel-direct-events", m_kernelDirect},
                                       {"kernel-overlay-events", m_kernelOverlay},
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
    add(m_cursor != nullptr);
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
    for (int i = 0; i < 5; ++i)
        add(s.reasons[i]);
    return line;
}

bool DrmOutput::commit(const std::vector<PlaneContent> &planes, bool modeset, uint64_t frame)
{
    if (!m_scanout)
        return false;

    FlipEvent *token = nullptr;
    if (frame) {
        auto event = std::make_unique<FlipEvent>(FlipEvent {weakPtr(), frame});
        event->nativeEpoch = m_nativeEpoch + (modeset ? 1 : 0);
        token = event.get();
        m_events.emplace(frame, std::move(event));
    }

    render::SyncFence releaseFence;
    const bool ok = m_scanout->commit(planes, modeset, token, m_modeBlobId,
                                      modeset ? nullptr : &releaseFence, m_secureScanout, [this, frame] {
        if (const auto event = m_events.find(frame); event != m_events.end()) {
            event->second->fifoClockEpoch = m_fifoClockEpoch;
            event->second->fifoSubmitStarted = m_now();
        }
    });
    if (!ok) {
        if (frame)
            m_events.erase(frame);
        CF_WARNING(cfDrm).printf("Atomic commit failed (%s): %s", modeset ? "modeset" : "flip",
                                 strerror(errno));
        return false;
    }

    if (modeset && m_cursor)
        m_cursor->invalidatePosition();
    if (frame && m_cursor)
        m_cursor->setFlipPending(true);
    if (frame && !m_flipTimeout.isActive())
        m_flipTimeout.start();
    if (modeset) {
        resetNativeSequenceEpoch();
        m_presentations.discontinuity();
    }
    m_lastReleaseFence = std::move(releaseFence);
    ++m_commits;
    if (!modeset)
        ++m_flipCommits;
    return true;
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
    if (m_blanked || !m_enabled)
        return true;
    if (!m_cursor)
        return false;
    return m_cursor->setImage(image.pixels, image.size, image.stride, image.hotspot);
}

void DrmOutput::hideCursor()
{
    if (m_cursor)
        m_cursor->hide();
}

void DrmOutput::moveCursor(const base::PointF &position)
{
    if (m_cursor)
        m_cursor->move(position.toPoint());
}

} // namespace cutefish::backend
