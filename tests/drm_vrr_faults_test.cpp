// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include "backend/drm/drm_vrr_faults.h"

using cutefish::backend::DrmVrrFaultRegistry;

TEST(DrmVrrFaultRegistry, RecreatingRouteDoesNotClearIndependentFaults)
{
    DrmVrrFaultRegistry registry;
    const std::string gpu = "/sys/devices/pci0000:00/0000:00:02.0";
    {
        auto original = registry.route(gpu, "DP-1-4");
        EXPECT_FALSE(*original.lifetime);
        EXPECT_FALSE(*original.timing);
        *original.timing = true;
    } // destroy output owner
    const auto replacement = registry.route(gpu, "DP-1-4");
    EXPECT_TRUE(*replacement.timing);
    EXPECT_FALSE(*replacement.lifetime);
    EXPECT_FALSE(*replacement.deviceAuthority);
    *replacement.lifetime = true;
    const auto reprobed = registry.route(gpu, "DP-1-4");
    EXPECT_EQ(reprobed.lifetime, replacement.lifetime);
    EXPECT_EQ(reprobed.timing, replacement.timing);
    EXPECT_TRUE(*reprobed.lifetime);
    EXPECT_TRUE(*reprobed.timing);
}

TEST(DrmVrrFaultRegistry, ProvenRouteFailureDoesNotPoisonOtherRoutesOrDevices)
{
    DrmVrrFaultRegistry registry;
    const auto panel = registry.route("gpu0", "eDP-1");
    const auto monitor = registry.route("gpu0", "DP-1");
    const auto secondGpu = registry.route("gpu1", "eDP-1");
    *panel.timing = true;
    *panel.lifetime = true;
    EXPECT_FALSE(*monitor.timing);
    EXPECT_FALSE(*monitor.lifetime);
    EXPECT_FALSE(*secondGpu.timing);
    EXPECT_FALSE(*secondGpu.lifetime);
    EXPECT_FALSE(*panel.deviceAuthority);
    EXPECT_EQ(panel.deviceAuthority, monitor.deviceAuthority);
    EXPECT_NE(panel.deviceAuthority, secondGpu.deviceAuthority);
}

TEST(DrmVrrFaultRegistry, UnverifiedDeviceAuthorityHasSeparatePersistentScope)
{
    auto registry = std::make_shared<DrmVrrFaultRegistry>();
    const auto childBackend = registry; // root/secondary share registry, not GPU identity
    auto panel = registry->route("gpu0", "DP-1");
    auto peer = childBackend->route("gpu0", "DP-2");
    auto independent = childBackend->route("gpu1", "DP-1");
    *panel.deviceAuthority = true;
    EXPECT_EQ(registry->deviceAuthority("gpu0"), panel.deviceAuthority);
    EXPECT_TRUE(*registry->deviceAuthority("gpu0")); // unresolved peer route
    EXPECT_TRUE(*peer.deviceAuthority);
    EXPECT_FALSE(*peer.lifetime);
    EXPECT_FALSE(*peer.timing);
    EXPECT_FALSE(*independent.deviceAuthority);
    EXPECT_TRUE(*registry->route("gpu0", "DP-3").deviceAuthority);
    EXPECT_TRUE(*childBackend->route("gpu0", "DP-1").deviceAuthority);
    // A new compositor, not a native reprobe, starts a fresh experiment.
    DrmVrrFaultRegistry nextCompositor;
    EXPECT_FALSE(*nextCompositor.route("gpu0", "DP-1").deviceAuthority);
}
