// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <filesystem>
#include <iterator>
#include <signal.h>

#include "clipboard_test_util.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "shm_test_util.h"
#include "wayland/protocols/primary_selection.h"

using namespace clipboard_test;

namespace {

int openFdCount()
{
    return int(std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                             std::filesystem::directory_iterator()));
}

// A write to a peer that went away fails instead of ending the test.
const bool sigpipeIgnored = [] {
    signal(SIGPIPE, SIG_IGN);
    return true;
}();

void map(Harness& h, Client& c)
{
    auto* resource = wl_client_get_object(c.serverClient,
                                          wl_proxy_get_id(reinterpret_cast<wl_proxy*>(c.surface)));
    auto* surface = wayland::surfaceFromResource(resource);
    auto pool = testsupport::makePool(100 * 100 * 4);
    auto buffer = pool->createBuffer(base::Size(100, 100), 0, 400, render::PixelFormat::Bgra8888,
                                     nullptr);
    surface->attach(buffer, {});
    surface->commit();
    surface->reparentNode(h.compositor.surfaceContainer());
}

} // namespace

TEST(ClipboardProtocol, RealBytesOpaqueFormatsRepeatedReceivesAndIdleProgress)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    const std::map<std::string, std::string> data = {
        {"text/plain;charset=utf-8", "Unicode \xf0\x9f\x90\x9f \xe4\xb8\xad"},
        {"text/plain", "plain"},
        {"text/html", "<b>hello</b>"},
        {"text/uri-list", "file:///generated-not-opened\r\n"},
        {"image/png", std::string("\x89PNG\0\xff", 6)},
        {"application/x-cutefish-test", std::string(256 * 1024, '\xab')}};
    h.publish(a, data);
    h.focus(b);
    ASSERT_NE(nullptr, b.selection);
    EXPECT_EQ(data.size(), b.formats[b.selection].size());
    for (int pass = 0; pass < 2; ++pass)
        for (const auto& [mime, bytes] : data)
            EXPECT_EQ(bytes, h.receive(b, b.selection, mime));
    EXPECT_EQ(12u, a.sends);
    EXPECT_EQ("", h.receive(b, b.selection, "unadvertised"));
    EXPECT_EQ(12u, a.sends);
}

TEST(ClipboardProtocol, FocusLateDevicesOrderingMultipleDevicesAndFocusReturn)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient(false);
    h.publish(a, {{"text/plain", "selection"}});
    h.focus(b);
    b.events.clear();
    b.addDevice();
    h.sync(b);
    EXPECT_EQ((std::vector<std::string> {"offer", "mime", "selection"}), b.events);
    auto* old = b.selection;
    b.addDevice();
    h.sync(b);
    EXPECT_EQ(2u, b.offers.size());
    EXPECT_EQ("selection", h.receive(b, old, "text/plain"));
    auto* secondSurface = wl_compositor_create_surface(b.compositor);
    h.sync(b);
    const auto count = b.offers.size();
    auto* resource = wl_client_get_object(
        b.serverClient, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(secondSurface)));
    h.seat.setFocusedSurface(wayland::getUserDataAs<compositor::Surface>(resource));
    h.sync(b);
    EXPECT_EQ(count, b.offers.size());
    h.seat.setFocusedSurface(nullptr);
    h.sync(b);
    EXPECT_EQ("", h.receive(b, old, "text/plain"));
    EXPECT_TRUE(h.seat.selection()->source());
    b.events.clear();
    h.seat.setFocusedSurface(wayland::getUserDataAs<compositor::Surface>(resource));
    h.sync(b);
    EXPECT_EQ(count + 2, b.offers.size());
    EXPECT_EQ("offer", b.events.front());
    EXPECT_EQ("enter", b.events.back());
    EXPECT_EQ("", h.receive(b, old, "text/plain"));
    EXPECT_EQ("selection", h.receive(b, b.selection, "text/plain"));
    wl_surface_destroy(secondSurface);
}

