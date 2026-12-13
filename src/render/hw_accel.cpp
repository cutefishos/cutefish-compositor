// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include "render/hw_accel.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

#if __has_include(<drm/i915_drm.h>)
#include <drm/i915_drm.h>
#define CUTEFISH_HAVE_I915_UAPI 1
#endif
#if __has_include(<drm/xe_drm.h>)
#include <drm/xe_drm.h>
#define CUTEFISH_HAVE_XE_UAPI 1
#endif

namespace cutefish::render::hw {

namespace {

namespace fs = std::filesystem;

// Intel first: its kernels tell the engines; then the vendors still to come.
int rank(const Accelerator &accelerator)
{
    switch (accelerator.vendor) {
    case Vendor::Intel:
        return 0;
    case Vendor::Amd:
        return 1;
    case Vendor::Nvidia:
        return 2;
    case Vendor::Unknown:
        break;
    }
    return 3;
}

unsigned readHex(const fs::path &path)
{
    std::ifstream file(path);
    std::string text;
    if (!(file >> text))
        return 0;
    return unsigned(std::strtoul(text.c_str(), nullptr, 16));
}

std::string driverOf(const fs::path &device)
{
    std::error_code error;
    const fs::path link = fs::read_symlink(device / "driver", error);
    return error ? std::string() : link.filename().string();
}

#ifdef CUTEFISH_HAVE_I915_UAPI
// The engines the i915 kernel driver exposes: DRM_I915_QUERY_ENGINE_INFO.
bool queryI915(int fd, Accelerator &accelerator)
{
    drm_i915_query_item item = {};
    item.query_id = DRM_I915_QUERY_ENGINE_INFO;
    drm_i915_query query = {};
    query.num_items = 1;
    query.items_ptr = uintptr_t(&item);
    // The first call tells the size, the second fills it.
    if (ioctl(fd, DRM_IOCTL_I915_QUERY, &query) != 0 || item.length <= 0)
        return false;
    std::vector<unsigned char> buffer(size_t(item.length));
    item.data_ptr = uintptr_t(buffer.data());
    if (ioctl(fd, DRM_IOCTL_I915_QUERY, &query) != 0 || item.length < 0)
        return false;
    const auto *info = reinterpret_cast<const drm_i915_query_engine_info *>(buffer.data());
    accelerator.engines[0] = 0;
    for (uint32_t i = 0; i < info->num_engines; ++i)
        countEngineClass(accelerator, info->engines[i].engine.engine_class);
    accelerator.enginesKnown = true;
    return true;
}
#endif

#ifdef CUTEFISH_HAVE_XE_UAPI
// The engines the Xe kernel driver exposes: DRM_XE_DEVICE_QUERY_ENGINES.
bool queryXe(int fd, Accelerator &accelerator)
{
    drm_xe_device_query query = {};
    query.query = DRM_XE_DEVICE_QUERY_ENGINES;
    if (ioctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) != 0 || query.size == 0)
        return false;
    std::vector<unsigned char> buffer(query.size);
    query.data = uintptr_t(buffer.data());
    if (ioctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) != 0)
        return false;
    const auto *engines = reinterpret_cast<const drm_xe_query_engines *>(buffer.data());
    accelerator.engines[0] = 0;
    for (uint32_t i = 0; i < engines->num_engines; ++i)
        countEngineClass(accelerator, engines->engines[i].instance.engine_class);
    accelerator.enginesKnown = true;
    return true;
}
#endif

Accelerator probeNode(const fs::path &node)
{
    Accelerator accelerator;
    accelerator.node = node.string();
    const fs::path device = fs::path("/sys/class/drm") / node.filename() / "device";
    accelerator.vendor = vendorFromPci(readHex(device / "vendor"));
    accelerator.driver = driverOf(device);
    if (accelerator.vendor != Vendor::Intel)
        return accelerator;
    const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return accelerator;
#ifdef CUTEFISH_HAVE_I915_UAPI
    if (accelerator.driver == "i915")
        queryI915(fd, accelerator);
#endif
#ifdef CUTEFISH_HAVE_XE_UAPI
    if (accelerator.driver == "xe")
        queryXe(fd, accelerator);
#endif
    close(fd);
    return accelerator;
}

Accelerator probe()
{
    std::vector<fs::path> nodes;
    std::error_code error;
    for (const fs::directory_entry &entry : fs::directory_iterator("/dev/dri", error)) {
        if (entry.path().filename().string().rfind("renderD", 0) == 0)
            nodes.push_back(entry.path());
    }
    std::sort(nodes.begin(), nodes.end());
    Accelerator best;
    bool found = false;
    for (const fs::path &node : nodes) {
        Accelerator candidate = probeNode(node);
        if (!found || rank(candidate) < rank(best)) {
            best = std::move(candidate);
            found = true;
        }
    }
    return best;
}

} // namespace

Vendor vendorFromPci(unsigned id)
{
    switch (id) {
    case 0x8086:
        return Vendor::Intel;
    case 0x1002:
    case 0x1022:
        return Vendor::Amd;
    case 0x10de:
        return Vendor::Nvidia;
    default:
        return Vendor::Unknown;
    }
}

const char *vendorName(Vendor vendor)
{
    switch (vendor) {
    case Vendor::Intel:
        return "Intel";
    case Vendor::Amd:
        return "AMD";
    case Vendor::Nvidia:
        return "NVIDIA";
    case Vendor::Unknown:
        break;
    }
    return "unknown";
}

const char *engineName(Engine engine)
{
    switch (engine) {
    case Engine::Render:
        return "render";
    case Engine::Copy:
        return "blitter";
    case Engine::Video:
        return "video";
    case Engine::VideoEnhance:
        return "video-enhance";
    }
    return "";
}

void countEngineClass(Accelerator &accelerator, int engineClass)
{
    if (engineClass >= 0 && engineClass <= 3)
        ++accelerator.engines[engineClass];
}

std::string Accelerator::describe() const
{
    std::string text = vendorName(vendor);
    if (!driver.empty())
        text += " (" + driver + ")";
    text += ":";
    for (const Engine engine : {Engine::Render, Engine::Copy, Engine::Video, Engine::VideoEnhance})
        text += std::string(engine == Engine::Render ? " " : ", ") + engineName(engine) + " "
                + std::to_string(count(engine));
    if (!enginesKnown)
        text += " (the kernel was not asked, or does not say)";
    return text;
}

const Accelerator &accelerator()
{
    static const Accelerator probed = probe();
    return probed;
}

} // namespace cutefish::render::hw
