// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_backend.h"
#include "render/frame_rate_cap.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <drm_fourcc.h>
#include <filesystem>
#include <gbm.h>
#include <map>
#include <set>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <utility>
#include <vector>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "base/auto_reset.h"
#include "base/event_loop.h"
#include "base/file.h"
#include "base/strings.h"

#include "backend/drm/amdgpu_boost.h"
#include "backend/drm/drm_configuration_planner.h"
#include "backend/drm/drm_device.h"
#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/drm_hotplug_monitor.h"
#include "backend/drm/drm_output.h"
#include "backend/drm/drm_plane.h"
#include "backend/drm/drm_properties.h"
#include "backend/drm/drm_selection.h"
#include "backend/session/session.h"
#include "core/logging.h"
#include "core/main_loop.h"
#include "render/egl_renderer.h"

namespace cutefish::backend {

namespace {

constexpr uint32_t kScanoutFormat = DRM_FORMAT_XRGB8888;

std::string readDriverName(int fd)
{
    drmVersion *version = drmGetVersion(fd);
    if (!version)
        return {};
    std::string name = base::strings::sanitizedUtf8(
            std::string_view(version->name, size_t(std::max(version->name_len, 0))));
    drmFreeVersion(version);
    return name;
}

std::string fileName(const std::string &path)
{
    return std::filesystem::path(path).filename().string();
}

std::string stableVrrDeviceKey(int fd)
{
    // Resolve the actual opened DRM character device, not a cardN spelling
    // which can change on hotplug or refer to a different GPU after reprobe.
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISCHR(info.st_mode))
        return {};
    const auto dev = std::to_string(major(info.st_rdev)) + ':'
            + std::to_string(minor(info.st_rdev));
    std::error_code error;
    const auto key = std::filesystem::canonical("/sys/dev/char/" + dev + "/device", error);
    // An unstable identity must not silently lose a previously latched
    // route fault. Without an identifiable physical device keep the normal
    // renderer available, but do not admit experimental VRR.
    return error || key.empty() ? std::string() : key.string();
}

bool isBootVga(const std::string &path)
{
    const auto contents = base::file::read("/sys/class/drm/" + fileName(path) + "/device/boot_vga");
    return contents && base::strings::trimmed(*contents) == "1";
}

bool drivesDisplays(int fd)
{
    drmModeRes *resources = drmModeGetResources(fd);
    const bool crtcs = resources && resources->count_crtcs > 0;
    drmModeFreeResources(resources);
    return crtcs;
}

void destroyOutputs(std::vector<std::unique_ptr<DrmOutput>> &outputs)
{
    // An output's release/destroy observer may inspect the backend. Publish
    // the empty list before invoking any of those observers.
    std::exchange(outputs, {}).clear();
}

} // namespace

DrmBackend::DrmBackend(Session *session)
    : m_session(session)
    , m_format(kScanoutFormat)
{
    m_sessionActive = m_session->activeChanged.connect(
            [this](bool active) { onSessionActiveChanged(active); });
}

void DrmBackend::invalidateOutputs()
{
    ++m_topologyEpoch;
    outputsInvalidated();
}

void DrmBackend::invalidateOutputsLater(std::function<bool()> stillValid)
{
    core::mainLoop()->post([this, alive = std::weak_ptr<bool>(m_alive), valid = std::move(stillValid)] {
        if (alive.expired() || (valid && !valid()))
            return;
        // The guard can query the seat and dispatch observers.
        if (!alive.expired())
            invalidateOutputs();
    });
}

void DrmBackend::stopWatching()
{
    if (m_watch)
        core::mainLoop()->unwatch(std::exchange(m_watch, 0));
}

DrmBackend::~DrmBackend()
{
    // No new topology entry points or asynchronous invalidations may run
    // while native ownership is being retired here.
    m_topologyChanging = true;
    m_alive.reset();
    m_sessionActive.reset();
    m_forwardInvalidation.reset();
    m_hotplugSubscriptions.clear();
    m_hotplugMonitor.reset();
    stopWatching();
    for (const auto &device : m_devices)
        device->stopWatching();
    // Publish empty device lists too: a secondary's owner-release callback
    // must not observe a vector whose elements are being destroyed.
    std::exchange(m_devices, {}).clear();
    std::exchange(m_retiredDevices, {}).clear();
    bool unconfirmed = false;
    const auto retire = [&](const auto &outputs, bool connectorExists) {
        for (const auto &output : outputs) {
            output->retireForReprobe(connectorExists);
            unconfirmed |= output->hasUnconfirmedNativeScanout();
        }
    };
    retire(m_outputs, true);
    retire(m_retiringOutputs, false);
    if (unconfirmed)
        revokeNativeDevice();

    destroyOutputs(m_outputs);
    destroyOutputs(m_retiringOutputs);
    m_renderer.reset();
    closeDevice();
}

