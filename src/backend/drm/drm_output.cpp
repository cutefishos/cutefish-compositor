// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_output.h"


#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <sys/epoll.h>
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
constexpr int kAcquireDrainTimeoutMs = 100;
constexpr unsigned kFastRepliesToWait = 2;
constexpr unsigned kFastReplyRetryRefreshes = 64;
constexpr auto kFastReplyWait = std::chrono::microseconds(350);
constexpr auto kFastReplySlack = std::chrono::microseconds(50);
constexpr auto kAdaptiveReplyHeadroom = std::chrono::microseconds(150);
constexpr unsigned kAdaptiveReplyMinBackoff = 80;
constexpr unsigned kAdaptiveReplyMaxBackoff = 240;
constexpr unsigned kAdaptiveReplyRecoveryFrames = 64;
constexpr auto kMaxHealthyWakeupLag = std::chrono::microseconds(200);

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
    m_acquireTimeout.setSingleShot(true);
    m_acquireTimeout.setInterval(std::chrono::seconds(1));
    m_acquireTimeout.onTimeout = [this] { onAcquireTimeout(); };
    m_scheduler.setMaxPendingFrames(2);
}

DrmOutput::~DrmOutput()
{
    disable();
    for (auto &entry : m_events)
        retireEvent(std::move(entry.second));
    reportStats();
    m_cursor.reset();
    abandonAcquiringFrame(true);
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
            route = chooseCrossGpuTransfer({false, false, false,
                                            gbm_bo_get_format(bo) == DRM_FORMAT_XRGB8888,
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

void DrmOutput::setBeginFrameCallback(std::function<bool(double)> callback)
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
        m_queuedFrame->withdrawn = true;
    if (m_acquiringFrame)
        m_acquiringFrame->withdrawn = true;
    m_repaintAfterRejection = false;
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

bool DrmOutput::configure(const std::vector<Configuration> &configuration, bool testOnly,
                          DrmCommitStatus *status, std::string *diagnostic,
                          DrmDeviceApi **failedDevice)
{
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
    std::vector<std::unique_ptr<base::AutoReset<bool>>> guards;
    for (const auto &change : configuration) {
        auto *output = change.output;
        if (!output || !output->m_scanout || !output->m_device || output->m_configuring
            || connectors.contains({output->m_device, output->m_config.connectorId})
            || crtcs.contains({output->m_device, output->m_config.crtcId})
            || primaryPlanes.contains({output->m_device, output->m_config.planeId}))
            return report(DrmCommitStatus::InvalidRequest);
        device = output->m_device;
        connectors.insert({device, output->m_config.connectorId});
        crtcs.insert({device, output->m_config.crtcId});
        primaryPlanes.insert({device, output->m_config.planeId});
        if (output->m_backend)
            epochs[output->m_backend] = output->m_backend->topologyEpoch();
        guards.push_back(std::make_unique<base::AutoReset<bool>>(output->m_configuring, true));
    }
    const auto valid = [&] {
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
    if (!valid())
        return report(DrmCommitStatus::Invalidated);
    report(DrmCommitStatus::PreparationFailed);

    struct Prepared {
        DrmOutput *output = nullptr;
        drmModeModeInfo mode = {};
        bool enabled = false;
        bool blanked = false;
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
        const auto previous = output->m_scanout->buildRequest(oldPlanes, true, output->m_modeBlobId,
                                                              !output->m_enabled);
        batch->previous.properties.insert(batch->previous.properties.end(),
                                          previous.properties.begin(), previous.properties.end());
        prepared.push_back(std::move(item));
    }
    DrmCommitStatus outcome = DrmCommitStatus::Success;
    if (testOnly) {
        for (const auto &batch : batches) {
            device = batch->device;
            DrmCommitCoordinator coordinator(batch->device);
            outcome = coordinator.execute(batch->candidate, true, DRM_MODE_ATOMIC_ALLOW_MODESET,
                                          nullptr, valid);
            if (outcome != DrmCommitStatus::Success)
                break;
        }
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
                                 batch->committed = batch->device->atomicCommit(
                                         batch->candidate, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 if (!batch->committed)
                                     outcome = DrmCommitStatus::CommitFailed;
                                 return batch->committed;
                             },
                             [batch] {
                                 batch->restored = batch->device->atomicCommit(
                                         batch->previous, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 return batch->restored;
                             }});
    }
    const auto committed = DrmMultiDeviceCommitCoordinator::run(transactions, 0, [&] {
        return valid() ? 0 : 1;
    });
    if (!committed.succeeded) {
        detail = committed.failedDevice + ": " + committed.message;
        CF_WARNING(cfDrm) << detail;
        if (outcome == DrmCommitStatus::Success)
            outcome = DrmCommitStatus::Invalidated;
        for (const auto &batch : batches)
            if (batch->committed && !batch->restored)
                outcome = DrmCommitStatus::RollbackFailed;
        if (outcome != DrmCommitStatus::RollbackFailed)
            return report(outcome);
    }
    std::vector<std::pair<DrmOutput *, uint64_t>> discarded;
    for (auto &item : prepared) {
        auto *output = item->output;
        auto *batch = batchFor(output->m_device);
        if (!committed.succeeded && (!batch->committed || batch->restored))
            continue;
        output->m_wakeup.stop();
        output->abandonAcquiringFrame(!item->enabled);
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
        if (!item->enabled)
            continue;
        output->m_renderer->releaseTarget(output->m_target.get());
        output->m_target.reset();
        if (output->m_gbmSurface)
            gbm_surface_destroy(output->m_gbmSurface);
        output->m_gbmSurface = std::exchange(item->surface, nullptr);
        output->m_target = std::move(item->target);
        output->m_modeBlobId = std::exchange(item->blob, 0);
        output->m_config.mode = item->mode;
        output->m_scanout->m_config.modeSize = output->size();
        output->m_scanout->m_activePlanes = {output->m_config.planeId};
        output->m_scanout->m_colorPending = false;
        output->m_scanoutFrame.planes = {item->buffer->primary};
        output->m_scanoutFrame.composited = std::move(item->buffer);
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
    if (!frame || renderFrame(frame, true, false, m_now()) != RenderResult::Submitted) {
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
    m_wakeup.stop();
    m_flipTimeout.stop();
    abandonAcquiringFrame(true);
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
    if (m_scanout && !(keepRoute && connectorExists && !showsClientBuffer())) {
        auto request = m_scanout->buildRequest({}, true, 0, true);
        if (!connectorExists) {
            std::erase_if(request.properties, [this](const auto &property) {
                return property.objectId == m_config.connectorId;
            });
        }
        if (!m_device->atomicCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
            return false;
    }
    m_enabled = false;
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
    presentationSubmitted = {};
    return true;
}

void DrmOutput::disable()
{
    m_wakeup.stop();
    m_flipTimeout.stop();
    abandonAcquiringFrame(true);
    m_scheduler.suspend();
    for (const uint64_t frame : dropOutstandingFrames())
        frameDiscarded(frame);
    // An inactive session may still have old scanout references; both frames
    // are kept until their flip retires or a modeset replaces them.
    if (m_enabled && m_sessionActive && m_sessionActive() && m_scanout && m_scanout->disable()) {
        releaseScanoutBuffers();
        m_bufferFrame = 0;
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
    m_feedbackUntil = m_feedbackPresented = m_replyBy = m_fastReplyBy = {};
    m_consecutiveFastReplies = 0;
    m_fastReplyFrameDue = m_fastReplyRetry = {};
    m_adaptiveReplyFrameDue = m_adaptiveReplyRetry = {};
    m_adaptiveBackoffRefreshes = kAdaptiveReplyMinBackoff;
    m_adaptiveCleanFrames = 0;
    m_wakeupTarget = {};
    m_promptReply = false;
    m_averageSubmitTime = {};
    m_replyEstimate = {};
    m_averageWakeupLag = {};
    m_repaintAfterRejection = false;
    if (m_queuedFrame) {
        retire(m_queuedFrame->submitted, render::SyncFence());
        m_queuedFrame.reset();
    }
    return std::exchange(m_outstanding, {});
}

bool DrmOutput::canSubmitFrame() const
{
    return m_enabled && !m_blanked && !m_retiring && !m_configuring && m_sessionActive
            && m_sessionActive();
}

void DrmOutput::commitQueued()
{
    if (!m_queuedFrame)
        return;
    QueuedFrame queued = std::move(*m_queuedFrame);
    m_queuedFrame.reset();
    const bool submit = !queued.withdrawn && canSubmitFrame();
    if (!submit || !commit(queued.submitted.planes, false, queued.frame)) {
        const bool recover = submit && (!m_secureScanout || queued.submitted.secure);
        // Swap history can include the rejected primary with holes for overlays.
        // Even an independent lock/policy redraw must start with a full repair.
        m_target->invalidate();
        retire(queued.submitted, render::SyncFence());
        std::erase(m_outstanding, queued.frame);
        m_scheduler.failed(queued.frame);
        if (recover && canSubmitFrame()) {
            // submitted() consumed the original demand at draw time. Order a new
            // draw *after* failed() installs the backoff; never replay these planes.
            m_repaintAfterRejection = true;
            m_scheduler.request(Reason::Scene, true);
        }
        armWakeup();
        frameDiscarded(queued.frame);
        return;
    }
    m_presentations.submitted(queued.frame, queued.submitted.presentation);
    queued.submitted.releaseFence = std::move(m_lastReleaseFence);
    retire(m_pendingFrame, render::SyncFence());
    m_pendingFrame = std::move(queued.submitted);
    m_bufferFrame = queued.frame;
}

void DrmOutput::clearPromotions()
{
    for (scene::SurfaceNode *node : m_promoted)
        node->setPromotedToOverlay(false);
    m_promoted.clear();
}

void DrmOutput::scheduleFrame(Reason reason)
{
    if (m_retiring || m_blanked)
        return;
    // Time the replacement of the exact content that received feedback.
    // Unrelated surface commits must not count as a prompt response.
    if (m_replyBy != render::OutputScheduler::Time {}) {
        const auto now = m_now();
        if (now > m_replyBy) {
            m_promptReply = false;
            m_consecutiveFastReplies = 0;
            m_replyBy = {};
        } else if (auto source = m_feedbackSource.lock(); source && source->superseded()) {
            m_promptReply = true;
            m_consecutiveFastReplies = now <= m_fastReplyBy
                    ? std::min(kFastRepliesToWait, m_consecutiveFastReplies + 1) : 0;
            if (m_feedbackPresented != render::OutputScheduler::Time {}
                && now >= m_feedbackPresented) {
                const auto replyDelay = now - m_feedbackPresented;
                if (m_replyEstimate == render::OutputScheduler::Duration::zero()
                    || replyDelay >= m_replyEstimate) {
                    m_replyEstimate = replyDelay;
                } else {
                    m_replyEstimate -= (m_replyEstimate - replyDelay) / 8;
                }
            }
            m_feedbackUntil = {};
            m_replyBy = {};
        }
    }
    if (reason == Reason::Startup || reason == Reason::Resume)
        m_forceFrame = true;
    // A new positive hint can advance a deadline. Once one is pending, later
    // requests cannot change the hint and need not visit the scene again.
    const bool full = !m_scheduler.fullRepaintRequested() && m_fullRepaintQuery && m_fullRepaintQuery();
    m_scheduler.request(reason, full);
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
    if (!deadline || (m_averageSubmitTime >= m_scheduler.period() / 3
                      && m_scheduler.waitsForPendingVblank())) {
        m_wakeup.stop();
        return;
    }
    // A competing repaint can be due before a presentation-paced client
    // returns its next commit. As soon as that content changes, draw normally.
    if (m_feedbackUntil != render::OutputScheduler::Time {} && !m_forceFrame
        && !m_secureScanout && !m_repaintAfterRejection) {
        const auto now = m_now();
        if (now < m_feedbackUntil) {
            const auto source = m_feedbackSource.lock();
            if (source && !source->superseded()) {
                const auto target = std::max(*deadline, m_feedbackUntil);
                if (!m_wakeup.isActive() || m_armedDeadline != target) {
                    m_armedDeadline = target;
                    const auto delay = std::max(target - now,
                                                render::OutputScheduler::Duration::zero());
                    m_wakeupTarget = now + delay;
                    m_wakeup.start(delay);
                }
                return;
            }
        }
    }
    // Damage cannot push a deadline back; a flip that moved the slots can
    // bring it forward.
    if (m_wakeup.isActive() && *deadline >= m_armedDeadline)
        return;
    m_armedDeadline = *deadline;
    // Rounded down: OutputScheduler::begin() takes a wakeup within its slack
    // of the deadline, where rounding up would start the frame late.
    const auto now = m_now();
    const auto remaining = *deadline - now;
    const auto ms = std::chrono::floor<std::chrono::milliseconds>(remaining).count();
    const auto delay = std::chrono::milliseconds(std::max<int64_t>(0, ms));
    m_wakeupTarget = now + delay;
    m_wakeup.start(delay);
}

uint64_t DrmOutput::aimedNs() const
{
    const auto aimed = m_scheduler.frameTime() + m_scheduler.period();
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(aimed.time_since_epoch())
                           .count());
}

void DrmOutput::finishSubmittedFrame(uint64_t frame, bool compositorChange,
                                     render::OutputScheduler::Time started)
{
    m_repaintAfterRejection = false;
    m_forceFrame = false;
    m_scheduler.submitted(frame);
    frameDrawn(frame, aimedNs());
    if (compositorChange && compositorFrameDrawn)
        compositorFrameDrawn();
    const auto now = m_now();
    const auto period = m_scheduler.period();
    if (m_fastReplyFrameDue != render::OutputScheduler::Time {}) {
        // A late submission after choosing to wait consumes the next refresh's
        // margin. Give the other surfaces time to recover their cadence.
        if (now + period / 18 >= m_fastReplyFrameDue)
            m_fastReplyRetry = now + kFastReplyRetryRefreshes * period;
        m_fastReplyFrameDue = {};
    }
    if (m_adaptiveReplyFrameDue != render::OutputScheduler::Time {}) {
        // Back off progressively when an adaptive wait lands inside or past the
        // scanout latch margin, protecting background cadence under GPU spikes.
        if (now + period / 18 >= m_adaptiveReplyFrameDue) {
            m_adaptiveReplyRetry = now + m_adaptiveBackoffRefreshes * period;
            m_adaptiveBackoffRefreshes =
                    std::min(kAdaptiveReplyMaxBackoff, m_adaptiveBackoffRefreshes * 2);
            m_adaptiveCleanFrames = 0;
        } else if (++m_adaptiveCleanFrames >= kAdaptiveReplyRecoveryFrames) {
            m_adaptiveBackoffRefreshes = kAdaptiveReplyMinBackoff;
            m_adaptiveCleanFrames = 0;
        }
        m_adaptiveReplyFrameDue = {};
    }
    const auto took = now - started;
    // A lone dispatch stall can saturate the peak-based draw budget. Only
    // adjust the pacing of an output that repeatedly takes time to submit.
    m_averageSubmitTime += (std::clamp(took, render::OutputScheduler::Duration::zero(),
                                      m_scheduler.period()) - m_averageSubmitTime) / 8;
    if (took > m_scheduler.period()) {
        CF_DEBUG(cfDrm) << "Composited frame" << frame << "for" << m_config.name << "in"
                        << std::chrono::duration<double, std::milli>(took).count()
                        << "ms, longer than its refresh period";
    }
}

void DrmOutput::finishFailedFrame(uint64_t frame, bool repairing)
{
    m_fastReplyFrameDue = {};
    m_adaptiveReplyFrameDue = {};
    std::erase(m_outstanding, frame);
    if (repairing && !m_repaintAfterRejection)
        m_scheduler.skipped(frame); // Policy cancelled the repair, not a KMS failure.
    else
        m_scheduler.failed(frame);
    frameDiscarded(frame);
}

void DrmOutput::wakeup()
{
    if (m_wakeupTarget != render::OutputScheduler::Time {}) {
        const auto lag = std::clamp(m_now() - m_wakeupTarget,
                                    render::OutputScheduler::Duration::zero(),
                                    m_scheduler.period());
        m_averageWakeupLag += (lag - m_averageWakeupLag) / 8;
        m_wakeupTarget = {};
    }
    const auto frame = m_scheduler.begin();
    const bool compositorChange = frame && std::exchange(m_compositorChange, false);
    const bool drawn = frame && canSubmitFrame()
            && (!m_beginFrameCallback
                || m_beginFrameCallback(std::chrono::duration<double, std::milli>(
                                                m_scheduler.sampleTime().time_since_epoch())
                                                .count())
                || m_forceFrame || m_repaintAfterRejection);
    if (frame && !drawn) {
        m_fastReplyFrameDue = {};
        m_adaptiveReplyFrameDue = {};
        m_repaintAfterRejection = false;
        m_scheduler.skipped(frame);
    } else if (frame) {
        const auto started = m_now();
        const bool repairing = m_repaintAfterRejection;
        const RenderResult result = renderFrame(frame, false, compositorChange, started);
        if (result == RenderResult::Submitted)
            finishSubmittedFrame(frame, compositorChange, started);
        else if (result == RenderResult::Failed)
            finishFailedFrame(frame, repairing);
    }
    armWakeup();
}

DrmOutput::RenderResult DrmOutput::renderFrame(uint64_t frame, bool modeset, bool compositorChange,
                                               render::OutputScheduler::Time started)
{
    bool prepared = false;
    if (m_repaintAfterRejection)
        return renderAttempt(frame, modeset, false, prepared, true, compositorChange, started);
    const RenderResult first =
            renderAttempt(frame, modeset, m_directScanoutEnabled, prepared, false, compositorChange,
                          started);
    if (first != RenderResult::Failed)
        return first;
    if (!m_directScanoutEnabled || !m_enabled)
        return RenderResult::Failed;

    // A configuration that passed TEST_ONLY can still fail the real commit; the
    // frame is then composited.
    CF_WARNING(cfDrm) << "Hardware plane commit failed; compositing this frame instead";
    return renderAttempt(frame, modeset, false, prepared, true, compositorChange, started);
}

DrmOutput::RenderResult DrmOutput::renderAttempt(uint64_t frame, bool modeset, bool allowPromotion,
                                                 bool &prepared, bool retry, bool compositorChange,
                                                 render::OutputScheduler::Time started)
{
    if (!m_enabled || m_blanked || !m_renderer->beginFrame(m_target.get()))
        return RenderResult::Failed;

    const bool repairing = m_repaintAfterRejection;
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

    const double frameTimeMs = std::chrono::duration<double, std::milli>(
                                       m_scheduler.sampleTime().time_since_epoch())
                                       .count();
    m_renderer->presentationSubmission = &presentation;
    m_renderer->frameTime = frameTimeMs;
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
        content.node = nullptr;
    }

    std::unique_ptr<CompositedBuffer> compositedBuffer;
    render::GpuTimer::Mark drawnMark;
    render::SyncFence drawnFence;
    render::SyncFence swapFence;
    if (direct) {
        m_renderer->cancelFrame();
        clearPromotions();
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
        else if (modeset)
            drawnFence = m_renderer->createReleaseFence();
        const bool useProvider = !modeset && static_cast<bool>(m_swapFenceProvider);
        const bool ended = m_enabled
                && m_renderer->endFrame((!modeset && !useProvider) ? &swapFence : nullptr);
        clearPromotions();
        if (!ended)
            return RenderResult::Failed;
        if (useProvider)
            swapFence = m_swapFenceProvider();
        if (blended)
            m_untintedRepaints = 0;
        else if (m_untintedRepaints > 0)
            --m_untintedRepaints;

        if (!modeset && core::mainLoop() && swapFence.isValid() && !swapFence.isSignaled()) {
            AcquiringFrame acquiring;
            acquiring.frame = frame;
            acquiring.started = started;
            acquiring.compositorChange = compositorChange;
            acquiring.repairing = repairing;
            acquiring.allowPromotionFallback =
                    allowPromotion && !retry && !repairing && planes.size() > 1;
            acquiring.frameTimeMs = frameTimeMs;
            acquiring.presentation = std::move(presentation);
            acquiring.planes = std::move(planes);
            acquiring.drawnMark = std::move(drawnMark);
            acquiring.drawnFence = std::move(drawnFence);
            acquiring.swapFence = std::move(swapFence);
            const int fenceFd = acquiring.swapFence.get();
            acquiring.fenceWatch = core::mainLoop()->watch(
                    fenceFd, EPOLLIN, [output = weakPtr()](uint32_t events) {
                        if (output)
                            output->onAcquireFenceReady(events);
                    });
            if (acquiring.fenceWatch != 0) {
                m_acquiringFrame = std::move(acquiring);
                m_acquireTimeout.start();
                return RenderResult::PendingAcquire;
            }
            presentation = std::move(acquiring.presentation);
            planes = std::move(acquiring.planes);
            drawnMark = std::move(acquiring.drawnMark);
            drawnFence = std::move(acquiring.drawnFence);
            swapFence = std::move(acquiring.swapFence);
        }

        if (!drawnMark.isValid() && !drawnFence.isValid() && swapFence.isValid())
            drawnFence = std::move(swapFence);

        compositedBuffer = m_acquireBuffer();
        if (!compositedBuffer) {
            CF_WARNING(cfDrm) << "Failed to obtain a framebuffer for the composited frame";
            return RenderResult::Failed;
        }
    }

    return commitComposited(frame, modeset, repairing, frameTimeMs, std::move(presentation),
                            std::move(planes), std::move(compositedBuffer), std::move(drawnMark),
                            std::move(drawnFence))
            ? RenderResult::Submitted
            : RenderResult::Failed;
}

bool DrmOutput::commitComposited(uint64_t frame, bool modeset, bool repairing, double frameTimeMs,
                                 render::PresentationSubmission &&presentation,
                                 std::vector<PlaneContent> &&planes,
                                 std::unique_ptr<CompositedBuffer> compositedBuffer,
                                 render::GpuTimer::Mark &&drawnMark, render::SyncFence &&drawnFence)
{
    const bool direct = !compositedBuffer;
    if (compositedBuffer) {
        PlaneContent primary = compositedBuffer->primary;
        primary.planeId = planes.empty() ? m_config.planeId : planes.front().planeId;
        primary.displayRect = base::Rect(size());
        if (planes.empty())
            planes.push_back(std::move(primary));
        else
            planes.front() = std::move(primary);
    }

    const auto secureContent = [&] {
        return !m_secureContentCheck || m_secureContentCheck(frameTimeMs);
    };
    if (repairing && (!m_repaintAfterRejection || !canSubmitFrame()
                      || (m_secureScanout && !secureContent()))) {
        // The session or lock policy changed during backoff or painting. Only
        // a new policy/scene demand may submit now, not this forced redraw.
        m_repaintAfterRejection = false;
        if (!direct && m_target)
            m_target->invalidate();
        return false;
    }

    const bool queue = !modeset && m_bufferFrame != 0;
    if (!queue && !commit(planes, modeset, frame)) {
        if (!direct && m_target)
            m_target->invalidate();
        return false;
    }

    if (direct)
        ++m_directScanoutFrames;
    if (planes.size() > 1)
        ++m_overlayFrames;
    if (presentationSubmitted)
        presentationSubmitted(presentation);
    SubmittedFrame submitted;
    submitted.presentation = std::move(presentation);
    if (!queue)
        m_presentations.submitted(frame, submitted.presentation);
    submitted.planes = std::move(planes);
    submitted.composited = std::move(compositedBuffer);
    submitted.drawnMark = std::move(drawnMark);
    submitted.drawnFence = std::move(drawnFence);
    if (!queue)
        submitted.releaseFence = std::move(m_lastReleaseFence);
    submitted.secure = m_secureScanout && isSecureConfiguration(submitted.planes) && secureContent();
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
        m_queuedFrame = QueuedFrame {frame, std::move(submitted)};
    } else if (modeset) {
        // A blocking modeset has already taken effect, so the previous frame is
        // done being read the moment it returns.
        releaseScanoutBuffers();
        m_scanoutFrame = std::move(submitted);
        m_lastPresentedSecure = m_scanoutFrame.secure;
        m_bufferFrame = 0;
    } else {
        retire(m_pendingFrame, render::SyncFence());
        m_pendingFrame = std::move(submitted);
        m_bufferFrame = frame;
    }

    return true;
}

void DrmOutput::onAcquireFenceReady(uint32_t events)
{
    if (!m_acquiringFrame)
        return;
    m_acquireTimeout.stop();
    AcquiringFrame acquiring = std::move(*m_acquiringFrame);
    m_acquiringFrame.reset();
    if (acquiring.fenceWatch && core::mainLoop())
        core::mainLoop()->unwatch(std::exchange(acquiring.fenceWatch, 0));

    if (!(events & EPOLLIN)) {
        CF_WARNING(cfDrm) << "Swap fence error for frame" << acquiring.frame << "on"
                          << m_config.name;
        if (m_acquireBuffer)
            auto dropped = m_acquireBuffer();
        if (m_target)
            m_target->invalidate();
        finishFailedFrame(acquiring.frame, acquiring.repairing);
        armWakeup();
        return;
    }

    auto compositedBuffer = m_acquireBuffer ? m_acquireBuffer() : nullptr;
    if (!compositedBuffer) {
        CF_WARNING(cfDrm) << "Failed to obtain a framebuffer for the composited frame";
        finishFailedFrame(acquiring.frame, acquiring.repairing);
        armWakeup();
        return;
    }

    if (acquiring.withdrawn || !canSubmitFrame()) {
        if (m_target)
            m_target->invalidate();
        compositedBuffer.reset();
        std::erase(m_outstanding, acquiring.frame);
        if (acquiring.withdrawn)
            m_scheduler.skipped(acquiring.frame);
        else
            m_scheduler.failed(acquiring.frame);
        frameDiscarded(acquiring.frame);
        armWakeup();
        return;
    }

    if (!acquiring.drawnMark.isValid() && !acquiring.drawnFence.isValid()
        && acquiring.swapFence.isValid()) {
        acquiring.drawnFence = std::move(acquiring.swapFence);
    }

    if (commitComposited(acquiring.frame, false, acquiring.repairing, acquiring.frameTimeMs,
                         std::move(acquiring.presentation), std::move(acquiring.planes),
                         std::move(compositedBuffer), std::move(acquiring.drawnMark),
                         std::move(acquiring.drawnFence))) {
        finishSubmittedFrame(acquiring.frame, acquiring.compositorChange, acquiring.started);
        armWakeup();
        return;
    }

    if (acquiring.allowPromotionFallback && m_directScanoutEnabled && canSubmitFrame()) {
        CF_WARNING(cfDrm) << "Hardware plane commit failed; compositing this frame instead";
        bool prepared = true;
        const RenderResult fallback =
                renderAttempt(acquiring.frame, false, false, prepared, true,
                              acquiring.compositorChange, acquiring.started);
        if (fallback == RenderResult::Submitted)
            finishSubmittedFrame(acquiring.frame, acquiring.compositorChange, acquiring.started);
        else if (fallback == RenderResult::Failed)
            finishFailedFrame(acquiring.frame, acquiring.repairing);
        armWakeup();
        return;
    }

    finishFailedFrame(acquiring.frame, acquiring.repairing);
    armWakeup();
}

void DrmOutput::onAcquireTimeout()
{
    if (!m_acquiringFrame)
        return;
    AcquiringFrame acquiring = std::move(*m_acquiringFrame);
    m_acquiringFrame.reset();
    if (acquiring.fenceWatch && core::mainLoop())
        core::mainLoop()->unwatch(std::exchange(acquiring.fenceWatch, 0));
    CF_WARNING(cfDrm) << "Timed out waiting for GPU swap fence on" << m_config.name << "for frame"
                      << acquiring.frame;
    if (m_acquireBuffer)
        auto dropped = m_acquireBuffer();
    if (m_target)
        m_target->invalidate();
    finishFailedFrame(acquiring.frame, acquiring.repairing);
    armWakeup();
}

void DrmOutput::abandonAcquiringFrame(bool drainBuffer)
{
    m_acquireTimeout.stop();
    if (!m_acquiringFrame)
        return;
    AcquiringFrame acquiring = std::move(*m_acquiringFrame);
    m_acquiringFrame.reset();
    if (acquiring.fenceWatch && core::mainLoop())
        core::mainLoop()->unwatch(std::exchange(acquiring.fenceWatch, 0));
    const bool signaled = acquiring.swapFence.wait(kAcquireDrainTimeoutMs);
    if (drainBuffer && signaled && m_acquireBuffer)
        auto dropped = m_acquireBuffer();
    if (m_target)
        m_target->invalidate();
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
    if (!m_events.erase(frame))
        return; // One unique kernel event per token.
    // virtio-gpu stamps every flip with sequence 0 under a made-up refresh, so
    // such an output is paced at 60 Hz.
    if (!m_unsynced && sequence == 0 && m_lastSequence == 0 && m_completions > 0
        && !m_device->flipTimesMarkRefresh()) {
        m_unsynced = true;
        m_scheduler.setPeriod(framePeriod(pacingRate()));
        CF_INFO(cfDrm) << m_config.name << "has no vblank; pacing at" << pacingRate()
                       << "Hz instead of the mode's" << refreshRate();
    }
    // std::steady_clock is CLOCK_MONOTONIC on Linux, the clock a monotonic
    // DRM device stamps its events with.
    std::optional<render::OutputScheduler::Time> presented;
    if (m_monotonicClock && microseconds < 1000000) {
        presented = render::OutputScheduler::Time(std::chrono::seconds(seconds)
                                                  + std::chrono::microseconds(microseconds));
    }
    m_feedbackUntil = {};
    if (m_replyBy != render::OutputScheduler::Time {}) {
        m_replyBy = {};
        m_promptReply = false;
        m_consecutiveFastReplies = 0;
    }
    if (frame == m_bufferFrame && m_pendingFrame.composited && !m_queuedFrame
        && presented && !m_unsynced && !m_forceFrame && !m_secureScanout
        && !m_repaintAfterRejection && m_scheduler.drawBudget() >= m_scheduler.period() * 2 / 3
        && (m_scheduler.deadline() || m_scheduler.state() == render::OutputScheduler::State::FlipPending)) {
        const auto now = m_now();
        const auto period = m_scheduler.period();
        const auto observeUntil = *presented + period / 2;
        if (*presented <= now && now < observeUntil) {
            if (auto source = m_pendingFrame.presentation.singleFeedbackSource()) {
                m_feedbackSource = source;
                m_feedbackPresented = *presented;
                // A reply can be measured even when this frame has no slack to
                // wait for it. Keep measurement independent of the draw timer.
                const auto replyWait = std::min(render::OutputScheduler::Duration(kFastReplyWait),
                                                period / 12);
                if (*presented > m_fastReplyBy + 2 * period)
                    m_consecutiveFastReplies = 0;
                const bool recentlyFast = m_consecutiveFastReplies == kFastRepliesToWait;
                m_replyBy = observeUntil;
                m_fastReplyBy = *presented + replyWait - kFastReplySlack;
                // A high peak can be a CPU scheduling stall. Wait for new content
                // only while recent submissions leave most of the period free.
                if (m_promptReply && m_averageSubmitTime < period / 4) {
                    m_feedbackUntil = *presented + period / 3;
                } else if (recentlyFast && now >= m_fastReplyRetry
                           && now < *presented + replyWait
                           && m_averageSubmitTime < period * 2 / 3
                           && period <= std::chrono::milliseconds(5)) {
                    // A short, demonstrated turnaround can be absorbed with
                    // substantially less delay than the normal reply window.
                    m_feedbackUntil = *presented + replyWait;
                    m_fastReplyFrameDue = *presented + period;
                } else if (m_promptReply && now >= m_adaptiveReplyRetry
                           && period <= std::chrono::milliseconds(5)
                           && m_replyEstimate > render::OutputScheduler::Duration::zero()
                           && m_averageWakeupLag < kMaxHealthyWakeupLag) {
                    // Under steady high-refresh GPU load, wait for the client's
                    // measured reply turnaround only while average submit time
                    // leaves margin before the next refresh latch.
                    const auto adaptiveWait =
                            std::min(period / 3, m_replyEstimate + kAdaptiveReplyHeadroom);
                    const auto commitMargin = std::max(
                            period / 8,
                            render::OutputScheduler::Duration(std::chrono::microseconds(500)));
                    if (now < *presented + adaptiveWait
                        && m_averageSubmitTime + adaptiveWait + commitMargin < period) {
                        m_feedbackUntil = *presented + adaptiveWait;
                        m_adaptiveReplyFrameDue = *presented + period;
                    }
                }
            }
        }
    }
    m_presentations.complete(frame, seconds, microseconds, sequence, m_monotonicClock,
                             pacingRate(), presentationOutput);
    const uint32_t timeMs = seconds * 1000u + microseconds / 1000u;
    ++m_completions;
    m_lastSequence = sequence;
    m_lastTimeMs = timeMs;
    finishFlip(frame, timeMs, presented);
}

void DrmOutput::finishFlip(uint64_t frame, uint32_t timeMs,
                           std::optional<render::OutputScheduler::Time> presented)
{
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
        m_lastPresentedSecure = m_scanoutFrame.secure;
        m_pendingFrame = SubmittedFrame();
        m_bufferFrame = 0;
        // Before anyone hears of this completion: the next frame is already
        // drawn, and every microsecond it waits here is latency.
        commitQueued();
    }
    // A device without vblank stamps when the host finished, which is no
    // refresh to lay the slots on.
    if (m_scheduler.complete(frame, m_unsynced ? std::nullopt : presented)) {
        std::erase(m_outstanding, frame);
        imagePresented(frame,
                              presented ? uint64_t(std::chrono::nanoseconds(
                                                           presented->time_since_epoch())
                                                           .count())
                                        : 0);
        framePresented(timeMs, frame);
    }
    armWakeup();
}

void DrmOutput::onFlipTimeout()
{
    if (m_events.empty())
        return;
    const auto oldest = m_events.begin();
    const uint64_t frame = oldest->first;
    CF_WARNING(cfDrm) << "No page flip event on" << m_config.name << "for frame" << frame
                      << "within"
                      << std::chrono::duration_cast<std::chrono::milliseconds>(m_flipTimeout.interval())
                                .count()
                     << "ms; no longer waiting for it";
    retireEvent(std::move(oldest->second));
    m_events.erase(oldest);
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
    add("period-ns");
    add(std::chrono::duration_cast<std::chrono::nanoseconds>(m_scheduler.period()).count());
    for (const auto &[label, value] : {std::pair<const char *, uint64_t> {"renders", m_frameCount},
                                       {"KMS-commits", m_commits},
                                       {"normal-commits", m_flipCommits},
                                       {"unique-completions", m_completions},
                                       {"missed-slots", s.missed},
                                       {"late-demand", s.lateDemand},
                                       {"requests", s.requests},
                                       {"coalesced", s.coalesced},
                                       {"failures", s.failures},
                                       {"stale-completions", s.staleCompletions},
                                       {"skipped", s.skips},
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
        token = event.get();
        m_events.emplace(frame, std::move(event));
    }

    render::SyncFence releaseFence;
    const bool ok = m_scanout->commit(planes, modeset, token, m_modeBlobId,
                                      modeset ? nullptr : &releaseFence, m_secureScanout);
    if (!ok) {
        if (frame)
            m_events.erase(frame);
        CF_WARNING(cfDrm).printf("Atomic commit failed (%s): %s", modeset ? "modeset" : "flip",
                                 strerror(errno));
        return false;
    }

    if (frame && m_cursor)
        m_cursor->setFlipPending(true);
    if (frame && !m_flipTimeout.isActive())
        m_flipTimeout.start();
    if (modeset)
        m_presentations.discontinuity();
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
