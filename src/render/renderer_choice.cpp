// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include "render/renderer_choice.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "core/logging.h"
#include "render/hw_accel.h"

namespace cutefish::render {

namespace {

bool s_software = false;

std::string environment(const char *name)
{
    const char *value = std::getenv(name);
    return value ? value : "";
}

std::filesystem::path markerPath()
{
    std::filesystem::path base = environment("XDG_STATE_HOME");
    if (base.empty()) {
        const std::string home = environment("HOME");
        if (home.empty())
            return {};
        base = std::filesystem::path(home) / ".local" / "state";
    }
    return base / "cutefish" / "software-renderer";
}

} // namespace

bool safeMode()
{
    static const bool on = [] {
        const char *value = std::getenv("CUTEFISH_SAFE");
        return value && std::strcmp(value, "0") != 0 && std::strcmp(value, "off") != 0
                && std::strcmp(value, "false") != 0 && std::strcmp(value, "no") != 0
                && *value != '\0';
    }();
    return on;
}

bool hybridEnabled()
{
    const std::string value = environment("CUTEFISH_HYBRID");
    return !(value == "off" || value == "0" || value == "false" || value == "no");
}

bool usingSoftwareRenderer()
{
    return s_software;
}

void applyRendererChoice()
{
    // Which engines the GPU has, once, where the log shows what runs on what.
    CF_INFO(cfRender) << "GPU " << hw::accelerator().describe();
    const std::string choice = environment("CUTEFISH_RENDERER");
    bool software = choice == "software";
    const std::filesystem::path marker = markerPath();
    if (!software && (choice.empty() || choice == "auto") && hybridEnabled() && !marker.empty()) {
        std::error_code error;
        if (std::filesystem::exists(marker, error)) {
            software = true;
            // One start only: the next one tries the GPU again.
            std::filesystem::remove(marker, error);
            CF_WARNING(cfRender) << "The GPU failed to start last time; rendering on the CPUs this time";
        }
    }
    if (!software)
        return;
    s_software = true;
    // Mesa's GBM and EGL pick the driver by these names when the device opens.
    setenv("MESA_LOADER_DRIVER_OVERRIDE", "kms_swrast", 1);
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    setenv("GALLIUM_DRIVER", "llvmpipe", 1);
    CF_WARNING(cfRender) << "Software rendering (Mesa llvmpipe) is on";
}

void noteHardwareRendererFailure(const char *reason)
{
    if (s_software || !hybridEnabled())
        return;
    const std::filesystem::path marker = markerPath();
    if (marker.empty())
        return;
    std::error_code error;
    std::filesystem::create_directories(marker.parent_path(), error);
    if (std::ofstream file(marker); file)
        file << (reason ? reason : "") << "\n";
    CF_WARNING(cfRender) << "The GPU renderer failed (" << (reason ? reason : "unknown")
                         << "); the next start renders on the CPUs";
}

} // namespace cutefish::render