void DrmBackend::closeDevice()
{
    m_boostSleepChanged.reset();
    m_boost.reset();
    stopWatching();

    if (m_gbm) {
        gbm_device_destroy(m_gbm);
        m_gbm = nullptr;
    }
    if (m_device)
        m_device->invalidate();
    m_fd = -1;
    const int id = std::exchange(m_deviceId, -1);
    if (id >= 0)
        m_session->closeDevice(id);
}

bool DrmBackend::open(const std::string &devicePath)
{
    m_autoDevices = devicePath.empty();
    std::vector<std::string> candidates;
    if (!devicePath.empty()) {
        candidates.push_back(devicePath);
    } else {
        drmDevicePtr devices[16] = {};
        const int count = drmGetDevices2(0, devices, 16);
        if (count < 0) {
            CF_CRITICAL(cfDrm) << "drmGetDevices2 failed";
            return false;
        }
        for (int i = 0; i < count; ++i) {
            if (devices[i]->available_nodes & (1 << DRM_NODE_PRIMARY))
                candidates.push_back(devices[i]->nodes[DRM_NODE_PRIMARY]);
        }
        drmFreeDevices(devices, count);
    }

    if (candidates.empty()) {
        CF_CRITICAL(cfDrm) << "No DRM devices found";
        return false;
    }

    struct Opened {
        int fd;
        int deviceId;
        bool drivesDisplays;
    };
    std::map<std::string, Opened> opened;
    std::vector<DrmDeviceCandidate> displays, others;
    for (const std::string &path : candidates) {
        int deviceId = -1;
        const int fd = m_session->openDevice(path, &deviceId);
        if (fd < 0)
            continue;
        if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0
            || drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
            m_session->closeDevice(deviceId);
            continue;
        }
        const Opened device {fd, deviceId, drivesDisplays(fd)};
        opened.insert_or_assign(path, device);
        (device.drivesDisplays ? displays : others)
                .push_back({path, readDriverName(fd), isBootVga(path)});
    }
    const std::vector<std::string> preferred =
            orderDisplayDevices(displays.empty() ? others : displays);
    for (const auto &[path, device] : opened) {
        if (preferred.empty() || path != preferred.front())
            m_session->closeDevice(device.deviceId);
    }
    if (!preferred.empty()) {
        const Opened &device = opened.at(preferred.front());
        uint64_t monotonic = 0;
        m_monotonicPresentationClock =
                drmGetCap(device.fd, DRM_CAP_TIMESTAMP_MONOTONIC, &monotonic) == 0
                && monotonic == 1;
        m_fd = device.fd;
        m_deviceId = device.deviceId;
        m_devicePath = preferred.front();
    }

    if (m_fd < 0) {
        CF_CRITICAL(cfDrm) << "Failed to open a usable DRM device";
        return false;
    }

    m_vrrFaultDeviceKey = stableVrrDeviceKey(m_fd);

    m_driverName = readDriverName(m_fd);
    CF_INFO(cfDrm) << "DRM device:" << m_devicePath;
    CF_INFO(cfDrm) << "DRM driver:" << m_driverName;

    if (drmSetClientCap(m_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0) {
        CF_CRITICAL(cfDrm) << "The driver does not support universal planes";
        closeDevice();
        return false;
    }
    if (drmSetClientCap(m_fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
        CF_CRITICAL(cfDrm) << "The driver does not support atomic modesetting";
        closeDevice();
        return false;
    }
    CF_INFO(cfDrm) << "Atomic modesetting: yes";

    if (!m_renderBackend) {
        m_gbm = gbm_create_device(m_fd);
        if (!m_gbm) {
            CF_CRITICAL(cfDrm) << "Failed to create a GBM device";
            closeDevice();
            return false;
        }
    }

    m_device = std::make_unique<DrmDevice>(m_fd, m_gbm);
    if (!m_renderBackend && m_driverName == "amdgpu") {
        m_boost = AmdgpuBoost::create(m_fd);
        if (m_boost)
            m_boostSleepChanged = m_boost->sleepReleaseChanged.connect([this] {
                sleepPreparationChanged();
            });
    }

    m_watch = core::mainLoop()->watch(m_fd, EPOLLIN, [this](uint32_t) { onDrmEvent(); });

    m_hotplugMonitor = std::make_unique<DrmHotplugMonitor>();
    m_hotplugMonitor->isContentProtectionProperty = [this](const std::string &devnode, uint32_t id) {
        // A fresh primary-node open can become DRM master during a VT switch,
        // so only the session's fd is queried.
        const DrmBackend *backend = m_renderBackend ? m_renderBackend : this;
        int propertyFd = devnode == backend->devicePath() ? backend->fd() : -1;
        for (const auto &device : backend->m_devices) {
            if (devnode == device->devicePath()) {
                propertyFd = device->fd();
                break;
            }
        }
        if (propertyFd < 0)
            return false;
        drmModePropertyPtr property = drmModeGetProperty(propertyFd, id);
        const bool contentProtection = property && std::strcmp(property->name, "Content Protection") == 0;
        if (property)
            drmModeFreeProperty(property);
        return contentProtection;
    };
    if (m_hotplugMonitor->start()) {
        m_hotplugSubscriptions.push_back(
                m_hotplugMonitor->snapshotsInvalidated.connect([this] { invalidateOutputs(); }));
        m_hotplugSubscriptions.push_back(
                m_hotplugMonitor->reprobeRequested.connect([this] { invalidateOutputs(); }));
    }

    return true;
}

std::string DrmBackend::deviceKey() const
{
    std::error_code error;
    const auto key = std::filesystem::canonical(
            "/sys/class/drm/" + fileName(m_devicePath) + "/device", error);
    return error || key.empty() ? m_devicePath : key.string();
}

DrmDeviceApi *DrmBackend::device() const
{
    return m_device.get();
}

namespace {

// IN_FORMATS is the only place a plane publishes its modifiers; without it
// every modifier is implicit.
void readPlaneFormats(int fd, drmModePlane *plane, const DrmPropertyMap &properties,
                      DrmPlane *target)
{
    for (uint32_t i = 0; i < plane->count_formats; ++i)
        target->formats.emplace(plane->formats[i], std::vector<uint64_t> {});

    const auto inFormats = properties.find("IN_FORMATS");
    if (!inFormats || !inFormats->value)
        return;

    drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(fd, inFormats->value);
    if (!blob)
        return;

    const auto *header = static_cast<const drm_format_modifier_blob *>(blob->data);
    if (blob->length >= sizeof(drm_format_modifier_blob)) {
        const auto *base = static_cast<const uint8_t *>(blob->data);
        const auto *formats = reinterpret_cast<const uint32_t *>(base + header->formats_offset);
        const auto *modifiers =
                reinterpret_cast<const drm_format_modifier *>(base + header->modifiers_offset);

        for (uint32_t m = 0; m < header->count_modifiers; ++m) {
            for (uint32_t bit = 0; bit < 64; ++bit) {
                if (!(modifiers[m].formats & (uint64_t {1} << bit)))
                    continue;
                const uint32_t index = modifiers[m].offset + bit;
                if (index >= header->count_formats)
                    continue;
                target->formats[formats[index]].push_back(modifiers[m].modifier);
            }
        }
    }
    drmModeFreePropertyBlob(blob);
}

// Every usable plane on the device, in ascending id: the plane assignment pass
// relies on that order to keep the requested z order.
std::vector<DrmPlane> enumeratePlanes(int fd)
{
    std::vector<DrmPlane> planes;
    drmModePlaneRes *resources = drmModeGetPlaneResources(fd);
    if (!resources)
        return planes;

    for (uint32_t i = 0; i < resources->count_planes; ++i) {
        drmModePlane *plane = drmModeGetPlane(fd, resources->planes[i]);
        if (!plane)
            continue;

        DrmPropertyMap properties =
                DrmPropertyMap::fromObject(fd, plane->plane_id, DRM_MODE_OBJECT_PLANE);
        if (properties.missing(DrmPlane::requiredProperties()).empty()) {
            DrmPlane entry;
            entry.id = plane->plane_id;
            entry.type = static_cast<uint32_t>(properties.value("type"));
            entry.possibleCrtcs = plane->possible_crtcs;
            entry.properties = properties;
            readPlaneFormats(fd, plane, properties, &entry);
            planes.push_back(std::move(entry));
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(resources);

    std::sort(planes.begin(), planes.end(), [](const DrmPlane &a, const DrmPlane &b) {
        return a.id < b.id;
    });
    return planes;
}

} // namespace

bool DrmBackend::topologyBusy() const
{
    const auto busy = [](const auto &outputs) {
        return std::any_of(outputs.begin(), outputs.end(), [](const auto &output) {
            return output->nativeFrameTransactionActive();
        });
    };
    return m_topologyChanging || m_drmEventDispatchDepth
            || busy(m_outputs) || busy(m_retiringOutputs)
            || std::any_of(m_devices.begin(), m_devices.end(), [](const auto &device) {
                   return device->topologyBusy();
               });
}

bool DrmBackend::createOutputs()
{
    if (topologyBusy())
        return false;
    base::AutoReset guard(m_topologyChanging, true);
    return createOutputsImpl();
}

bool DrmBackend::createOutputsImpl()
{
    // A reprobe moves the old owners to m_retiringOutputs *before*
    // proposing replacement objects. An allocation retry may replace only
    // unowned outputs and must not clear a failed-Off native owner.
    if (std::any_of(m_outputs.begin(), m_outputs.end(), [](const auto &output) {
            return output->nativeFrameTransactionActive() || output->hasUnconfirmedNativeScanout();
        }))
        return false;
    drmModeRes *resources = drmModeGetResources(m_fd);
    if (!resources) {
        CF_CRITICAL(cfDrm) << "Failed to read DRM resources";
        return false;
    }

    std::vector<drmModeConnector *> connectors;
    for (int i = 0; i < resources->count_connectors; ++i) {
        drmModeConnector *connector = drmModeGetConnector(m_fd, resources->connectors[i]);
        if (!connector)
            continue;
        connectors.push_back(connector);
    }

    struct ConnectedConnector {
        drmModeConnector *connector = nullptr;
        std::string name;
        std::string portPath;
        bool stableVrrFaultRoute = false;
        DrmPropertyMap properties;
        drmModeModeInfo mode = {};
        std::vector<drmModeModeInfo> modes;
        uint32_t possibleCrtcs = 0;
        uint32_t currentCrtc = 0;
    };

    std::vector<ConnectedConnector> connected;
    for (drmModeConnector *connector : connectors) {
        ConnectorInfo info {connector->connector_id, connector->connector_type,
                            connector->connector_type_id, connector->connection,
                            connector->count_modes};
        if (info.connection == DRM_MODE_CONNECTED)
            info.nonDesktop = DrmPropertyMap::fromObject(m_fd, connector->connector_id,
                                                         DRM_MODE_OBJECT_CONNECTOR)
                                      .value("non-desktop");
        if (!isDesktopOutput(info))
            continue;
        auto modes = distinctModes(connector->modes, connector->count_modes);
        const auto mode = selectMode(modes.data(), int(modes.size()));
        if (!mode)
            continue;
        ConnectedConnector entry;
        entry.connector = connector;
        entry.name = connectorName(connector->connector_type, connector->connector_type_id);
        entry.properties = DrmPropertyMap::fromObject(m_fd, connector->connector_id,
                                                       DRM_MODE_OBJECT_CONNECTOR);
        entry.portPath = entry.name;
        entry.stableVrrFaultRoute = !m_vrrFaultDeviceKey.empty() && !entry.portPath.empty();
        if (const auto pathBlob = entry.properties.value("PATH")) {
            // An MST connector's generated name can change with peer
            // topology. Only a resolved base port + native path identifies
            // the same connector route on future probes.
            entry.stableVrrFaultRoute = false;
            if (auto *blob = drmModeGetPropertyBlob(m_fd, pathBlob)) {
                std::string path;
                if (blob->data && blob->length)
                    path.assign(static_cast<const char *>(blob->data), blob->length);
                path = base::strings::latin1ToUtf8(path.substr(0, path.find('\0')));
                drmModeFreePropertyBlob(blob);
                const size_t separator = path.find('-', 4);
                if (path.starts_with("mst:") && separator != std::string::npos && separator > 4) {
                    const uint32_t baseId = base::strings::toNumber<uint32_t>(
                            path.substr(4, separator - 4)).value_or(0);
                    const auto suffix = path.substr(separator + 1);
                    const bool validSuffix = !suffix.empty() && suffix.front() != '-'
                            && suffix.back() != '-' && suffix.find("--") == std::string::npos
                            && std::all_of(suffix.begin(), suffix.end(), [](char c) {
                                return (c >= '0' && c <= '9') || c == '-';
                            });
                    for (const auto *base : connectors) {
                        if (baseId && base->connector_id == baseId) {
                            entry.portPath = connectorName(base->connector_type, base->connector_type_id)
                                    + path.substr(separator);
                            entry.stableVrrFaultRoute = !m_vrrFaultDeviceKey.empty() && validSuffix;
                            break;
                        }
                    }
                }
            }
        }
        entry.mode = *mode;
        entry.modes = std::move(modes);
        for (int i = 0; i < connector->count_encoders; ++i) {
            drmModeEncoder *encoder = drmModeGetEncoder(m_fd, connector->encoders[i]);
            if (!encoder)
                continue;
            entry.possibleCrtcs |= encoder->possible_crtcs;
            if (encoder->encoder_id == connector->encoder_id)
                entry.currentCrtc = encoder->crtc_id;
            drmModeFreeEncoder(encoder);
        }
        connected.push_back(std::move(entry));
    }

    // Two connector objects claiming one persistent path are ambiguous, not
    // two independently identified VRR experiments. Inhibit both before
    // constructing any output; ordinary fixed scanout remains unchanged.
    std::map<std::string, size_t> portCounts;
    for (const auto &connector : connected)
        ++portCounts[connector.portPath];
    for (auto &connector : connected)
        connector.stableVrrFaultRoute &= portCounts[connector.portPath] == 1;

    bool ok = false;
    if (connected.empty()) {
        ok = true;
    } else {
        std::vector<DrmPlane> planes = enumeratePlanes(m_fd);
        bool hasPrimary = false;
        bool allPrimarySupportXrgb = true;
        bool allPrimarySupportArgb = true;
        for (const DrmPlane &plane : planes) {
            if (plane.type != DRM_PLANE_TYPE_PRIMARY)
                continue;
            hasPrimary = true;
            if (!plane.formats.contains(DRM_FORMAT_XRGB8888))
                allPrimarySupportXrgb = false;
            if (!plane.formats.contains(DRM_FORMAT_ARGB8888))
                allPrimarySupportArgb = false;
        }
        if (hasPrimary && !allPrimarySupportXrgb && allPrimarySupportArgb && m_format == DRM_FORMAT_XRGB8888) {
            m_format = DRM_FORMAT_ARGB8888;
            CF_INFO(cfDrm) << "Primary plane lacks XRGB8888; using ARGB8888 for scanout";
        }
        std::vector<DrmCrtcCandidate> crtcCandidates;
        for (int i = 0; i < resources->count_crtcs; ++i)
            crtcCandidates.push_back({resources->crtcs[i], i, {}});
        for (const DrmPlane &plane : planes) {
            if (plane.type != DRM_PLANE_TYPE_PRIMARY)
                continue;
            for (DrmCrtcCandidate &crtc : crtcCandidates) {
                if (plane.canUseForCrtc(crtc.index))
                    crtc.primaryPlanes.push_back(plane.id);
            }
        }
        std::vector<DrmRouteCandidate> routeCandidates;
        for (const ConnectedConnector &connector : connected)
            routeCandidates.push_back({connector.connector->connector_id, connector.possibleCrtcs,
                                    connector.currentCrtc});
        const auto assignments = DrmConfigurationPlanner::assign(routeCandidates, crtcCandidates,
                                                                 m_routeAlternative);
        if (!assignments) {
            CF_CRITICAL(cfDrm) << "No device-wide CRTC and primary-plane assignment";
        } else {
            destroyOutputs(m_outputs);
            std::set<uint32_t> claimedPlanes;
            for (size_t index = 0; index < connected.size(); ++index) {
                const ConnectedConnector &connector = connected[index];
                const DrmRouteAssignment &assignment = assignments->at(index);
                DrmOutput::Config config;
                config.connectorId = connector.connector->connector_id;
                config.crtcId = assignment.crtcId;
                config.planeId = assignment.primaryPlaneId;
                config.mode = connector.mode;
                config.modes = connector.modes;
                config.name = connector.name;
                config.physicalSizeMm = base::Size(int(connector.connector->mmWidth),
                                                   int(connector.connector->mmHeight));
                config.subpixel = connector.connector->subpixel;
                config.connectorProperties = connector.properties;
                const auto edidBlob = config.connectorProperties.value("EDID");
                if (edidBlob) {
                    if (auto *blob = drmModeGetPropertyBlob(m_fd, edidBlob)) {
                        config.edid =
                                std::string(static_cast<const char *>(blob->data), blob->length);
                        drmModeFreePropertyBlob(blob);
                    }
                }
                config.portPath = connector.portPath;
                config.stableVrrFaultRoute = connector.stableVrrFaultRoute;
                config.crtcProperties =
                        DrmPropertyMap::fromObject(m_fd, assignment.crtcId, DRM_MODE_OBJECT_CRTC);
                config.crtcIndex = assignment.crtcIndex;
                for (const DrmPlane &plane : planes) {
                    if (plane.id == assignment.primaryPlaneId) {
                        config.planeProperties = plane.properties;
                        config.planes.push_back(plane);
                        claimedPlanes.insert(plane.id);
                    }
                }
                for (const DrmPlane &plane : planes) {
                    if (plane.type == DRM_PLANE_TYPE_PRIMARY || claimedPlanes.contains(plane.id)
                        || !plane.canUseForCrtc(assignment.crtcIndex)) {
                        continue;
                    }
                    config.planes.push_back(plane);
                    claimedPlanes.insert(plane.id);
                }

                std::vector<std::string> missing;
                for (const auto &names :
                     {config.connectorProperties.missing(DrmOutput::requiredConnectorProperties()),
                      config.crtcProperties.missing(DrmOutput::requiredCrtcProperties()),
                      config.planeProperties.missing(DrmOutput::requiredPlaneProperties())}) {
                    missing.insert(missing.end(), names.begin(), names.end());
                }

                if (refreshRate(connector.mode) <= 0.0) {
                    CF_CRITICAL(cfDrm) << "Selected mode has invalid refresh timing";
                } else if (!missing.empty()) {
                    CF_CRITICAL(cfDrm) << "Missing atomic properties:"
                                       << base::strings::join(missing, ", ");
                } else {
                    CF_INFO(cfDrm) << "Connector:" << connector.name;
                    CF_INFO(cfDrm).printf("Mode: %dx%d@%.0f", connector.mode.hdisplay,
                                          connector.mode.vdisplay, refreshRate(connector.mode));
                    auto output = std::make_unique<DrmOutput>(this, std::move(config));
                    output->setFrameRateCap(m_frameRateCap, m_interactiveFrameRateCap);
                    bindVrrFaultRoute(*output);
                    const DrmBackend *rendering = m_renderBackend ? m_renderBackend : this;
                    if (AmdgpuBoost *boost = rendering->m_boost.get())
                        output->compositorFrameDrawn = [boost] { boost->compositorFrame(); };
                    m_outputs.push_back(std::move(output));
                }
            }
            ok = m_outputs.size() == connected.size();
            if (!ok)
                destroyOutputs(m_outputs);
        }
    }

    for (drmModeConnector *connector : connectors)
        drmModeFreeConnector(connector);
    drmModeFreeResources(resources);
    return ok;
}

void DrmBackend::retainFlipEvent(std::unique_ptr<DrmOutput::FlipEvent> event)
{
    m_retiredEvents.push_back(std::move(event));
}

bool DrmBackend::canReprobe() const
{
    // The session callback itself can run observers. Check the busy state
    // after it so a newly entered native transaction also defers mutation.
    return m_session && m_session->isActive() && !topologyBusy();
}

bool DrmBackend::reprobe()
{
    // The topology coordinator retries a failed probe. Do not move output
    // owners or revoke an fd in an accepted-image installation stack or
    // while drmHandleEvent still has raw cookie pointers in its batch.
    if (topologyBusy())
        return false;
    base::AutoReset guard(m_topologyChanging, true);
    if (!m_session->isActive())
        return false;
    m_routeAlternative = 0;
    m_linearAttempt = false;
    if (!m_renderBackend && !refreshDevicesImpl())
        return false;
    for (const auto &device : m_devices)
        if (!device->reprobe())
            return false;
    if (!m_session->isActive())
        return false;
    auto *resources = drmModeGetResources(m_fd);
    if (!resources)
        return false;
    std::set<uint32_t> connectors;
    for (int i = 0; i < resources->count_connectors; ++i)
        connectors.insert(resources->connectors[i]);
    drmModeFreeResources(resources);
    for (auto &output : m_outputs)
        m_retiringOutputs.push_back(std::move(output));
    m_outputs.clear();
    // Plan the replacements before touching old native owners. A surviving
    // unowned route may stay lit; an owned route must prove detachment before
    // its GBM/client leases leave the retirement list.
    const bool planned = createOutputsImpl();
    for (const auto &output : m_retiringOutputs) {
        const bool keepRoute =
                planned && std::any_of(m_outputs.begin(), m_outputs.end(), [&](const auto &next) {
                    return next->connectorId() == output->connectorId()
                            && next->crtcId() == output->crtcId();
                });
        if (!output->retireForReprobe(connectors.contains(output->connectorId()), keepRoute)
            || output->hasUnconfirmedNativeScanout()) {
            destroyOutputs(m_outputs);
            return false;
        }
    }
    destroyOutputs(m_retiringOutputs);
    if (!planned)
        return false;
    for (const auto &output : m_outputs) {
        if (!output->init(renderer()))
            return false;
    }
    return true;
}

bool DrmBackend::initRenderer()
{
    if (!m_renderBackend)
        m_renderer = render::EglRenderer::create(m_gbm, m_format);
    if (!renderer())
        return false;
    for (const auto &output : m_outputs) {
        if (!output->init(renderer()))
            return false;
    }
    return true;
}

bool DrmBackend::tryNextConfigurationResources()
{
    const auto outputs = allOutputs();
    const auto retiring = allOutputs(true);
    if (topologyBusy() || outputs.empty()
        || std::any_of(outputs.begin(), outputs.end(), [](auto *output) {
               return output->isEnabled() || output->hasUnconfirmedNativeScanout();
           })
        || std::any_of(retiring.begin(), retiring.end(), [](auto *output) {
               return output->hasUnconfirmedNativeScanout();
           }))
        return false;
    base::AutoReset guard(m_topologyChanging, true);
    if (!m_linearAttempt) {
        m_linearAttempt = true;
        for (auto *output : outputs)
            output->setLinearBuffers(true);
        return true;
    }
    std::vector<DrmBackend *> devices {this};
    for (const auto &device : m_devices)
        devices.push_back(device.get());
    for (auto *device : devices) {
        if (device->m_routeAlternative >= 7)
            continue;
        std::vector<std::string> previous;
        std::vector<DrmOutput *> previousObjects;
        for (const auto &output : device->m_outputs) {
            previous.push_back(output->publicName());
            previousObjects.push_back(output.get());
        }
        ++device->m_routeAlternative;
        if (!(device == this ? createOutputsImpl() : device->createOutputs())) {
            --device->m_routeAlternative;
            std::vector<DrmOutput *> remaining;
            for (const auto &output : device->m_outputs)
                remaining.push_back(output.get());
            if (remaining != previousObjects) {
                invalidateOutputs();
                return false;
            }
            continue;
        }
        std::vector<std::string> current;
        for (const auto &output : device->m_outputs) {
            current.push_back(output->publicName());
            if (!output->init(renderer())) {
                invalidateOutputs();
                return false;
            }
        }
        if (current != previous) {
            invalidateOutputs();
            return false;
        }
        m_linearAttempt = false;
        for (auto *output : allOutputs())
            output->setLinearBuffers(false);
        return true;
    }
    return false;
}

std::vector<DrmOutput *> DrmBackend::allOutputs(bool retiring) const
{
    std::vector<DrmOutput *> result;
    for (const auto &output : retiring ? m_retiringOutputs : m_outputs)
        result.push_back(output.get());
    for (const auto &device : m_devices) {
        const auto outputs = device->allOutputs(retiring);
        result.insert(result.end(), outputs.begin(), outputs.end());
    }
    return result;
}

void DrmBackend::revokeNativeDevice()
{
    stopWatching();
    ++m_topologyEpoch;
    m_alive.reset();
    m_sessionActive.reset();
    m_forwardInvalidation.reset();
    m_hotplugSubscriptions.clear();
    m_hotplugMonitor.reset();
    for (const auto &output : m_outputs) {
        output->compositorFrameDrawn = {};
        output->invalidateNativeAuthority();
    }
    for (const auto &output : m_retiringOutputs) {
        output->compositorFrameDrawn = {};
        output->invalidateNativeAuthority();
    }
    // Join the boost worker before revoking the descriptor it could use.
    m_boostSleepChanged.reset();
    m_boost.reset();

    // The old device API must not address another incarnation if the fd
    // number is reused. The session closes this exact descriptor once;
    // only after that may failed-Off native owners be destroyed.
    if (m_device)
        m_device->invalidate();
    m_fd = -1;
    const int id = std::exchange(m_deviceId, -1);
    if (id >= 0)
        m_session->closeDevice(id);
}

bool DrmBackend::retireDevice()
{
    if (topologyBusy())
        return false;
    base::AutoReset guard(m_topologyChanging, true);
    stopWatching();
    // Stop each output's scheduler and native watchdog while its owner is
    // still alive. An already vanished connector must not be part of Off;
    // failure is fine, because this device is about to be revoked.
    for (const auto &output : m_outputs)
        output->retireForReprobe(false);
    for (const auto &output : m_retiringOutputs)
        output->retireForReprobe(false);
    revokeNativeDevice();
    destroyOutputs(m_outputs);
    destroyOutputs(m_retiringOutputs);
    m_retiredEvents.clear();
    return true;
}

bool DrmBackend::refreshDevices()
{
    if (topologyBusy())
        return false;
    base::AutoReset guard(m_topologyChanging, true);
    return refreshDevicesImpl();
}

bool DrmBackend::refreshDevicesImpl()
{
    if (!m_autoDevices || m_renderBackend)
        return true;
    drmDevicePtr enumerated[16] = {};
    const int count = drmGetDevices2(0, enumerated, 16);
    if (count < 0)
        return false;
    std::vector<std::string> paths;
    for (int i = 0; i < count; ++i)
        if (enumerated[i]->available_nodes & (1 << DRM_NODE_PRIMARY))
            paths.push_back(enumerated[i]->nodes[DRM_NODE_PRIMARY]);
    drmFreeDevices(enumerated, count);
    std::sort(paths.begin(), paths.end());
    for (auto it = m_devices.begin(); it != m_devices.end();) {
        if (std::find(paths.begin(), paths.end(), (*it)->devicePath()) != paths.end()) {
            ++it;
            continue;
        }
        if (!(*it)->retireDevice())
            return false;
        m_retiredDevices.push_back(std::move(*it));
        it = m_devices.erase(it);
    }
    for (const auto &path : paths) {
        if (path == m_devicePath)
            continue;
        const bool known = std::any_of(m_devices.begin(), m_devices.end(), [&](const auto &device) {
            return device->devicePath() == path;
        });
        if (known)
            continue;
        auto device = std::make_unique<DrmBackend>(m_session);
        device->m_renderBackend = this;
        device->m_vrrFaults = m_vrrFaults;
        device->setFrameRateCap(m_frameRateCap, m_interactiveFrameRateCap);
        device->setExperimentalVrr(m_experimentalVrr);
        if (!device->open(path) || !device->createOutputs() || !device->initRenderer()) {
            CF_WARNING(cfDrm) << "Could not initialize secondary DRM device" << path;
            continue;
        }
        device->m_forwardInvalidation =
                device->outputsInvalidated.connect([this] { invalidateOutputs(); });
        m_devices.push_back(std::move(device));
    }
    return true;
}

void DrmBackend::pageFlipHandler(int, unsigned int sequence, unsigned int tvSec,
                                 unsigned int tvUsec, unsigned int crtcId, void *userData)
{
    if (auto *event = static_cast<DrmOutput::FlipEvent *>(userData))
        DrmOutput::dispatchPageFlip(event, crtcId, tvSec, tvUsec, sequence);
}

void DrmBackend::onDrmEvent()
{
    base::AutoReset dispatch(m_drmEventDispatchDepth, m_drmEventDispatchDepth + 1);
    drmEventContext context = {};
    context.version = 3;
    context.page_flip_handler2 = &DrmBackend::pageFlipHandler;

    errno = 0;
    if (drmHandleEvent(m_fd, &context) != 0 && errno != EINTR && errno != EAGAIN) {
        CF_WARNING(cfDrm).printf("Cannot read DRM events from %s: %s", m_devicePath.c_str(),
                                 strerror(errno));
        stopWatching();
    }
    if (m_drmEventDispatchDepth == 1)
        std::erase_if(m_retiredEvents, [](const auto &event) {
            return event->delivered;
        });
}

void DrmBackend::expectAnimation()
{
    if (m_boost)
        m_boost->expectAnimation();
}

void DrmBackend::setSessionBlocked(bool blocked)
{
    if (m_boost)
        m_boost->setSessionBlocked(blocked);
}

void DrmBackend::setFrameRateCap(double hz, std::optional<double> interactiveHz)
{
    const double interactive = interactiveHz.value_or(hz);
    if (!render::validFrameRateCap(hz) || !render::validFrameRateCap(interactive))
        return;
    m_frameRateCap = hz;
    m_interactiveFrameRateCap = interactive;
    for (const auto &output : m_outputs)
        output->setFrameRateCap(hz, interactive);
    for (const auto &device : m_devices)
        device->setFrameRateCap(hz, interactive);
}

void DrmBackend::setExperimentalVrr(bool enabled)
{
    m_experimentalVrr = enabled;
    for (const auto &output : m_outputs)
        bindVrrFaultRoute(*output);
    for (const auto &device : m_devices)
        device->setExperimentalVrr(enabled);
}

void DrmBackend::bindVrrFaultRoute(DrmOutput &output)
{
    if (m_vrrFaultDeviceKey.empty()) {
        // Keep the user's requested policy visible, but vrrPlatformSupported
        // rejects a real output without a stable persistent fault route.
        output.setExperimentalVrr(m_experimentalVrr);
        return;
    }
    if (!output.hasStableVrrFaultRoute()) {
        output.setExperimentalVrr(m_experimentalVrr, {}, {},
                                  m_vrrFaults->deviceAuthority(m_vrrFaultDeviceKey));
        return;
    }
    const auto faults = m_vrrFaults->route(m_vrrFaultDeviceKey, output.portPath());
    output.setExperimentalVrr(m_experimentalVrr, faults.lifetime, faults.timing,
                              faults.deviceAuthority);
}

void DrmBackend::setSleeping(bool sleeping)
{
    if (m_boost)
        m_boost->setSleeping(sleeping);
}

bool DrmBackend::sleepPreparationReady() const
{
    return !m_boost || m_boost->sleepReleaseConfirmed();
}

void DrmBackend::onSessionActiveChanged(bool active)
{
    if (m_boost)
        m_boost->setActive(active);
    if (!active) {
        // The seat is about to go away; stop touching KMS before acknowledging.
        // A release observer may request a reprobe; keep the output lists
        // stable until the transition has reached every owner.
        base::AutoReset guard(m_topologyChanging, true);
        for (const auto &output : m_outputs)
            output->disable();
        for (const auto &output : m_retiringOutputs)
            output->invalidateNativeAuthority();
        return;
    }

    invalidateOutputs();
}

} // namespace cutefish::backend