TEST(ClipboardProtocol, ReplacementClearEmptyPayloadDestructionAndStaleOffers)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    h.publish(a, {{"text/plain", "first"}});
    h.focus(b);
    auto* old = b.selection;
    h.publish(a, {{"text/plain", ""}});
    EXPECT_EQ(1u, a.cancelled);
    h.focus(b);
    ASSERT_TRUE(b.selection);
    EXPECT_EQ("", h.receive(b, b.selection, "text/plain"));
    EXPECT_EQ("", h.receive(b, old, "text/plain"));
    wl_data_source_destroy(a.sources.back());
    a.sources.pop_back();
    h.sync(a);
    h.sync(b);
    EXPECT_EQ(nullptr, b.selection);
    EXPECT_FALSE(h.seat.selection()->source());
    h.publish(a, {{"text/plain", "third"}});
    h.focus(b);
    h.focus(a);
    wl_data_device_set_selection(a.devices[0], nullptr, a.serial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
    EXPECT_EQ(2u, a.cancelled);
}

TEST(ClipboardProtocol, SerialPolicyDoesNotAuthorizeOtherClientsOrOldFocus)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    h.focus(a);
    const auto oldSerial = a.serial;
    auto* source = a.source({{"text/plain", "a"}});
    h.sync(a);
    h.focus(b);
    wl_data_device_set_selection(a.devices[0], source, b.serial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
    EXPECT_EQ(1u, a.cancelled);
    h.focus(a);
    auto* retry = a.source({{"text/plain", "a"}});
    wl_data_device_set_selection(a.devices[0], retry, oldSerial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
    EXPECT_EQ(2u, a.cancelled);
    auto* accepted = a.source({{"text/plain", "a"}});
    wl_data_device_set_selection(a.devices[0], accepted, a.serial);
    h.sync(a);
    EXPECT_TRUE(h.seat.selection()->source());
    EXPECT_EQ(2u, a.cancelled);
    const auto enter = a.serial;
    h.seat.onKey(input::Timestamp {}, 46, true);
    h.sync(a);
    auto* second = a.source({{"text/plain", "b"}});
    wl_data_device_set_selection(a.devices[0], second, a.serial);
    h.sync(a);
    const auto generation = h.seat.selection()->generation();
    wl_data_device_set_selection(a.devices[0], nullptr, enter);
    h.sync(a);
    EXPECT_EQ(generation, h.seat.selection()->generation());
    h.seat.onKey(input::Timestamp {}, 46, false);
    h.sync(a);
    wl_data_device_set_selection(a.devices[0], nullptr, a.serial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
}

TEST(ClipboardProtocol, DeviceDestructionDoesNotClearOwnerButInvalidatesItsOffers)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    h.publish(a, {{"text/plain", "bytes"}});
    h.focus(b);
    auto* old = b.selection;
    wl_data_device_release(b.devices.back());
    b.devices.pop_back();
    h.sync(b);
    EXPECT_EQ("", h.receive(b, old, "text/plain"));
    wl_data_device_release(a.devices.back());
    a.devices.pop_back();
    h.sync(a);
    EXPECT_TRUE(h.seat.selection()->source());
    b.addDevice();
    h.sync(b);
    EXPECT_EQ("bytes", h.receive(b, b.selection, "text/plain"));
    h.clients.erase(h.clients.begin());
    h.sync(b);
    EXPECT_EQ(nullptr, b.selection);
    EXPECT_FALSE(h.seat.selection()->source());
}

TEST(ClipboardProtocol, SlowProducerAndBrokenPipeDoNotBlockServer)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    h.publish(a, {{"text/plain", std::string(131072, 'x')}});
    h.focus(b);
    a.stall = true;
    int fds[2];
    ASSERT_EQ(0, pipe2(fds, O_NONBLOCK | O_CLOEXEC));
    wl_data_offer_receive(b.selection, "text/plain", fds[1]);
    close(fds[1]);
    h.sync(b);
    ASSERT_TRUE(h.until([&] {
        return a.sends == 1;
    }));
    h.sync(a);
    h.sync(b);
    close(fds[0]);
    a.stall = false;
    ASSERT_TRUE(h.until([&] {
        return a.writes.empty();
    }));
}

TEST(ClipboardProtocol, OlderVersionsTransferSelectionWithoutDndEvents)
{
    for (uint32_t version : {1u, 2u}) {
        Harness h;
        auto& a = h.addClient(true, version);
        auto& b = h.addClient(true, version);
        h.publish(a, {{"text/plain", "older client"}});
        h.focus(b);
        ASSERT_TRUE(b.selection);
        EXPECT_EQ("older client", h.receive(b, b.selection, "text/plain"));
    }
}

