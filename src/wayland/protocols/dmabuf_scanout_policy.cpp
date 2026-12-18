#include "wayland/protocols/dmabuf_scanout_policy.h"

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "wayland/protocols/dmabuf_feedback_manager.h"
#include "wm/window.h"
#include "wm/window_manager.h"

namespace cutefish::wayland {

DmaBufScanoutPolicy::DmaBufScanoutPolicy(DmaBufFeedbackManager* manager,
                                         wm::WindowManager* windowManager,
                                         compositor::Compositor* compositor)
    : m_manager(manager)
    , m_windowManager(windowManager)
    , m_compositor(compositor)
{
    m_windowAdded = m_windowManager->windowAdded.connect([this](wm::Window* window) {
        onWindowAdded(window);
    });
    m_windowRemoved = m_windowManager->windowRemoved.connect([this](wm::Window* window) {
        onWindowRemoved(window);
    });
    if (m_compositor) {
        m_outputViewsChanged = m_compositor->outputViewsChanged.connect([this] { reapplyAll(); });
    }
    for (wm::Window* window : m_windowManager->windows())
        onWindowAdded(window);
}

DmaBufScanoutPolicy::~DmaBufScanoutPolicy()
{
    for (const auto& [surface, _] : m_surfaces)
        surface->removeSurfaceObserver(this);
    for (wm::Window* window : m_windows)
        window->removeObserver(this);
}

void DmaBufScanoutPolicy::onWindowStateTypeChanged(wm::Window* window, wm::WindowStateType)
{
    apply(window, false);
}

void DmaBufScanoutPolicy::onSurfaceCommit(compositor::Surface* surface)
{
    const auto it = m_surfaces.find(surface);
    if (it != m_surfaces.end())
        apply(it->second, false);
}

void DmaBufScanoutPolicy::onOutputPlacementChanged(compositor::Surface* surface)
{
    const auto it = m_surfaces.find(surface);
    if (it != m_surfaces.end())
        apply(it->second, false);
}

void DmaBufScanoutPolicy::onSurfaceDestroying(compositor::Surface* surface)
{
    surface->removeSurfaceObserver(this);
    m_surfaces.erase(surface);
}

void DmaBufScanoutPolicy::onWindowAdded(wm::Window* window)
{
    if (!window || !m_windows.insert(window).second)
        return;
    window->addObserver(this);
    if (auto* surface = window->rootSurface()) {
        if (m_surfaces.emplace(surface, window).second)
            surface->addSurfaceObserver(this);
    }
    apply(window, false);
}

void DmaBufScanoutPolicy::onWindowRemoved(wm::Window* window)
{
    if (m_windows.erase(window) == 0)
        return;
    window->removeObserver(this);
    if (auto* surface = window->rootSurface()) {
        if (m_surfaces.erase(surface) > 0)
            surface->removeSurfaceObserver(this);
    }
    apply(window, true);
}

void DmaBufScanoutPolicy::apply(wm::Window* window, bool removed)
{
    compositor::Surface* surface = window->rootSurface();
    const bool colorMatches = !m_compositor || !surface
            || surface->colorDescription().effectivelyEquals(
                    m_compositor->preferredColorDescriptionFor(surface));
    const bool candidate = !removed && window->stateType() == wm::WindowStateType::Fullscreen
            && colorMatches;
    m_manager->setScanoutCandidate(surface, candidate);
}

void DmaBufScanoutPolicy::reapplyAll()
{
    for (wm::Window* window : m_windows)
        apply(window, false);
}

} // namespace cutefish::wayland
