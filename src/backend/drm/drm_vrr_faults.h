// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_BACKEND_DRM_DRM_VRR_FAULTS_H_
#define CUTEFISH_BACKEND_DRM_DRM_VRR_FAULTS_H_

#include <map>
#include <memory>
#include <string>

namespace cutefish::backend {

// One compositor lifetime, keyed by stable physical device and connector
// route rather than an output instance, CRTC ID, or transient DRM card node.
// Reprobing/replacing an output does not reset either of its fault flags.
// A proven local failure must not inhibit independently owned peer routes.
class DrmVrrFaultRegistry
{
public:
    struct Faults {
        std::shared_ptr<bool> lifetime;
        std::shared_ptr<bool> timing;
        std::shared_ptr<bool> deviceAuthority;
    };

    Faults route(const std::string &deviceKey, const std::string &portPath)
    {
        auto &device = m_devices[deviceKey];
        auto &route = device.routes[portPath];
        return {route.lifetime, route.timing, device.authority};
    }

    // Even a connector whose physical path cannot be identified may be a
    // peer on this known device. It cannot admit VRR, but still knows when
    // native device authority has become unsafe.
    std::shared_ptr<bool> deviceAuthority(const std::string &deviceKey)
    {
        return m_devices[deviceKey].authority;
    }

private:
    struct Route {
        std::shared_ptr<bool> lifetime = std::make_shared<bool>(false);
        std::shared_ptr<bool> timing = std::make_shared<bool>(false);
    };

    struct Device {
        std::shared_ptr<bool> authority = std::make_shared<bool>(false);
        std::map<std::string, Route> routes;
    };

    std::map<std::string, Device> m_devices;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_VRR_FAULTS_H_
