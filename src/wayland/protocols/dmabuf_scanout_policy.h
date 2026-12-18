#ifndef CUTEFISH_WAYLAND_PROTOCOLS_DMABUF_SCANOUT_POLICY_H_
#define CUTEFISH_WAYLAND_PROTOCOLS_DMABUF_SCANOUT_POLICY_H_

#include <map>
#include <set>

#include "base/signal.h"
#include "compositor/surface_observer.h"
#include "wm/window_observer.h"

namespace cutefish::compositor {
class Compositor;
class Surface;
}

namespace cutefish::wm {
class Window;
class WindowManager;
}

namespace cutefish::wayland {

class DmaBufFeedbackManager;

// Must be destroyed before the WindowManager and Compositor it observes.
class DmaBufScanoutPolicy : public wm::WindowObserver, public compositor::SurfaceObserver
{
public:
    DmaBufScanoutPolicy(DmaBufFeedbackManager* manager, wm::WindowManager* windowManager,
                        compositor::Compositor* compositor = nullptr);
    ~DmaBufScanoutPolicy() override;

    void onWindowStateTypeChanged(wm::Window* window, wm::WindowStateType oldType) override;
    void onSurfaceCommit(compositor::Surface* surface) override;
    void onOutputPlacementChanged(compositor::Surface* surface) override;
    void onSurfaceDestroying(compositor::Surface* surface) override;

private:
    void onWindowAdded(wm::Window* window);
    void onWindowRemoved(wm::Window* window);
    void apply(wm::Window* window, bool removed);
    void reapplyAll();

    DmaBufFeedbackManager* const m_manager;
    wm::WindowManager* const m_windowManager;
    compositor::Compositor* const m_compositor;
    std::set<wm::Window*> m_windows;
    std::map<compositor::Surface*, wm::Window*> m_surfaces;
    base::Subscription m_windowAdded;
    base::Subscription m_windowRemoved;
    base::Subscription m_outputViewsChanged;
};

} // namespace cutefish::wayland

#endif // CUTEFISH_WAYLAND_PROTOCOLS_DMABUF_SCANOUT_POLICY_H_