TEST(ClipboardProtocol, RetiredImageSourceRepeatsDoNotDisconnectOrReplaceSelection)
{
    Harness h;
    auto &a = h.addClient();
    auto &b = h.addClient();
    h.publish(a, {{"image/png", "old image"}, {"SAVE_TARGETS", ""}});
    auto *old = a.sources.front();
    h.publish(a, {{"image/png", "new image"}});
    auto current = h.seat.selection()->source();
    wl_data_device_set_selection(a.devices.front(), old, a.serial);
    h.sync(a);
    EXPECT_EQ(0, wl_display_get_error(a.display));
    EXPECT_EQ(current, h.seat.selection()->source());
    h.focus(b);
    EXPECT_EQ("new image", h.receive(b, b.selection, "image/png"));
    h.focus(a);
    wl_data_device_set_selection(a.devices.front(), nullptr, a.serial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
    wl_data_device_set_selection(a.devices.front(), old, a.serial);
    h.sync(a);
    EXPECT_EQ(0, wl_display_get_error(a.display));
    EXPECT_FALSE(h.seat.selection()->source());
}

TEST(ClipboardProtocol, DndSelectionMisuseIsStillAProtocolError)
{
    for (int kind = 1; kind < 5; ++kind) {
        Harness h;
        auto& a = h.addClient();
        h.publish(a, {{"text/plain", "old"}});
        if (kind == 1) {
            wl_data_offer_finish(a.selection);
        } else if (kind == 2) {
            wl_data_offer_set_actions(a.selection, 1, 1);
        } else if (kind == 3) {
            auto* source = a.source({{"text/plain", "drag"}});
            wl_data_source_set_actions(source, 1);
            wl_data_device_set_selection(a.devices.front(), source, a.serial);
        } else {
            auto* source = a.source({{"text/plain", "drag"}});
            wl_data_source_set_actions(source, 8);
        }
        a.expectError = true;
        ASSERT_TRUE(h.until([&] {
            return wl_display_get_error(a.display) != 0;
        }));
        EXPECT_EQ(EPROTO, wl_display_get_error(a.display));
        const wl_interface* interface = nullptr;
        uint32_t id;
        const auto error = wl_display_get_protocol_error(a.display, &interface, &id);
        EXPECT_EQ(kind == 1       ? WL_DATA_OFFER_ERROR_INVALID_FINISH
                      : kind == 2 ? WL_DATA_OFFER_ERROR_INVALID_OFFER
                      : kind == 3 ? WL_DATA_SOURCE_ERROR_INVALID_SOURCE
                                  : WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                  error);
    }
}

TEST(ClipboardProtocol, DragWithoutPointerPressCancelsWithoutChangingSelection)
{
    Harness h;
    auto& a = h.addClient();
    h.focus(a);
    const auto count = h.compositor.surfaces().size();
    auto* source = a.source({{"text/plain", "drag"}});
    wl_data_source_set_actions(source, 1);
    wl_data_device_start_drag(a.devices.front(), source, a.surface, nullptr, a.serial);
    h.sync(a);
    EXPECT_EQ(1u, a.cancelled);
    EXPECT_FALSE(h.seat.selection()->source());
    EXPECT_EQ(count, h.compositor.surfaces().size());
    wl_data_device_start_drag(a.devices.front(), nullptr, a.surface, nullptr, a.serial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
}

TEST(ClipboardProtocol, AnotherSeatCannotPublishOrReceiveThisSeatsSelection)
{
    Harness h;
    input::Seat anotherSeat(&h.compositor);
    wayland::WaylandSeat anotherAdapter(&anotherSeat, h.server.serialTracker());
    wayland::createSeatGlobal(h.server.display(), &anotherAdapter);
    auto& a = h.addClient();
    h.focus(a);
    wl_data_device_set_selection(a.devices.front(), a.source({{"text/plain", "wrong seat"}}),
                                 a.serial);
    h.sync(a);
    EXPECT_FALSE(h.seat.selection()->source());
    EXPECT_EQ(nullptr, a.selection);
    h.clients.clear();
    wl_display_destroy_clients(h.server.display());
}

TEST(ClipboardProtocol, RecipientDisconnectDuringForwardedTransferDoesNotRetainFds)
{
    const int before = openFdCount();
    {
        Harness h;
        auto& a = h.addClient();
        auto& b = h.addClient();
        h.publish(a, {{"text/plain", std::string(131072, 'x')}});
        h.focus(b);
        a.stall = true;
        int fds[2];
        ASSERT_EQ(0, pipe2(fds, O_NONBLOCK | O_CLOEXEC));
        wl_data_offer_receive(b.selection, "text/plain", fds[1]);
        close(fds[1]);
        h.sync(b);
        ASSERT_TRUE(h.until([&] {
            return a.sends == 1;
        }));
        h.clients.pop_back();
        close(fds[0]);
        a.stall = false;
        ASSERT_TRUE(h.until([&] {
            return a.writes.empty();
        }));
        EXPECT_TRUE(h.seat.selection()->source());
    }
    EXPECT_EQ(before, openFdCount());
}

TEST(ClipboardProtocol, SelectionChangesDoNotReachAClientWhoseFocusedSurfaceIsGone)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    h.publish(a, {{"text/plain", "first"}});
    h.focus(b);
    ASSERT_NE(nullptr, b.selection);
    wl_surface_destroy(b.surface);
    b.surface = nullptr;
    h.sync(b);
    EXPECT_EQ(nullptr, h.seat.focusedSurface());
    b.events.clear();

    auto* source = a.sources.back();
    wl_data_source_destroy(source);
    std::erase(a.sources, source);
    h.sync(a);
    h.sync(b);
    EXPECT_TRUE(b.events.empty());
    EXPECT_FALSE(h.seat.selection()->source());
}

TEST(ClipboardProtocol, PointerReentryAuthorizesCopyOnlyForTheFocusedClient)
{
    Harness h;
    auto& a = h.addClient();
    auto& b = h.addClient();
    map(h, a);
    h.publish(b, {{"text/plain", "first"}});
    h.focus(a);
    h.seat.onPointerMotion({}, {10, 10});
    h.seat.onPointerMotion({}, {120, 10});
    h.seat.onPointerMotion({}, {10, 10});
    h.sync(a);
    ASSERT_EQ(2u, a.pointerEnters);

    wl_data_device_set_selection(a.devices.front(), a.source({{"text/plain", "second"}}),
                                 a.pointerEnterSerial);
    h.sync(a);
    h.focus(b);
    ASSERT_NE(nullptr, b.selection);
    EXPECT_EQ("second", h.receive(b, b.selection, "text/plain"));

    h.seat.onPointerMotion({}, {120, 10});
    h.seat.onPointerMotion({}, {10, 10});
    h.sync(a);
    ASSERT_EQ(3u, a.pointerEnters);
    wl_data_device_set_selection(a.devices.front(), nullptr, a.pointerEnterSerial);
    h.sync(a);
    h.sync(b);
    ASSERT_NE(nullptr, b.selection);
    EXPECT_EQ("second", h.receive(b, b.selection, "text/plain"));
}

TEST(ClipboardProtocol, ATouchSerialAuthorizesTheSelection)
{
    Harness h;
    auto& a = h.addClient();
    map(h, a);
    a.getTouch();
    h.focus(a);
    h.seat.onTouchDown({}, 1, {10, 10});
    h.seat.onTouchFrame();
    h.sync(a);
    ASSERT_NE(0u, a.touchSerial);

    wl_data_device_set_selection(a.devices.front(), a.source({{"text/plain", "tapped"}}),
                                 a.touchSerial);
    h.sync(a);
    EXPECT_TRUE(h.seat.selection()->source());
    h.seat.onTouchUp({}, 1);
    h.seat.onTouchFrame();
    h.sync(a);
}

TEST(ClipboardProtocol, PointerLeaveSerialAuthorizesTheSelection)
{
    Harness h;
    auto& a = h.addClient();
    map(h, a);
    h.focus(a);

    h.seat.onPointerMotion({}, {10, 10});
    ASSERT_TRUE(h.until([&] {
        return a.pointerEnterSerial != 0;
    }));
    h.sync(a);
    const uint32_t enter = a.pointerEnterSerial;

    h.seat.onPointerMotion({}, {500, 500});
    ASSERT_TRUE(h.until([&] {
        return a.pointerLeaveSerial != 0;
    }));
    h.sync(a);
    ASSERT_NE(enter, a.pointerLeaveSerial);

    // A client may cache the serial of the latest pointer event. A leave can become
    // the last event before a copy completes, so it must authorize too.
    wl_data_device_set_selection(a.devices.front(), a.source({{"text/plain", "context menu"}}),
                                 a.pointerLeaveSerial);
    h.sync(a);
    EXPECT_TRUE(h.seat.selection()->source());
}

TEST(ClipboardProtocol, KeyboardLeaveSerialAuthorizesTheSelection)
{
    Harness h;
    auto& a = h.addClient();
    map(h, a);
    h.focus(a);

    auto* second = wl_compositor_create_surface(a.compositor);
    h.sync(a);
    auto* resource = wl_client_get_object(
            a.serverClient, wl_proxy_get_id(reinterpret_cast<wl_proxy*>(second)));
    auto* secondSurface = wayland::getUserDataAs<compositor::Surface>(resource);
    ASSERT_NE(nullptr, secondSurface);

    h.seat.setFocusedSurface(secondSurface);
    ASSERT_TRUE(h.until([&] {
        return a.keyboardLeaveSerial != 0;
    }));
    h.sync(a);

    wl_data_device_set_selection(a.devices.front(), a.source({{"text/plain", "context menu"}}),
                                 a.keyboardLeaveSerial);
    h.sync(a);
    EXPECT_TRUE(h.seat.selection()->source());
    wl_surface_destroy(second);
}

TEST(ClipboardProtocol, PrimarySelectionSerialsAreOrderedApartFromTheClipboard)
{
    Harness h;
    wayland::createPrimarySelectionGlobal(h.server.display(), &h.waylandSeat);
    auto& a = h.addClient();
    zwp_primary_selection_device_manager_v1* manager = nullptr;
    auto* registry = wl_display_get_registry(a.display);
    static const wl_registry_listener listener = {
        [](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
            if (std::string(interface) == zwp_primary_selection_device_manager_v1_interface.name)
                *static_cast<zwp_primary_selection_device_manager_v1**>(data) =
                    static_cast<zwp_primary_selection_device_manager_v1*>(wl_registry_bind(
                        registry, name, &zwp_primary_selection_device_manager_v1_interface, 1));
        },
        [](void*, wl_registry*, uint32_t) {}};
    wl_registry_add_listener(registry, &listener, &manager);
    h.sync(a);
    ASSERT_TRUE(manager);
    auto* device = zwp_primary_selection_device_manager_v1_get_device(manager, a.seat);
    h.focus(a);
    const auto enter = a.serial;
    h.seat.onKey(input::Timestamp {}, 30, true);
    h.sync(a);
    const auto press = a.serial;
    h.seat.onKey(input::Timestamp {}, 30, false);
    h.seat.onKey(input::Timestamp {}, 46, true);
    h.sync(a);
    wl_data_device_set_selection(a.devices.front(), a.source({{"text/plain", "copied"}}), a.serial);
    h.sync(a);
    ASSERT_TRUE(h.seat.selection()->source());

    auto* source = zwp_primary_selection_device_manager_v1_create_source(manager);
    zwp_primary_selection_source_v1_offer(source, "text/plain");
    zwp_primary_selection_device_v1_set_selection(device, source, press);
    h.sync(a);
    const auto selected = h.seat.primarySelection()->source();
    EXPECT_TRUE(selected);

    auto* stale = zwp_primary_selection_device_manager_v1_create_source(manager);
    zwp_primary_selection_source_v1_offer(stale, "text/plain");
    static bool staleCancelled = false;
    static const zwp_primary_selection_source_v1_listener staleListener = {
        [](void*, zwp_primary_selection_source_v1*, const char*, int32_t fd) { close(fd); },
        [](void*, zwp_primary_selection_source_v1*) { staleCancelled = true; }};
    zwp_primary_selection_source_v1_add_listener(stale, &staleListener, nullptr);
    zwp_primary_selection_device_v1_set_selection(device, stale, enter);
    h.sync(a);
    EXPECT_EQ(selected, h.seat.primarySelection()->source());
    EXPECT_TRUE(staleCancelled);

    h.seat.onKey(input::Timestamp {}, 46, false);
    zwp_primary_selection_source_v1_destroy(stale);
    zwp_primary_selection_source_v1_destroy(source);
    zwp_primary_selection_device_v1_destroy(device);
    zwp_primary_selection_device_manager_v1_destroy(manager);
    wl_registry_destroy(registry);
    h.sync(a);
}
