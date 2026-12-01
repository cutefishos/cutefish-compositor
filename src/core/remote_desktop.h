// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <memory>
#include <chrono>
#include <string>
#include <functional>
#include <set>
#include <vector>
#include <wayland-client.h>
#include "render/egl_renderer.h"
#include "core/remote_scroll.h"
#include "render/egl_render_target.h"
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
struct wp_viewporter;
struct wp_viewport;
namespace cutefish {
namespace compositor { class Compositor; }
namespace scene { class Scene; }
namespace input { class InputManager; }
namespace core {
// Nested Wayland output for Webtop's Pixelflux compositor. No remote protocol
// is implemented here: Selkies owns video, audio, browser input and auth.
class RemoteDesktop {
public:
    RemoteDesktop(compositor::Compositor &, scene::Scene &, input::InputManager &);
    ~RemoteDesktop();
    bool init();
    void tick();
    void stop();
    std::string statsLine() const;
    std::function<void(const base::Size &)> resized;
private:
    struct Buffer { wl_buffer *object = nullptr; uint32_t *pixels = nullptr; bool busy = false; };
    bool pump();
    bool resizeOutput(int width, int height);
    void releaseInput();
    void flushScroll();
    static void global(void *, wl_registry *, uint32_t, const char *, uint32_t);
    static void capabilities(void *, wl_seat *, uint32_t);
    compositor::Compositor &m_compositor;
    scene::Scene &m_scene;
    input::InputManager &m_input;
    std::unique_ptr<render::EglRenderer> m_renderer;
    std::unique_ptr<render::EglRenderTarget> m_target;
    wl_display *m_display = nullptr;
    wl_registry *m_registry = nullptr;
    wl_compositor *m_host = nullptr;
    wl_shm *m_shm = nullptr;
    wl_seat *m_seat = nullptr;
    wl_pointer *m_pointer = nullptr;
    wl_keyboard *m_keyboard = nullptr;
    wl_surface *m_surface = nullptr;
    xdg_wm_base *m_wm = nullptr;
    xdg_surface *m_xdg = nullptr;
    xdg_toplevel *m_toplevel = nullptr;
    wp_viewporter *m_viewporter = nullptr;
    wp_viewport *m_viewport = nullptr;
    Buffer m_buffers[2];
    void *m_mapping = nullptr;
    size_t m_bytes = 0;
    int m_width = 0, m_height = 0;
    std::vector<uint32_t> m_readback;
    std::set<uint32_t> m_keys, m_buttons;
    bool m_configured = false, m_stopped = false;
    int m_hostWidth = 1920, m_hostHeight = 1080;
    RemoteScrollFrame m_scroll;
    bool m_fingerScrollActive = false;
    unsigned m_frame = 0;
    unsigned m_sampleFrames = 0;
    double m_measuredFps = 0;
    std::chrono::steady_clock::time_point m_sampleStart = std::chrono::steady_clock::now();
};
}}
