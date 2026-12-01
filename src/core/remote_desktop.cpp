// SPDX-License-Identifier: BSD-3-Clause
#include "core/remote_desktop.h"
#include <GLES3/gl3.h>
#include <algorithm>
#include <format>
#include "core/logging.h"
#include <sys/mman.h>
#include <unistd.h>
#include <poll.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "compositor/compositor.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "scene/scene.h"

namespace cutefish::core {
namespace {
auto now() { return std::chrono::steady_clock::now(); }
}
RemoteDesktop::RemoteDesktop(compositor::Compositor &c, scene::Scene &s, input::InputManager &i)
    : m_compositor(c), m_scene(s), m_input(i) {}
RemoteDesktop::~RemoteDesktop() {
    stop();
    if (m_renderer && m_target) m_renderer->releaseTarget(m_target.get());
    m_target.reset();
    for (auto &buffer : m_buffers) if (buffer.object) wl_buffer_destroy(buffer.object);
    if (m_mapping) munmap(m_mapping, m_bytes * 2);
    if (m_viewport) wp_viewport_destroy(m_viewport);
    if (m_toplevel) xdg_toplevel_destroy(m_toplevel);
    if (m_xdg) xdg_surface_destroy(m_xdg);
    if (m_surface) wl_surface_destroy(m_surface);
    if (m_pointer) wl_pointer_destroy(m_pointer);
    if (m_keyboard) wl_keyboard_destroy(m_keyboard);
    if (m_seat) wl_seat_destroy(m_seat);
    if (m_viewporter) wp_viewporter_destroy(m_viewporter);
    if (m_wm) xdg_wm_base_destroy(m_wm);
    if (m_shm) wl_shm_destroy(m_shm);
    if (m_host) wl_compositor_destroy(m_host);
    if (m_registry) wl_registry_destroy(m_registry);
    if (m_display) wl_display_disconnect(m_display);
}
void RemoteDesktop::global(void *data, wl_registry *registry, uint32_t name, const char *iface, uint32_t version) {
    auto &o = *static_cast<RemoteDesktop *>(data);
    if (!std::strcmp(iface, "wl_compositor"))
        o.m_host = static_cast<wl_compositor *>(wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 4u)));
    else if (!std::strcmp(iface, "wl_shm"))
        o.m_shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    else if (!std::strcmp(iface, "xdg_wm_base")) {
        o.m_wm = static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
        static const xdg_wm_base_listener listener = {[](void *, xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }};
        xdg_wm_base_add_listener(o.m_wm, &listener, &o);
    } else if (!std::strcmp(iface, "wp_viewporter"))
        o.m_viewporter = static_cast<wp_viewporter *>(wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
    else if (!std::strcmp(iface, "wl_seat")) {
        o.m_seat = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 8u)));
        static const wl_seat_listener listener = {capabilities, [](void *, wl_seat *, const char *) {}};
        wl_seat_add_listener(o.m_seat, &listener, &o);
    }
}
void RemoteDesktop::capabilities(void *data, wl_seat *, uint32_t caps) {
    auto &o = *static_cast<RemoteDesktop *>(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !o.m_pointer) {
        o.m_pointer = wl_seat_get_pointer(o.m_seat);
        static const wl_pointer_listener listener = {
            .enter = [](void *d, wl_pointer *p, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t) { wl_pointer_set_cursor(p, serial, nullptr, 0, 0); },
            .leave = [](void *d, wl_pointer *, uint32_t, wl_surface *) { static_cast<RemoteDesktop *>(d)->releaseInput(); },
            .motion = [](void *d, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
                auto &o = *static_cast<RemoteDesktop *>(d);
                o.m_input.onPointerMotionLogical(now(), {wl_fixed_to_double(x) * o.m_width / o.m_hostWidth, wl_fixed_to_double(y) * o.m_height / o.m_hostHeight});
            },
            .button = [](void *d, wl_pointer *, uint32_t, uint32_t, uint32_t button, uint32_t state) {
                auto &o = *static_cast<RemoteDesktop *>(d);
                if (state) o.m_buttons.insert(button); else o.m_buttons.erase(button);
                o.m_input.onPointerButton(now(), button, bool(state));
            },
            .axis = [](void *d, wl_pointer *pointer, uint32_t, uint32_t axis, wl_fixed_t value) {
                auto &o = *static_cast<RemoteDesktop *>(d);
                o.m_scroll.axis(axis, wl_fixed_to_double(value));
                if (wl_pointer_get_version(pointer) < WL_POINTER_FRAME_SINCE_VERSION) o.flushScroll();
            },
            .frame = [](void *d, wl_pointer *) { static_cast<RemoteDesktop *>(d)->flushScroll(); },
            .axis_source = [](void *d, wl_pointer *, uint32_t source) {
                static_cast<RemoteDesktop *>(d)->m_scroll.source(
                        source == WL_POINTER_AXIS_SOURCE_WHEEL || source == WL_POINTER_AXIS_SOURCE_WHEEL_TILT);
            },
            .axis_stop = [](void *d, wl_pointer *, uint32_t, uint32_t) {
                static_cast<RemoteDesktop *>(d)->m_scroll.stop();
            },
            .axis_discrete = [](void *d, wl_pointer *, uint32_t axis, int32_t steps) {
                static_cast<RemoteDesktop *>(d)->m_scroll.steps(axis, steps);
            },
            .axis_value120 = [](void *d, wl_pointer *, uint32_t axis, int32_t value) {
                static_cast<RemoteDesktop *>(d)->m_scroll.value120(axis, value);
            }
        };
        wl_pointer_add_listener(o.m_pointer, &listener, &o);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !o.m_keyboard) {
        o.m_keyboard = wl_seat_get_keyboard(o.m_seat);
        static const wl_keyboard_listener listener = {
            .keymap = [](void *d, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
                // Pixelflux assigns virtual keycodes dynamically. Import its keymap
                // rather than interpreting these codes as a physical US keyboard.
                if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0 && size <= 4 * 1024 * 1024) {
                    void *map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
                    if (map != MAP_FAILED) {
                        auto &o = *static_cast<RemoteDesktop *>(d);
                        const char *text = static_cast<const char *>(map);
                        o.m_input.seat()->setRemoteKeymap(std::string(text, strnlen(text, size)));
                        munmap(map, size);
                    }
                }
                close(fd);
            },
            .enter = [](void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {},
            .leave = [](void *d, wl_keyboard *, uint32_t, wl_surface *) { static_cast<RemoteDesktop *>(d)->releaseInput(); },
            .key = [](void *d, wl_keyboard *, uint32_t, uint32_t, uint32_t key, uint32_t state) {
                auto &o = *static_cast<RemoteDesktop *>(d);
                if (state) o.m_keys.insert(key); else o.m_keys.erase(key);
                o.m_input.onKey(now(), key, bool(state));
            },
            .modifiers = [](void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {},
            .repeat_info = [](void *, wl_keyboard *, int32_t, int32_t) {}
        };
        wl_keyboard_add_listener(o.m_keyboard, &listener, &o);
    }
}
bool RemoteDesktop::init() {
    const char *socket = std::getenv("CUTEFISH_HOST_WAYLAND");
    m_display = wl_display_connect(socket ? socket : "wayland-1");
    if (!m_display) return false;
    m_registry = wl_display_get_registry(m_display);
    static const wl_registry_listener listener = {global, [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(m_registry, &listener, this);
    if (wl_display_roundtrip(m_display) < 0 || !m_host || !m_shm || !m_wm || !m_viewporter) return false;
    m_surface = wl_compositor_create_surface(m_host);
    m_viewport = wp_viewporter_get_viewport(m_viewporter, m_surface);
    m_xdg = xdg_wm_base_get_xdg_surface(m_wm, m_surface);
    static const xdg_surface_listener surfaceListener = {[](void *d, xdg_surface *s, uint32_t serial) {
        xdg_surface_ack_configure(s, serial);
        static_cast<RemoteDesktop *>(d)->m_configured = true;
    }};
    xdg_surface_add_listener(m_xdg, &surfaceListener, this);
    m_toplevel = xdg_surface_get_toplevel(m_xdg);
    static const xdg_toplevel_listener topListener = {
        .configure = [](void *d, xdg_toplevel *, int32_t w, int32_t h, wl_array *) {
            auto &o = *static_cast<RemoteDesktop *>(d);
            if (w > 0 && h > 0) { o.m_hostWidth = w; o.m_hostHeight = h; }
        },
        .close = [](void *d, xdg_toplevel *) { static_cast<RemoteDesktop *>(d)->stop(); }
    };
    xdg_toplevel_add_listener(m_toplevel, &topListener, this);
    xdg_toplevel_set_app_id(m_toplevel, "cutefish-webtop");
    xdg_toplevel_set_title(m_toplevel, "Cutefish Wayland");
    xdg_toplevel_set_fullscreen(m_toplevel, nullptr);
    wl_surface_commit(m_surface);
    if (wl_display_roundtrip(m_display) < 0) return false;
    m_renderer = render::EglRenderer::createSurfaceless();
    return bool(m_renderer);
}
bool RemoteDesktop::resizeOutput(int width, int height) {
    // A fresh memfd per size: the host may still be reading a previous buffer.
    const size_t bytes = size_t(width) * height * 4;
    int fd = memfd_create("cutefish-webtop-output", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, bytes * 2) < 0) { close(fd); return false; }
    void *mapping = mmap(nullptr, bytes * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) { close(fd); return false; }
    auto target = render::EglRenderTarget::createPbuffer(m_renderer->eglDisplay(), m_renderer->eglConfig(), {width, height});
    if (!target) { munmap(mapping, bytes * 2); close(fd); return false; }
    if (m_target) m_renderer->releaseTarget(m_target.get());
    m_target = std::move(target);
    for (auto &buffer : m_buffers) {
        if (buffer.object) wl_buffer_destroy(buffer.object);
        buffer = {};
    }
    if (m_mapping) munmap(m_mapping, m_bytes * 2);
    m_mapping = mapping;
    m_bytes = bytes;
    wl_shm_pool *pool = wl_shm_create_pool(m_shm, fd, bytes * 2);
    close(fd);
    for (int i = 0; i < 2; ++i) {
        auto &buffer = m_buffers[i];
        buffer.pixels = static_cast<uint32_t *>(m_mapping) + i * width * height;
        buffer.object = wl_shm_pool_create_buffer(pool, i * bytes, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
        static const wl_buffer_listener released = {[](void *d, wl_buffer *) { static_cast<Buffer *>(d)->busy = false; }};
        wl_buffer_add_listener(buffer.object, &released, &buffer);
    }
    wl_shm_pool_destroy(pool);
    m_readback.resize(size_t(width) * height);
    m_width = width;
    m_height = height;
    if (resized) resized({width, height});
    CF_INFO(cfWayland) << "Webtop output resized to " + std::to_string(width) + "x" + std::to_string(height);
    return true;
}
bool RemoteDesktop::pump() {
    while (wl_display_prepare_read(m_display) != 0)
        if (wl_display_dispatch_pending(m_display) < 0) return false;
    wl_display_flush(m_display);
    pollfd fd {wl_display_get_fd(m_display), POLLIN, 0};
    if (poll(&fd, 1, 0) > 0) {
        if (wl_display_read_events(m_display) < 0) return false;
    } else wl_display_cancel_read(m_display);
    return wl_display_dispatch_pending(m_display) >= 0;
}
void RemoteDesktop::tick() {
    if (m_stopped || !pump()) throw std::runtime_error("Webtop Wayland output disconnected");
    if (!m_configured) return;
    ++m_frame;
    const int width = std::clamp(m_hostWidth, 320, 8192);
    const int height = std::clamp(m_hostHeight, 240, 8192);
    if ((width != m_width || height != m_height) && !resizeOutput(width, height))
        throw std::runtime_error("Cannot resize Webtop Wayland output");
    Buffer *buffer = nullptr;
    for (auto &candidate : m_buffers) if (!candidate.busy) { buffer = &candidate; break; }
    if (!buffer) return;
    auto &r = *m_renderer;
    r.frameTime = std::chrono::duration<double, std::milli>(now().time_since_epoch()).count();
    r.framePeriod = 1000.0 / 60;
    m_compositor.frameStarted(r.frameTime);
    render::OutputRenderContext context;
    context.outputId = "Cutefish-1";
    context.logicalViewport = base::Rect(0, 0, width, height);
    context.nativeTargetSize = {width, height};
    context.frame = m_frame;
    r.setOutputContext(context);
    if (!r.beginFrame(m_target.get())) return;
    m_compositor.updateTextures(r);
    m_scene.render(r);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, m_readback.data());
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        const uint32_t p = m_readback[(height - 1 - y) * width + x];
        buffer->pixels[y * width + x] = 0xff000000u | ((p & 0xff) << 16) | (p & 0xff00) | ((p >> 16) & 0xff);
    }
    r.endFrame();
    buffer->busy = true;
    wp_viewport_set_destination(m_viewport, m_hostWidth, m_hostHeight);
    wl_surface_attach(m_surface, buffer->object, 0, 0);
    wl_surface_damage(m_surface, 0, 0, m_hostWidth, m_hostHeight);
    wl_surface_commit(m_surface);
    wl_display_flush(m_display);
    ++m_sampleFrames;
    const auto sampleEnd = now();
    const double seconds = std::chrono::duration<double>(sampleEnd - m_sampleStart).count();
    if (seconds >= 1.0) {
        m_measuredFps = m_sampleFrames / seconds;
        m_sampleFrames = 0;
        m_sampleStart = sampleEnd;
    }
}
std::string RemoteDesktop::statsLine() const {
    return std::format("Webtop {}x{} target=60 rendered={:.1f} fps", m_width, m_height, m_measuredFps);
}
void RemoteDesktop::stop() { m_stopped = true; }
void RemoteDesktop::flushScroll() {
    const auto scroll = m_scroll.take();
    if (scroll.discrete && m_fingerScrollActive && (scroll.x != 0 || scroll.y != 0)) {
        m_input.onPointerAxisStop(now());
        m_fingerScrollActive = false;
    }
    if (scroll.x != 0 || scroll.y != 0) {
        m_input.onPointerAxis(now(), {scroll.x, scroll.y}, scroll.discrete);
        m_fingerScrollActive = !scroll.discrete;
    }
    if (scroll.stop && m_fingerScrollActive) {
        m_input.onPointerAxisStop(now());
        m_fingerScrollActive = false;
    }
}
void RemoteDesktop::releaseInput() {
    m_scroll.take();
    if (m_fingerScrollActive) {
        m_input.onPointerAxisStop(now());
        m_fingerScrollActive = false;
    }
    for (auto key : m_keys) m_input.onKey(now(), key, false);
    for (auto button : m_buttons) m_input.onPointerButton(now(), button, false);
    m_keys.clear(); m_buttons.clear();
}
}
