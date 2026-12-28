// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include "backend/drm/drm_vrr_faults.h"

using cutefish::backend::DrmVrrFaultRegistry;

TEST(DrmVrrFaultRegistry, FaultsPersistWithinTheirNativeScope)
{
    DrmVrrFaultRegistry registry;
    const auto peer = registry.route("gpu0", "DP-2");
    const auto independent = registry.route("gpu1", "DP-1");
    const auto unbound = registry.deviceAuthority("gpu0");
    {
        const auto output = registry.route("gpu0", "DP-1");
        EXPECT_FALSE(*output.timing);
        EXPECT_FALSE(*output.lifetime);
        *output.timing = true;
    }

    const auto replacement = registry.route("gpu0", "DP-1");
    EXPECT_TRUE(*replacement.timing);
    EXPECT_FALSE(*replacement.lifetime);
    EXPECT_FALSE(*replacement.deviceAuthority);
    const auto reprobed = registry.route("gpu0", "DP-1");
    *replacement.lifetime = true;
    EXPECT_TRUE(*reprobed.lifetime);
    EXPECT_TRUE(*reprobed.timing);
    for (const auto &route : {peer, independent}) {
        EXPECT_FALSE(*route.timing);
        EXPECT_FALSE(*route.lifetime);
        EXPECT_FALSE(*route.deviceAuthority);
    }
    EXPECT_FALSE(*unbound);

    // Unresolved device authority affects current and future routes on this GPU.
    *replacement.deviceAuthority = true;
    EXPECT_TRUE(*unbound);
    EXPECT_TRUE(*peer.deviceAuthority);
    EXPECT_TRUE(*reprobed.deviceAuthority);
    const auto newPeer = registry.route("gpu0", "DP-3");
    EXPECT_TRUE(*newPeer.deviceAuthority);
    EXPECT_FALSE(*newPeer.timing);
    EXPECT_FALSE(*newPeer.lifetime);
    EXPECT_FALSE(*peer.timing);
    EXPECT_FALSE(*peer.lifetime);
    EXPECT_FALSE(*independent.deviceAuthority);

    DrmVrrFaultRegistry nextCompositor;
    const auto fresh = nextCompositor.route("gpu0", "DP-1");
    EXPECT_FALSE(*fresh.timing);
    EXPECT_FALSE(*fresh.lifetime);
    EXPECT_FALSE(*fresh.deviceAuthority);
}
