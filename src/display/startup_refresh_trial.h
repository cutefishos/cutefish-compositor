// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <functional>
#include <utility>

#include "display/display_types.h"

namespace cutefish::display {

// Private startup-only policy, not part of the configuration wire grammar.
// The original request is retained exactly. The lower request is tested once
// and only an explicit native pre-commit rejection may return to the original
// planner. A successful selection can be committed only under the same guard.
class StartupRefreshTrial
{
public:
    struct NativeTest {
        ConfigurationResult result;
        // Set from the actual native TestOnly status, not the public error
        // (TransferUnavailable is also translated to public TestFailed).
        bool definitiveRejection = false;
    };
    enum class Decision { Selected, TryOriginal, Stop };
    struct Outcome {
        Decision decision;
        ConfigurationResult result;
    };
    using Test = std::function<NativeTest(const DisplayConfiguration &)>;

    StartupRefreshTrial(DisplayConfiguration original, DisplayConfiguration lower,
                        std::function<bool()> authority)
        : m_original(std::move(original)), m_lower(std::move(lower)),
          m_authority(std::move(authority))
    {
        m_original.allowModeFallback = true;
        m_lower.allowModeFallback = false;
    }

    bool matchesOriginal(const DisplayConfiguration &request) const
    {
        return !m_used && same(m_original, request);
    }

    bool tested() const { return m_tested; }
    // Still available to the single consumed transaction during its internal
    // native preparation and TEST_ONLY, without allowing another trial/commit.
    const std::function<bool()> &nativeAuthority() const { return m_authority; }

    Outcome test(const DisplayConfiguration &request, const Test &testExact)
    {
        if (!matchesOriginal(request) || !m_authority())
            return {Decision::Stop, stale()};
        m_used = true;
        auto native = testExact(m_lower);
        // In particular the native coordinator's false TEST_ONLY return does
        // not itself establish that the live route is still authoritative.
        if (!m_authority())
            return {Decision::Stop, stale()};
        if (native.result.succeeded && !native.result.selected) {
            m_tested = true;
            native.result.selected = m_lower;
            native.result.degraded = false;
            return {Decision::Selected, std::move(native.result)};
        }
        if (!native.result.succeeded && native.definitiveRejection
            && native.result.error.code == DisplayErrorCode::TestFailed)
            return {Decision::TryOriginal, std::move(native.result)};
        if (native.result.succeeded)
            return {Decision::Stop, stale()}; // Not an exact test.
        return {Decision::Stop, std::move(native.result)};
    }

    bool authorizesCommit(const DisplayConfiguration &request)
    {
        // Consume before entering any native operation, which may reenter.
        return std::exchange(m_tested, false) && same(m_lower, request) && m_authority();
    }

    static ConfigurationResult stale()
    {
        return {false, false,
                {DisplayErrorCode::StaleConfiguration,
                 "Startup refresh selection lost its authority", {}}, std::nullopt};
    }

private:
    static bool same(const DisplayConfiguration &a, const DisplayConfiguration &b)
    {
        if (a.base.compositorInstanceId != b.base.compositorInstanceId
            || a.base.topologyGeneration != b.base.topologyGeneration
            || a.base.appliedRevision != b.base.appliedRevision || a.primary != b.primary
            || a.placements != b.placements || a.mirrorGroups != b.mirrorGroups
            || a.allowModeFallback != b.allowModeFallback
            || a.displays.size() != 1 || b.displays.size() != 1)
            return false;
        const auto &first = a.displays.front(), &second = b.displays.front();
        return first.display == second.display && first.enabled == second.enabled
                && first.mode == second.mode && first.scale == second.scale
                && first.rotation == second.rotation;
    }

    DisplayConfiguration m_original;
    DisplayConfiguration m_lower;
    std::function<bool()> m_authority;
    bool m_used = false;
    bool m_tested = false;
};

} // namespace cutefish::display
