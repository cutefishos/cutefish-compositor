// Copyright 2016 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/fake_drm_device.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "fake_drm_device.h"

#include <xf86drmMode.h>

namespace cutefish::testing {

bool FakeDrmDevice::atomicCommit(const backend::AtomicRequest &request, uint32_t flags,
                                 void *userData)
{
    const Commit commit {request, flags, userData != nullptr, userData};
    commits.push_back(commit);
    if (commitFilter && !commitFilter(commit))
        return false;
    if (!(flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
        for (const auto &property : request.properties) {
            const auto plane = currentPlanes.find(property.objectId);
            if (plane == currentPlanes.end())
                continue;
            for (const char *name : {"CRTC_ID", "FB_ID"})
                if (plane->second.id(name) == property.propertyId)
                    plane->second.insert(name, property.propertyId, property.value);
        }
    }
    return true;
}

size_t FakeDrmDevice::countCommits(bool testOnly) const
{
    size_t count = 0;
    for (const Commit& commit : commits) {
        if (static_cast<bool>(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) == testOnly)
            ++count;
    }
    return count;
}

} // namespace cutefish::testing
