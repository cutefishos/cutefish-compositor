// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_backend.h"
#include "backend/drm/amdgpu_boost.h"
#include "backend/drm/drm_mode_fallback_planner.h"
#include "backend/session/session.h"
#include "cursor/output_cursor_router.h"
#include "compositor/dmabuf_buffer.h"
#include "base/event_loop.h"
#include "base/file.h"
#include "backend/drm/drm_output.h"
#include "base/strings.h"
#include "display/fifo_pacing_bridge.h"
#include "display/display_runtime.h"
#include "display/callback_native_display_delegate.h"
#include "display/display_configuration_controller.h"
#include "display/display_manager.h"
#include "display/display_configuration_validator.h"
#include "cursor/cursor.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "wm/window_manager.h"
#include "egl_test_util.h"
#include "fake_drm_device.h"
#include "loop_test_util.h"
#include "presentation_wire_fixture.h"
#include "wayland/protocols/image_capture.h"
#include "wayland/protocols/wp_fifo.h"
#include "wayland/protocols/wp_commit_timing.h"
#include "wayland/server_util.h"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <filesystem>
#include <map>
#include <cstdlib>
#include <drm_fourcc.h>
#include <ext-image-capture-source-v1-client-protocol.h>
#include <ext-image-copy-capture-v1-client-protocol.h>
#include <fcntl.h>
#include <fifo-v1-client-protocol.h>
#include <commit-timing-v1-client-protocol.h>
#include <gbm.h>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <sys/eventfd.h>
#include <sys/mman.h>

namespace cutefish::render {
class EglRenderTargetTestAccess {
public:
    // The GBM boundary test independently exercises the transition to this
    // terminal condition. Here inject its verdict, not a fake native Off.
    static void poison(EglRenderTarget &target) { target.m_requiresRecreation = true; }
    static void awaitDiscardedLock(EglRenderTarget &target)
    {
        target.m_discardedLockDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    }
};
} // namespace cutefish::render

namespace cutefish::testing {
struct NativeOutputFixture {
    static void adopt(backend::DrmBackend &backend, std::unique_ptr<backend::DrmOutput> output)
    {
        backend.m_outputs.push_back(std::move(output));
    }
};
} // namespace cutefish::testing
namespace cutefish::backend {
class DrmBackendTestAccess
{
public:
    static void adopt(DrmBackend &backend, std::unique_ptr<DrmOutput> output)
    {
        backend.m_outputs.push_back(std::move(output));
    }

    // Inject a worker and a session-owned fake device identity. Neither the
    // worker nor the session opens an actual DRM node.
    static void attachBoost(DrmBackend &backend, std::unique_ptr<AmdgpuBoost> boost,
                            base::Subscription subscription, int deviceId)
    {
        for (const auto &output : backend.m_outputs)
            output->compositorFrameDrawn = [worker = boost.get()] { worker->compositorFrame(); };
        backend.m_boost = std::move(boost);
        backend.m_boostSleepChanged = std::move(subscription);
        backend.m_deviceId = deviceId;
    }

    static void attachDeviceIdentity(DrmBackend &backend, int deviceId)
    {
        backend.m_deviceId = deviceId;
    }
};
} // namespace cutefish::backend

namespace {
using Output = backend::DrmOutput;

uint64_t statCounter(const Output &output, const std::string &label);

std::vector<uint8_t> solidRgba(const base::Size &size, const std::array<uint8_t, 4> &color)
{
    std::vector<uint8_t> pixels;
    for (int64_t i = 0; i < size.area(); ++i)
        pixels.insert(pixels.end(), color.begin(), color.end());
    return pixels;
}

class ScanoutStorage : public render::ScanoutBuffer
{
public:
    explicit ScanoutStorage(base::Size size = {16, 16})
    {
        attributes.size = size;
        attributes.format = DRM_FORMAT_XRGB8888;
        attributes.modifier = DRM_FORMAT_MOD_LINEAR;
        attributes.planes.push_back({ScopedFd(testsupport::makeMemfd(1024)), 0, 64});
    }

    const render::DmaBufAttributes &scanoutAttributes() const override { return attributes; }

    void onScanoutAcquired() override { ++references; }

    void onScanoutReleased(render::SyncFence fence) override
    {
        --references;
        ++releases;
        retiredFence = std::move(fence);
    }

    render::DmaBufAttributes attributes;
    render::SyncFence retiredFence;
    int references = 0, releases = 0;
};

uint64_t propertyValue(const backend::AtomicRequest &request, uint32_t objectId,
                       uint32_t propertyId, bool *found = nullptr)
{
    if (found)
        *found = false;
    for (const backend::AtomicProperty &property : request.properties) {
        if (property.objectId == objectId && property.propertyId == propertyId) {
            if (found)
                *found = true;
            return property.value;
        }
    }
    return 0;
}

class DrmOutputTest : public PresentationProtocolTest
{
protected:
    virtual void addVrrProperties(Output::Config &) const { }
    virtual bool usesFifoBridge() const { return false; }
    std::unique_ptr<cutefish::display::FifoPacingBridge> fifoBridge;
    virtual void addTestPlanes(Output::Config &) const {}
    virtual void configureTestCursor(cutefish::testing::FakeDrmDevice &) const {}

    cutefish::testing::FakeDrmDevice device;
    ScopedFd gbmFd;
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> gbmDevice {nullptr,
                                                                          gbm_device_destroy};

    struct NativeTarget {
        EGLSurface eglSurface;
        std::shared_ptr<gbm_surface> surface;
    };

    // Keep native windows alive until all EGL targets and locked buffers retire.
    std::vector<NativeTarget> nativeTargets;
    base::Size acquiredSize;
    std::unique_ptr<render::EglRenderer> egl;
    std::unique_ptr<Output> drm;
    render::EglRenderTarget *initialTarget = nullptr;
    std::vector<base::Subscription> outputSubscriptions;
    Output::Config initialConfig;
    std::vector<Output::FlipEvent> events;
    std::function<bool(const cutefish::testing::FakeDrmDevice::Commit &)> accept;
    bool active = true;
    ScopedFd outFence;
    std::function<bool()> activeQuery;
    std::chrono::steady_clock::duration clockOffset {};
    std::optional<std::chrono::steady_clock::time_point> frozenClock;
    bool acquireFails = false;
    bool captureFifoImage = false; // mock a nonempty adapter ticket at prepare
    // The first pixel every acquired buffer must have; a grey, so the byte order does not matter.
    std::optional<uint8_t> checkPixel;
    // The first pixel of the last acquired buffer, red, green and blue, while asked for.
    bool recordPixel = false;
    std::array<uint8_t, 3> lastPixel {};
    // Pixel data keyed by the actual framebuffer selected by the test KMS device.
    uint32_t lastPixelFramebuffer = 0;
    std::map<uint32_t, std::array<uint8_t, 3>> framebufferPixels;
    int acquired = 0, released = 0, pacing = 0, prepared = 0;
    int targetsCreated = 0;
    double scale = 1;
    std::shared_ptr<ScanoutStorage> storage;
    base::Subscription repaintNeeded;

    void SetUp() override
    {
        PresentationProtocolTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        const char *devicePath = getenv("CUTEFISH_TEST_DRM_DEVICE");
        if (!devicePath || !*devicePath) {
            egl = render::EglRendererTestAccess::create();
        } else {
            gbmFd.reset(open(devicePath, O_RDWR | O_CLOEXEC));
            ASSERT_TRUE(gbmFd.isValid());
            gbmDevice.reset(gbm_create_device(gbmFd.get()));
            ASSERT_TRUE(gbmDevice);
            egl = render::EglRenderer::create(gbmDevice.get(), DRM_FORMAT_XRGB8888);
        }
        ASSERT_TRUE(egl);
        Output::Config config;
        config.name = "injected-kms";
        config.connectorId = 3;
        config.crtcId = 7;
        config.crtcIndex = 0;
        config.planeId = 10;
        config.mode.hdisplay = config.mode.vdisplay = 16;
        config.mode.htotal = config.mode.vtotal = 20;
        config.mode.clock = 30;
        config.crtcProperties.insert("MODE_ID", 20, 0);
        config.crtcProperties.insert("ACTIVE", 21, 0);
        config.crtcProperties.insert("OUT_FENCE_PTR", 23, 0);
        config.crtcProperties.insert("CTM", 24, 0);
        config.connectorProperties.insert("CRTC_ID", 22, 0);
        config.modes.push_back(config.mode);
        addVrrProperties(config);
        backend::DrmPlane primary;
        primary.id = 10;
        primary.type = DRM_PLANE_TYPE_PRIMARY;
        primary.possibleCrtcs = 1;
        uint32_t property = 1;
        for (const auto &name : Output::requiredPlaneProperties())
            primary.properties.insert(name, property++, 0);
        primary.formats[DRM_FORMAT_XRGB8888] = {DRM_FORMAT_MOD_LINEAR};
        primary.properties.insert("zpos", 100, 0);
        config.planes.push_back(primary);
        primary.id = 11;
        primary.type = DRM_PLANE_TYPE_OVERLAY;
        primary.properties.insert("zpos", 100, 1);
        config.planes.push_back(primary);
        addTestPlanes(config);
        for (auto &plane : config.planes)
            if (!plane.properties.id("type"))
                plane.properties.insert("type", 109, plane.type);
        initialConfig = config;
        for (const auto &plane : config.planes)
            device.currentPlanes.emplace(plane.id, plane.properties);
        device.maxCursor = {};
        configureTestCursor(device);
        device.commitFilter = [&](const auto &commit) {
            if (accept && !accept(commit))
                return false;
            if (outFence.isValid()) {
                for (const auto &property : commit.request.properties)
                    if (property.objectId == 7 && property.propertyId == 23)
                        *reinterpret_cast<int *>(property.value) = dup(outFence.get());
            }
            if (commit.userData) {
                EXPECT_FALSE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
                events.push_back(*static_cast<Output::FlipEvent *>(commit.userData));
            }
            return true;
        };
        drm = std::make_unique<Output>(
                &device, config,
                [&] {
                    return activeQuery ? activeQuery() : active;
                },
                true,
                [&] {
                    return frozenClock.value_or(std::chrono::steady_clock::now() + clockOffset);
                });
        auto target = createTarget({16, 16});
        ASSERT_TRUE(target);
        initialTarget = target.get();
        ASSERT_TRUE(drm->init(
                egl.get(), std::move(target),
                [&] {
                    return acquireBuffer();
                },
                [&](base::Size size) {
                    return createTarget(size);
                }));
        output.pixelSize = {16, 16};
        scene.setSize({16, 16});
        drm->presentationOutput = output.presentation;
        drm->presentationSubmitted = [&](const auto &submission) {
            compositor.abandonUnsubmittedPresentation(base::Rect(drm->size()), submission);
        };
        repaintNeeded = compositor.repaintNeeded.connect([output = drm->weakPtr()](bool decoration) {
            if (output)
                output->scheduleFrame(decoration ? Output::Reason::Decoration
                                                 : Output::Reason::Surface);
        });
        if (usesFifoBridge()) {
            fifoBridge = std::make_unique<cutefish::display::FifoPacingBridge>(compositor);
            fifoBridge->bind(*drm);
            fifoBridge->publish({{drm.get(), {"panel", {0, 0, 16, 16}, {16, 16},
                                             {0, 0, 16, 16}, 1.0, 0}}});
        }
        outputSubscriptions.push_back(drm->frameDiscarded.connect([&](uint64_t frame) {
            compositor.frameDiscarded(frame);
        }));
        drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t frame) {
            ++prepared;
            renderer.setOutputContext(
                    {output.name, base::Rect(drm->size()), drm->size(), 1, 0, frame});
            const auto lease = fifoBridge ? fifoBridge->imageLease(*drm, frame) : 0;
            compositor.updateTextures(renderer);
            if (fifoBridge)
                fifoBridge->imagePrepared(*drm, frame, lease);
            if (captureFifoImage && drm->fifoSelectionAvailable(frame))
                EXPECT_TRUE(drm->noteFifoSelection(frame));
            compositor.frameSubmitted(frame);
        });
        drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
            scene.render(renderer);
        });
        drm->setScanoutPlanner([&](const base::Size &size, size_t count) {
            return scene::proposeOverlays(*scene.root(), size, count, scale);
        });
        outputSubscriptions.push_back(drm->frameDrawn.connect([&](uint64_t frame, uint64_t) {
            compositor.frameDrawn(wayland::nowInMilliseconds(), frame);
        }));
        outputSubscriptions.push_back(drm->framePresented.connect([&](uint32_t, uint64_t) {
            ++pacing;
        }));
    }

    void TearDown() override
    {
        accept = {};
        repaintNeeded.reset();
        fifoBridge.reset();
        drm.reset();
        storage.reset();
        PresentationProtocolTest::TearDown();
        egl.reset();
        nativeTargets.clear();
    }

    std::unique_ptr<render::EglRenderTarget> createTarget(base::Size size)
    {
        ++targetsCreated;
        if (gbmDevice) {
            auto surface = std::shared_ptr<gbm_surface>(
                    gbm_surface_create(gbmDevice.get(), size.width(), size.height(),
                                       DRM_FORMAT_XRGB8888,
                                       GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT),
                    gbm_surface_destroy);
            if (!surface)
                return nullptr;
            auto target = egl->createTarget(surface.get(), size);
            if (target)
                nativeTargets.push_back({target->eglSurface(), std::move(surface)});
            return target;
        }
        const EGLint attributes[] = {EGL_WIDTH, size.width(), EGL_HEIGHT, size.height(), EGL_NONE};
        auto surface = eglCreatePbufferSurface(egl->eglDisplay(), egl->eglConfig(), attributes);
        if (surface == EGL_NO_SURFACE)
            return nullptr;
        return std::make_unique<render::EglRenderTarget>(egl->eglDisplay(), surface, nullptr, size);
    }

    std::unique_ptr<Output::CompositedBuffer> acquireBuffer()
    {
        if (acquireFails)
            return nullptr;
        const auto current = eglGetCurrentSurface(EGL_DRAW);
        EGLint width = 0, height = 0;
        if (!eglQuerySurface(egl->eglDisplay(), current, EGL_WIDTH, &width)
            || !eglQuerySurface(egl->eglDisplay(), current, EGL_HEIGHT, &height))
            return nullptr;
        auto buffer = std::make_unique<Output::CompositedBuffer>();
        std::shared_ptr<gbm_surface> surface;
        gbm_bo *front = nullptr;
        if (gbmDevice) {
            for (auto it = nativeTargets.rbegin(); it != nativeTargets.rend(); ++it) {
                if (it->eglSurface == current) {
                    surface = it->surface;
                    break;
                }
            }
            EXPECT_TRUE(surface);
            if (!surface)
                return nullptr;
            front = gbm_surface_lock_front_buffer(surface.get());
            EXPECT_NE(front, nullptr);
            if (!front)
                return nullptr;
            EXPECT_EQ(gbm_bo_get_width(front), uint32_t(width));
            EXPECT_EQ(gbm_bo_get_height(front), uint32_t(height));
        }
        buffer->release = [this, surface, front] {
            if (front)
                gbm_surface_release_buffer(surface.get(), front);
            ++released;
        };
        buffer->primary.framebufferId = 1000 + ++acquired;
        buffer->primary.format = DRM_FORMAT_XRGB8888;
        buffer->primary.modifier = DRM_FORMAT_MOD_LINEAR;
        buffer->primary.sourceRect = {0, 0, width, height};
        acquiredSize = {width, height};
        if (checkPixel || recordPixel) {
            unsigned char pixel[4] = {255, 255, 255, 0};
            if (front) {
                // After swap, the EGL back buffer no longer represents the submitted frame.
                uint32_t stride = 0;
                void *mapping = nullptr;
                auto *data = static_cast<unsigned char *>(
                        gbm_bo_map(front, 0, 0, 1, 1, GBM_BO_TRANSFER_READ, &stride, &mapping));
                EXPECT_NE(data, nullptr);
                if (data) {
                    std::copy_n(data, 4, pixel);
                    gbm_bo_unmap(front, mapping);
                }
            } else {
                glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
            }
            // XRGB8888 lies blue first in memory; glReadPixels gives red first.
            lastPixel = front ? std::array<uint8_t, 3> {pixel[2], pixel[1], pixel[0]}
                              : std::array<uint8_t, 3> {pixel[0], pixel[1], pixel[2]};
            lastPixelFramebuffer = buffer->primary.framebufferId;
            framebufferPixels.emplace(lastPixelFramebuffer, lastPixel);
            if (checkPixel) {
                EXPECT_EQ(pixel[0], *checkPixel);
                EXPECT_EQ(pixel[1], *checkPixel);
                EXPECT_EQ(pixel[2], *checkPixel);
            }
        }
        return buffer;
    }

    std::unique_ptr<Output> secondOutput(bool failTarget = false,
                                         backend::DrmDeviceApi *otherDevice = nullptr)
    {
        auto config = initialConfig;
        config.name = "injected-mst-sibling";
        if (!otherDevice) {
            config.connectorId = 4;
            config.crtcId = 8;
            config.crtcIndex = 1;
            config.planeId = 12;
            for (auto &plane : config.planes) {
                plane.id += 2;
                plane.possibleCrtcs = 2;
            }
        }
        auto *pinnedDevice = otherDevice ? otherDevice : &device;
        if (auto *fake = dynamic_cast<cutefish::testing::FakeDrmDevice *>(pinnedDevice))
            for (const auto &plane : config.planes)
                fake->currentPlanes.try_emplace(plane.id, plane.properties);
        auto result = std::make_unique<Output>(
                pinnedDevice, config,
                [&] {
                    return active;
                },
                true);
        auto target = createTarget({16, 16});
        if (!target
            || !result->init(
                    egl.get(), std::move(target),
                    [&] {
                        return acquireBuffer();
                    },
                    [this, failTarget](base::Size size) {
                        return failTarget ? std::unique_ptr<render::EglRenderTarget>()
                                          : createTarget(size);
                    }))
            return nullptr;
        return result;
    }

    bool waitEvents(size_t count)
    {
        return test::runUntil([&] { return events.size() >= count; }, std::chrono::milliseconds(3000));
    }

    Feedback &update()
    {
        auto &feedback = request();
        wl_surface_commit(surface);
        EXPECT_GE(roundtrip(), 0);
        return feedback;
    }

    void flip(size_t index, uint32_t sequence = 42)
    {
        ASSERT_LT(index, events.size());
        Output::dispatchPageFlip(events[index], 123, 456789, sequence);
        ASSERT_GE(roundtrip(), 0);
    }

    void nativeFlip(size_t index, uint32_t sequence = 42,
                    std::chrono::milliseconds stampOffset = {})
    {
        ASSERT_LT(index, events.size());
        const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                (std::chrono::steady_clock::now() + clockOffset + stampOffset).time_since_epoch());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(stamp);
        Output::dispatchPageFlip(events[index], uint32_t(seconds.count()),
                                 uint32_t((stamp - seconds).count()), sequence);
        ASSERT_GE(roundtrip(), 0);
    }

    void settleForModeReuse(uint32_t finalSequence = 42,
                            std::chrono::milliseconds stampOffset = {})
    {
        // One actual composited flip after the initial blocking modeset.
        // Later idle opportunities draw nothing once the forced frame settles.
        drm->setBeginFrameCallback([](double) { return render::FrameDemand::None; });
        ASSERT_TRUE(drm->enable());
        nativeFlip(0);
        drm->scheduleFrame();
        ASSERT_TRUE(waitEvents(2));
        nativeFlip(1, finalSequence, stampOffset);
        test::runFor(std::chrono::milliseconds(60));
        ASSERT_EQ(events.size(), 2u);
    }

    render::FrameDemand sceneDemand() const
    {
        const auto viewport = base::Rect(drm->size());
        if (scene.hasDamage({output.name, viewport, drm->size(), 1, 0, 0}))
            return render::FrameDemand::Draw;
        return compositor.frameDemand(viewport);
    }

    void settleRecoveryScene(const std::shared_ptr<std::vector<render::FrameDemand>> &observed)
    {
        drm->setDirectScanoutEnabled(false);
        drm->setBeginFrameCallback([this, observed](double timeMs) {
            compositor.frameStarted(timeMs);
            const auto demand = sceneDemand();
            observed->push_back(demand);
            return demand;
        });
        // No wp_presentation feedback can mask a callbacks-only/empty demand.
        wl_surface_commit(surface);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_TRUE(drm->enable());
        flip(0, 0);
        drm->scheduleFrame();
        ASSERT_TRUE(waitEvents(2));
        flip(1, 0); // fake unsynchronized output permits actual userspace queuing
        ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    }

    std::shared_ptr<compositor::Buffer> colorBuffer(uint8_t gray)
    {
        const auto pixels = solidRgba(base::Size(16, 16),
                                      std::array<uint8_t, 4> {gray, gray, gray, 255});
        const auto pool = testsupport::makePool(pixels.size());
        if (!pool || !pool->write(0, pixels.data(), pixels.size()))
            return nullptr;
        return pool->createBuffer({16, 16}, 0, 64, render::PixelFormat::Bgrx8888, nullptr);
    }

    void dispatchFlipAt(size_t index, render::OutputScheduler::Time when, uint32_t sequence)
    {
        ASSERT_LT(index, events.size());
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                when.time_since_epoch()).count();
        Output::dispatchPageFlip(events[index], uint32_t(micros / 1000000),
                                 uint32_t(micros % 1000000), sequence);
    }

    void flipAt(size_t index, render::OutputScheduler::Time when, uint32_t sequence)
    {
        ASSERT_NO_FATAL_FAILURE(dispatchFlipAt(index, when, sequence));
        ASSERT_GE(roundtrip(), 0);
    }

    render::OutputScheduler::Duration nativePeriod() const
    {
        return std::chrono::nanoseconds(int64_t(std::llround(1e9 / drm->refreshRate())));
    }

    // The first modeset's measured flip moves the original free-running grid
    // relative to a regular frame already pending. Place that frame's aimed
    // deadline in the first half of the new measured refresh, where the real
    // scheduler permits preparation behind it without a second KMS commit.
    void establishFifoClockWithAnEarlierPendingImage(render::OutputScheduler::Time &aimed,
                                                   Output *owned = nullptr)
    {
        Output &native = owned ? *owned : *drm;
        const auto period = std::chrono::nanoseconds(int64_t(std::llround(1e9 / native.refreshRate())));
        frozenClock = render::OutputScheduler::Clock::now();
        native.setFlipTimeout(std::chrono::seconds(5));
        uint64_t lastAim = 0;
        auto draw = native.frameDrawn.connect([&](uint64_t, uint64_t time) { lastAim = time; });
        update();
        ASSERT_TRUE(native.enable());
        ASSERT_EQ(events.size(), 1u);
        ASSERT_FALSE(native.fifoPacingAvailable());
        *frozenClock += period;
        update();
        native.scheduleFrame();
        ASSERT_TRUE(waitEvents(2));
        ASSERT_NE(lastAim, 0u);
        aimed = render::OutputScheduler::Time(std::chrono::nanoseconds(lastAim));
        // Deliberately miss the modeset's aimed refresh by 9/16 P, so
        // its late budget becomes 2/3 P. The pending image's aim is 7/16 P
        // after the measured slot, inside the scheduler's half-period
        // overlap window. Its new draw point is aim - 5/48 P; now (aim -
        // 1/32 P) is past that draw point but still before the prior flip.
        // A quarter-period shift would wake before the real draw point.
        *frozenClock = aimed - period / 32;
        flipAt(0, aimed - period * 7 / 16, 42);
        ASSERT_TRUE(native.fifoPacingAvailable());
    }

    void promote()
    {
        storage = std::make_shared<ScanoutStorage>();
        compositor.surfaces().front()->node()->setScanoutBuffer(storage);
    }
};

// The real compositor owns SHM attachments and barrier state; only the
// final KMS device and its event clock are supplied by the fixture.
class DrmFifoBridgeTest : public DrmOutputTest
{
protected:
    bool usesFifoBridge() const override { return true; }

    render::OutputScheduler::Time aimed;
    std::shared_ptr<compositor::Buffer> a, b;
    compositor::Surface *model = nullptr;

    void start()
    {
        // Selecting the composition-only path is itself a forced redraw.
        // Do it before enabling the output, not in the clean idle interval.
        drm->setDirectScanoutEnabled(false);
        ASSERT_NO_FATAL_FAILURE(establishFifoClockWithAnEarlierPendingImage(aimed));
        drm->setBeginFrameCallback([this](double time) {
            compositor.frameStarted(time);
            return sceneDemand();
        });
        model = compositor.surfaces().front();
        ASSERT_TRUE(compositor.fifoPacerFor(model));
    }

    void queueBarrierImage()
    {
        ASSERT_NO_FATAL_FAILURE(start());
        a = colorBuffer(71);
        b = colorBuffer(173);
        ASSERT_TRUE(a);
        ASSERT_TRUE(b);
        recordPixel = true;
        const auto before = prepared;
        model->attach(a, {});
        model->damage(base::Rect(drm->size()));
        model->requestFifoBarrier();
        ASSERT_TRUE(model->commit());
        model->attach(b, {});
        model->damage(base::Rect(drm->size()));
        model->requestFifoWait();
        ASSERT_TRUE(model->commit());
        ASSERT_EQ(model->buffer(), a);
        ASSERT_EQ(model->heldCommitCount(), 1u);
        ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
        ASSERT_EQ(events.size(), 2u); // A is painted but only queued
        ASSERT_EQ(lastPixel, (std::array<uint8_t, 3> {71, 71, 71}));
        ASSERT_TRUE(compositor.hasFifoBarriers());
        ASSERT_EQ(model->buffer(), a);
        ASSERT_EQ(model->heldCommitCount(), 1u);
    }

    void retirePriorImage()
    {
        *frozenClock = aimed + std::chrono::milliseconds(1);
        flipAt(1, aimed, 43);
    }
};

TEST_F(DrmFifoBridgeTest, ActualAcceptedQueuedShmImageReleasesOnlyItsWaitingCommit)
{
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    size_t releases = 0;
    auto acceptance = drm->fifoImageAccepted.connect([&](uint64_t g) {
        ++releases;
        ASSERT_EQ(events.size(), 3u);
        EXPECT_EQ(g, events.back().frame);
    });
    ASSERT_NO_FATAL_FAILURE(retirePriorImage());
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(releases, 1u);
    EXPECT_FALSE(compositor.hasFifoBarriers());
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), b); // A need not have flipped yet; its slot is truly accepted.
}

TEST_F(DrmFifoBridgeTest, PlausibleFuturePhaseRetainsQueuedImageAndExistingFifoClock)
{
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    ASSERT_TRUE(drm->fifoPacingAvailable());
    const auto oldPacing = pacing;
    const auto oldReleased = released;
    unsigned accepted = 0;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t generation) {
        ++accepted;
        EXPECT_EQ(generation, events.back().frame);
    });

    *frozenClock = aimed + std::chrono::milliseconds(1);
    const auto phase = std::chrono::floor<std::chrono::microseconds>(
            *frozenClock + std::chrono::milliseconds(1));
    // This mode's complete vertical blank is about 2.67 ms.
    // Dispatch synchronously with the injected clock frozen, without
    // pumping a real timerfd before advancing it to the expected deadline.
    dispatchFlipAt(1, phase, 43);
    dispatchFlipAt(1, *frozenClock, 99); // duplicate cannot replace the original phase.
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(released, oldReleased);
    EXPECT_EQ(accepted, 0u);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    EXPECT_EQ(model->heldCommitCount(), 1u);

    *frozenClock = phase;
    ASSERT_TRUE(test::runUntil([&] { return accepted == 1 && pacing == oldPacing + 1; }));
    EXPECT_EQ(events.size(), 3u);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }));
    EXPECT_EQ(model->buffer(), b);
    *frozenClock += nativePeriod();
    flipAt(2, *frozenClock, 44);
}

TEST_F(DrmFifoBridgeTest, FuturePendingStampCannotAcquireQueuedFifoLatchAfterObserverAdvancesClock)
{
    bool attached = false, callbackRan = false;
    auto participant = std::make_shared<render::PresentationContent>();
    participant->add([&](const auto &result) {
        EXPECT_FALSE(result.valid()); // Never claim a gross future presentation.
        callbackRan = true;
        // Advancing the clock in the discard observer cannot repair the
        // original untrusted receipt or establish a FIFO clock.
        *frozenClock += nativePeriod() * 4;
    });
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        scene.render(renderer);
        if (events.size() == 1 && !std::exchange(attached, true))
            renderer.presentationSubmission->add(participant, false);
    });
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    ASSERT_TRUE(attached); // feedback belongs to actual earlier pending image, not queued A
    ASSERT_TRUE(drm->fifoPacingAvailable());
    const auto oldPacing = pacing;
    const auto oldCompletions = statCounter(*drm, "unique-completions");
    unsigned accepted = 0, idle = 0;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto slot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    *frozenClock = aimed + std::chrono::milliseconds(1);
    const auto future = *frozenClock + nativePeriod();
    flipAt(1, future, 43);
    ASSERT_TRUE(callbackRan);
    ASSERT_GT(*frozenClock, future);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(pacing, oldPacing); // No presentation signal for an untrusted phase.
    EXPECT_EQ(statCounter(*drm, "unique-completions"), oldCompletions + 1); // Real receipt.
    EXPECT_EQ(events.size(), 3u); // queued A really entered the native slot
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_FALSE(compositor.fifoPacerFor(model));
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), b); // progress by actual public clock withdrawal, not a latch
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);
    drm->setRenderCallback({});
}

TEST_F(DrmFifoBridgeTest, RejectedQueuedImageRetriesAndNeverUsesIdleAsAnImageLatch)
{
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    unsigned rejected = 0, idle = 0, latched = 0;
    auto idleSlot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    auto actual = drm->fifoImageAccepted.connect([&](uint64_t) { ++latched; });
    accept = [&](const auto &commit) {
        if (commit.userData && !rejected) {
            ++rejected;
            return false;
        }
        return true;
    };
    const int initial = prepared;
    ASSERT_NO_FATAL_FAILURE(retirePriorImage());
    ASSERT_EQ(rejected, 1u);
    ASSERT_EQ(events.size(), 2u);
    ASSERT_EQ(model->buffer(), a);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    EXPECT_TRUE(compositor.hasFifoBarriers());
    EXPECT_EQ(latched, 0u);
    *frozenClock += nativePeriod() * 6;
    ASSERT_TRUE(waitEvents(3)); // actual retry, no client commit or further surface damage
    EXPECT_GT(prepared, initial);
    EXPECT_EQ(latched, 1u);
    EXPECT_EQ(idle, 0u);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {71, 71, 71}));
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), b);
    accept = {};
}

TEST_F(DrmFifoBridgeTest, QueuedShmImageSurvivesRejectedModeTestAndLatchesAfterTransaction)
{
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    unsigned idle = 0, accepted = 0;
    auto idleSlot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    auto actual = drm->fifoImageAccepted.connect([&](uint64_t frame) {
        ++accepted;
        ASSERT_EQ(events.size(), 3u);
        EXPECT_EQ(frame, events.back().frame);
    });
    const auto painted = prepared;
    const auto beforeTest = device.realCommitCount();
    const uint32_t queuedFramebuffer = lastPixelFramebuffer;
    ASSERT_TRUE(framebufferPixels.contains(queuedFramebuffer));
    ASSERT_EQ(framebufferPixels.at(queuedFramebuffer), (std::array<uint8_t, 3> {71, 71, 71}));
    const auto primaryFramebuffer = [&] {
        return device.planeProperties(initialConfig.planeId).value("FB_ID");
    };
    EXPECT_NE(primaryFramebuffer(), queuedFramebuffer);
    bool nested = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            return true;
        if (!std::exchange(nested, true)) {
            retirePriorImage(); // Retain the actual receipt until native configuration settles.
            EXPECT_EQ(events.size(), 2u);
            EXPECT_EQ(model->heldCommitCount(), 1u);
            EXPECT_EQ(accepted, 0u);
            EXPECT_NE(primaryFramebuffer(), queuedFramebuffer);
        }
        return false;
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, true));
    ASSERT_TRUE(nested);
    // No native configuration was accepted. Once its guard is down,
    // draining the real predecessor receipt may submit the original queued
    // image A, using its existing pixels and FIFO ticket. It must not
    // discard or repaint that image merely because the TEST_ONLY failed.
    ASSERT_EQ(events.size(), 3u);
    ASSERT_EQ(model->buffer(), a);
    EXPECT_EQ(model->heldCommitCount(), 1u); // Held commit drains outside the native callback.
    EXPECT_EQ(prepared, painted);
    // TEST_ONLY acquired its own black modeset target, overwriting lastPixel.
    // The actual KMS commit must instead use A's original, sampled framebuffer.
    EXPECT_NE(lastPixelFramebuffer, queuedFramebuffer);
    EXPECT_EQ(device.realCommitCount(), beforeTest + 1);
    const auto actualFramebuffer = primaryFramebuffer();
    ASSERT_EQ(actualFramebuffer, queuedFramebuffer);
    ASSERT_TRUE(framebufferPixels.contains(actualFramebuffer));
    EXPECT_EQ(framebufferPixels.at(actualFramebuffer), (std::array<uint8_t, 3> {71, 71, 71}));
    EXPECT_EQ(accepted, 1u);
    EXPECT_EQ(idle, 0u);
    EXPECT_FALSE(compositor.hasFifoBarriers());
    accept = {};
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), b);
}

TEST_F(DrmFifoBridgeTest, CleanShmBarrierSelectsOnceWithoutPreparingOrPresentingAnImage)
{
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_NO_FATAL_FAILURE(retirePriorImage());
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    const auto original = model->buffer();
    const size_t real = events.size();
    const auto pre = prepared, presented = pacing;
    unsigned idle = 0, images = 0, callbacks = 0;
    auto idleSlot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    auto actual = drm->fifoImageAccepted.connect([&](uint64_t) { ++images; });
    auto regular = drm->frameCallbacksDue.connect([&] { ++callbacks; });
    model->requestFifoBarrier();
    ASSERT_TRUE(model->commit());
    model->requestFifoWait();
    ASSERT_TRUE(model->commit());
    ASSERT_EQ(model->heldCommitCount(), 1u);
    *frozenClock += nativePeriod() * 3;
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), original);
    EXPECT_EQ(idle, 1u);
    EXPECT_EQ(images, 0u);
    EXPECT_EQ(callbacks, 0u);
    EXPECT_EQ(events.size(), real);
    EXPECT_EQ(prepared, pre);
    EXPECT_EQ(pacing, presented);
}

TEST_F(DrmFifoBridgeTest, NewIncarnationRejectsOldQueuedTicketAndWithdrawalUnblocks)
{
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    const auto old = compositor.fifoPacerFor(model);
    // The connector name is unchanged. A different mapping is a different
    // pacing incarnation, not permission to accept the old selected image.
    fifoBridge->publish({{drm.get(), {"panel", {0, 0, 16, 16}, {16, 16},
                                      {0, 0, 16, 16}, 1.25, 0}}});
    const auto replacement = compositor.fifoPacerFor(model);
    ASSERT_TRUE(old && replacement && old != replacement);
    unsigned accepted = 0;
    auto actual = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    ASSERT_NO_FATAL_FAILURE(retirePriorImage());
    ASSERT_EQ(events.size(), 3u); // accepted native old image, not a new-incarnation latch
    EXPECT_EQ(accepted, 0u);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    EXPECT_EQ(model->buffer(), a);
    fifoBridge->publish({});
    EXPECT_FALSE(compositor.fifoPacerFor(model));
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), b);
    EXPECT_EQ(accepted, 0u);
}

// Real generated client requests over the existing socketpair. The registry
// sees only the live production bridge's selected fixed-refresh DRM route.
class DrmFifoWireTest : public DrmFifoBridgeTest
{
protected:
    std::unique_ptr<wayland::FifoRegistry> advertisement;
    wl_registry *watch = nullptr;
    wp_fifo_manager_v1 *fifoManager = nullptr;
    wp_fifo_v1 *fifo = nullptr;
    uint32_t name = 0;
    unsigned announcements = 0, removals = 0;
    std::vector<wl_buffer *> wireBuffers;

    void SetUp() override
    {
        DrmFifoBridgeTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        advertisement = std::make_unique<wayland::FifoRegistry>(server, compositor);
        watch = wl_display_get_registry(client);
        ASSERT_TRUE(watch);
        static const wl_registry_listener listener = {
            [](void *p, wl_registry *, uint32_t id, const char *interface, uint32_t version) {
                auto &test = *static_cast<DrmFifoWireTest *>(p);
                if (!std::strcmp(interface, wp_fifo_manager_v1_interface.name)) {
                    ++test.announcements;
                    test.name = id;
                    EXPECT_EQ(version, 1u);
                }
            },
            [](void *p, wl_registry *, uint32_t id) {
                auto &test = *static_cast<DrmFifoWireTest *>(p);
                if (id == test.name)
                    ++test.removals;
            },
        };
        ASSERT_EQ(wl_registry_add_listener(watch, &listener, this), 0);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(announcements, 0u); // output exists, no actual clock proof
    }

    void bindAfterMeasuredFlip()
    {
        ASSERT_NO_FATAL_FAILURE(start());
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(announcements, 1u);
        ASSERT_NE(name, 0u);
        fifoManager = static_cast<wp_fifo_manager_v1 *>(
                wl_registry_bind(watch, name, &wp_fifo_manager_v1_interface, 1));
        ASSERT_TRUE(fifoManager);
        fifo = wp_fifo_manager_v1_get_fifo(fifoManager, surface);
        ASSERT_TRUE(fifo);
        ASSERT_GE(roundtrip(), 0);
    }

    wl_buffer *makeWireBuffer(uint8_t grey)
    {
        std::array<uint32_t, 16 * 16> pixels;
        pixels.fill(0xff000000u | uint32_t(grey) * 0x010101u);
        ScopedFd fd(testsupport::makeMemfd(sizeof(pixels)));
        if (!fd.isValid() || pwrite(fd.get(), pixels.data(), sizeof(pixels), 0) != sizeof(pixels))
            return nullptr;
        auto *pool = wl_shm_create_pool(shm, fd.get(), sizeof(pixels));
        if (!pool)
            return nullptr;
        auto *wire = wl_shm_pool_create_buffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        if (wire)
            wireBuffers.push_back(wire);
        return wire;
    }

    void commitWaitPair()
    {
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_commit(surface);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(surface);
        ASSERT_GE(roundtrip(), 0);
    }

    void TearDown() override
    {
        if (fifo)
            wp_fifo_v1_destroy(fifo);
        if (fifoManager)
            wp_fifo_manager_v1_destroy(fifoManager);
        for (auto *wire : wireBuffers)
            wl_buffer_destroy(wire);
        if (watch)
            wl_registry_destroy(watch);
        advertisement.reset();
        DrmFifoBridgeTest::TearDown();
    }
};

TEST_F(DrmFifoWireTest, FutureFirstStampCannotAdvertiseFifoAfterPresentationObserverAdvancesClock)
{
    frozenClock = render::OutputScheduler::Clock::now();
    auto *surfaceModel = compositor.surfaces().front();
    bool callbackRan = false;
    surfaceModel->requestPresentationCallback([&](const auto &result) {
        EXPECT_FALSE(result.valid()); // No future hardware feedback.
        callbackRan = true;
        *frozenClock += nativePeriod() * 4;
    });
    ASSERT_TRUE(surfaceModel->commit());
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 1u);
    unsigned accepted = 0, idle = 0;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto slot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    const auto future = *frozenClock + nativePeriod();
    flipAt(0, future, 42);
    ASSERT_TRUE(callbackRan);
    ASSERT_GT(*frozenClock, future);
    EXPECT_EQ(pacing, 0); // Real receipt is not a proven presentation phase.
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_FALSE(compositor.hasProvenFifoPacing());
    EXPECT_EQ(announcements, 0u); // neither stale clock proof nor registry announcement
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);

    // A later real in-range event can still establish the ordinary route.
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    EXPECT_TRUE(compositor.hasProvenFifoPacing());
    EXPECT_EQ(announcements, 1u);
    EXPECT_EQ(removals, 0u);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);
}

TEST_F(DrmFifoWireTest, WireShmWaitsForRealAcceptanceNotQueuedPainting)
{
    ASSERT_NO_FATAL_FAILURE(bindAfterMeasuredFlip());
    auto *first = makeWireBuffer(71);
    auto *next = makeWireBuffer(173);
    ASSERT_TRUE(first && next);
    const auto before = prepared;
    recordPixel = true;
    wl_surface_attach(surface, first, 0, 0);
    wl_surface_damage(surface, 0, 0, 16, 16);
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    const auto firstModel = model->buffer();
    ASSERT_TRUE(firstModel);
    wl_surface_attach(surface, next, 0, 0);
    wl_surface_damage(surface, 0, 0, 16, 16);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {71, 71, 71}));
    EXPECT_EQ(model->buffer(), firstModel);
    EXPECT_EQ(model->heldCommitCount(), 1u);
    unsigned latched = 0;
    auto acceptance = drm->fifoImageAccepted.connect([&](uint64_t) { ++latched; });
    ASSERT_NO_FATAL_FAILURE(retirePriorImage());
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(latched, 1u);
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_NE(model->buffer(), firstModel);
    EXPECT_EQ(announcements, 1u);
    EXPECT_EQ(removals, 0u);
}

TEST_F(DrmFifoWireTest, BlankingReleasesWaitWithoutRemovingGlobalOrFakingALatch)
{
    ASSERT_NO_FATAL_FAILURE(bindAfterMeasuredFlip());
    ASSERT_NO_FATAL_FAILURE(commitWaitPair());
    ASSERT_EQ(model->heldCommitCount(), 1u);
    unsigned accepted = 0, idle = 0;
    auto a = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto i = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_FALSE(drm->isEnabled());
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    ASSERT_NO_FATAL_FAILURE(commitWaitPair()); // existing object is still usable
    EXPECT_FALSE(compositor.hasFifoBarriers());
    EXPECT_EQ(model->heldCommitCount(), 0u);
    EXPECT_EQ(announcements, 1u);
    EXPECT_EQ(removals, 0u);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);
}

TEST_F(DrmFifoWireTest, MovingOffscreenReleasesWireWaitWithoutAnOutputLatch)
{
    ASSERT_NO_FATAL_FAILURE(bindAfterMeasuredFlip());
    ASSERT_NO_FATAL_FAILURE(commitWaitPair());
    ASSERT_EQ(model->heldCommitCount(), 1u);
    unsigned accepted = 0, idle = 0;
    auto a = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto i = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    const auto committed = events.size();
    model->setPosition({32, 0});
    compositor.takeMovedSurfaces();
    ASSERT_FALSE(compositor.fifoPacerFor(model));
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    ASSERT_NO_FATAL_FAILURE(commitWaitPair());
    EXPECT_EQ(model->heldCommitCount(), 0u);
    EXPECT_EQ(events.size(), committed);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);
    EXPECT_EQ(announcements, 1u);
    EXPECT_EQ(removals, 0u);
}

class DrmFifoVrrTransitionTest : public DrmFifoWireTest
{
protected:
    void addVrrProperties(Output::Config &config) const override
    {
        config.crtcProperties.insert("VRR_ENABLED", 25, 1);
        config.connectorProperties.insert("vrr_capable", 26, 1);
    }
    void addTestPlanes(Output::Config &config) const override
    {
        auto cursor = config.planes.front();
        cursor.id = 13;
        cursor.type = DRM_PLANE_TYPE_CURSOR;
        config.planes.push_back(cursor);
    }
};

TEST_F(DrmFifoVrrTransitionTest, RetiredPublicRouteReleasesWireWaitButPrivateReplacementNeverLatches)
{
    ASSERT_NO_FATAL_FAILURE(bindAfterMeasuredFlip());
    ASSERT_TRUE(drm->permitsFifoRoute());
    ASSERT_TRUE(compositor.hasProvenFifoPacing());
    ASSERT_NO_FATAL_FAILURE(commitWaitPair());
    ASSERT_EQ(model->heldCommitCount(), 1u);
    unsigned accepted = 0, idle = 0, privateProofs = 0;
    auto publicImage = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto publicIdle = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    const size_t oldEvent = events.size() - 1;
    const size_t writes = device.realCommitCount();
    // Actual public native retirement, not a private/idle image latch.
    ASSERT_TRUE(drm->retireForReprobe(true, false));
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_FALSE(compositor.fifoPacerFor(model));
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));

    auto replacement = secondOutput(false, &device); // newly discovered fake native route
    ASSERT_TRUE(replacement);
    auto *native = replacement.get();
    native->setExperimentalVrr(true);
    native->setVrrRouteQuery([] { return false; }, true);
    ASSERT_FALSE(native->permitsFifoRoute());
    fifoBridge->bind(*native);
    // Deliberately offer a private route to the production bridge: it still
    // cannot supply a public owner, even after measured native Fixed flips.
    fifoBridge->publish({{native, {"panel", {0, 0, 16, 16}, {16, 16},
                                    {0, 0, 16, 16}, 1.0, 0}}});
    auto privateImage = native->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto privateIdle = native->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    auto proof = native->fifoPacingAvailabilityChanged.connect([&] { ++privateProofs; });
    native->setBeginFrameCallback([](double) { return render::FrameDemand::Draw; });
    native->setPrepareCallback([&](render::Renderer &renderer, uint64_t generation) {
        EXPECT_FALSE(native->fifoSelectionAvailable(generation));
        EXPECT_EQ(fifoBridge->imageLease(*native, generation), 0u);
        EXPECT_FALSE(native->noteFifoSelection(generation));
        renderer.setOutputContext({output.name, base::Rect(native->size()), native->size(), 1, 0,
                                   generation});
    });
    native->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
    });
    ASSERT_TRUE(native->enable());
    ASSERT_EQ(events.back().fifoClockEpoch, 0u);
    nativeFlip(events.size() - 1, 100);
    const auto count = events.size();
    native->scheduleFrame();
    ASSERT_TRUE(waitEvents(count + 1));
    ASSERT_EQ(events.back().fifoClockEpoch, 0u);
    nativeFlip(count, 101);
    EXPECT_FALSE(native->fifoPacingAvailable());
    EXPECT_FALSE(compositor.fifoPacerFor(model));
    // A stale actual old-public cookie cannot lend a clock to the replacement.
    flipAt(oldEvent, *frozenClock, 43);
    ASSERT_NO_FATAL_FAILURE(commitWaitPair()); // still-valid previously bound wire object
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_FALSE(compositor.hasFifoBarriers());
    EXPECT_TRUE(compositor.hasProvenFifoPacing()); // sticky discovery, not current proof
    EXPECT_EQ(announcements, 1u);
    EXPECT_EQ(removals, 0u);
    EXPECT_EQ(privateProofs, 0u);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);
    native->setBeginFrameCallback([](double) { return render::FrameDemand::None; });
    const auto before = events.size();
    native->requestFifoOpportunity();
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), before);
    EXPECT_TRUE(native->retireForReprobe(true, false));
}

// Unlike the FIFO slot fixtures, this one never freezes or offsets the
// compositor clock: eligibility and the test's native-submit observation use
// actual CLOCK_MONOTONIC independently of every scheduler estimate.
class DrmCommitTimingWireTest : public DrmOutputTest
{
protected:
    using Timestamp = compositor::CommitTimestamp;
    bool usesFifoBridge() const override { return true; }
    std::unique_ptr<wayland::CommitTimingRegistry> timingRegistry;
    wl_registry *timingWatch = nullptr;
    wp_commit_timing_manager_v1 *timingManager = nullptr;
    wp_commit_timer_v1 *timer = nullptr;
    uint32_t timingName = 0;
    std::vector<wl_buffer *> buffers;
    compositor::Surface *model = nullptr;

    void SetUp() override
    {
        DrmOutputTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_EQ(clockId, uint32_t(CLOCK_MONOTONIC));
        timingRegistry = std::make_unique<wayland::CommitTimingRegistry>(server, compositor, true);
        ASSERT_TRUE(timingRegistry->available());
        timingWatch = wl_display_get_registry(client);
        static const wl_registry_listener listener = {
            [](void *p, wl_registry *, uint32_t name, const char *interface, uint32_t version) {
                auto &test = *static_cast<DrmCommitTimingWireTest *>(p);
                if (!strcmp(interface, wp_commit_timing_manager_v1_interface.name)) {
                    test.timingName = name;
                    EXPECT_EQ(version, 1u);
                }
            },
            [](void *, wl_registry *, uint32_t) {}
        };
        ASSERT_EQ(wl_registry_add_listener(timingWatch, &listener, this), 0);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_NE(timingName, 0u);
        timingManager = static_cast<wp_commit_timing_manager_v1 *>(
                wl_registry_bind(timingWatch, timingName, &wp_commit_timing_manager_v1_interface, 1));
        timer = wp_commit_timing_manager_v1_get_timer(timingManager, surface);
        ASSERT_TRUE(timer);
        ASSERT_GE(roundtrip(), 0);
        model = compositor.surfaces().front();
        drm->setDirectScanoutEnabled(false);
        drm->setBeginFrameCallback([this](double time) {
            compositor.frameStarted(time);
            return sceneDemand();
        });
        ASSERT_NO_FATAL_FAILURE(attachGrey(71));
        recordPixel = true;
        wl_surface_commit(surface);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_TRUE(drm->enable());
        nativeFlip(0, 42);
        drm->warmUp();
        ASSERT_TRUE(waitEvents(2));
        nativeFlip(1, 43);
        test::runFor(std::chrono::milliseconds(30));
        ASSERT_EQ(events.size(), 2u);
        ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
        ASSERT_EQ(lastPixel, (std::array<uint8_t, 3> {71, 71, 71}));
    }

    void attachGrey(uint8_t grey)
    {
        std::array<uint32_t, 16 * 16> pixels;
        pixels.fill(0xff000000u | uint32_t(grey) * 0x010101u);
        ScopedFd fd(testsupport::makeMemfd(sizeof(pixels)));
        ASSERT_TRUE(fd.isValid());
        ASSERT_EQ(pwrite(fd.get(), pixels.data(), sizeof(pixels), 0), ssize_t(sizeof(pixels)));
        auto *pool = wl_shm_create_pool(shm, fd.get(), sizeof(pixels));
        ASSERT_TRUE(pool);
        auto *wire = wl_shm_pool_create_buffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        ASSERT_TRUE(wire);
        buffers.push_back(wire);
        wl_surface_attach(surface, wire, 0, 0);
        wl_surface_damage(surface, 0, 0, 16, 16);
    }

    Timestamp future(unsigned milliseconds = 600)
    {
        const auto now = Timestamp::now().value();
        const uint64_t nanos = uint64_t(now.nanos) + uint64_t(milliseconds) * 1000000;
        return {now.seconds + nanos / 1000000000, uint32_t(nanos % 1000000000)};
    }

    void setTime(Timestamp target)
    {
        wp_commit_timer_v1_set_timestamp(timer, uint32_t(target.seconds >> 32),
                                        uint32_t(target.seconds), target.nanos);
    }

    void TearDown() override
    {
        if (timer)
            wp_commit_timer_v1_destroy(timer);
        if (timingManager)
            wp_commit_timing_manager_v1_destroy(timingManager);
        for (auto *wire : buffers)
            wl_buffer_destroy(wire);
        if (timingWatch)
            wl_registry_destroy(timingWatch);
        timingRegistry.reset();
        DrmOutputTest::TearDown();
    }
};

TEST_F(DrmCommitTimingWireTest, IndependentEarlyRepaintStillShowsOldPixelsThenDueImageReallySubmits)
{
    const auto previous = model->buffer();
    const auto before = prepared;
    ASSERT_NO_FATAL_FAILURE(attachGrey(173));
    const auto target = future();
    setTime(target);
    auto &feedback = request();
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_EQ(model->buffer(), previous);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    test::runFor(std::chrono::milliseconds(30));
    ASSERT_LT(Timestamp::now().value(), target);
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(prepared, before);

    drm->warmUp(); // other demand before the target must see only A
    ASSERT_TRUE(waitEvents(3));
    ASSERT_LT(Timestamp::now().value(), target);
    EXPECT_EQ(model->buffer(), previous);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {71, 71, 71}));
    EXPECT_TRUE(feedback.events.empty());
    nativeFlip(2, 44);

    std::optional<Timestamp> actualSubmit;
    accept = [&](const auto &commit) {
        if (commit.userData && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && lastPixel == std::array<uint8_t, 3> {173, 173, 173})
            actualSubmit = Timestamp::now();
        return true;
    };
    ASSERT_TRUE(waitEvents(4));
    accept = {};
    ASSERT_TRUE(actualSubmit);
    EXPECT_GE(*actualSubmit, target);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {173, 173, 173}));
    EXPECT_NE(model->buffer(), previous);
    EXPECT_EQ(model->heldCommitCount(), 0u);
    EXPECT_TRUE(feedback.events.empty()); // the fake kernel accepted, not presented
    nativeFlip(3, 45);
    ASSERT_FALSE(feedback.events.empty());
    EXPECT_EQ(feedback.events.back(), 'p');
    const Timestamp reported {(uint64_t(feedback.secondsHi) << 32) | feedback.secondsLo,
                               feedback.ns};
    EXPECT_GE(reported, target);
}

TEST_F(DrmCommitTimingWireTest, BlankingAndFifoPacingLossCannotReleaseTheTimestamp)
{
    ASSERT_TRUE(compositor.fifoPacerFor(model));
    const auto previous = model->buffer();
    model->requestFifoBarrier();
    ASSERT_TRUE(model->commit());
    ASSERT_NO_FATAL_FAILURE(attachGrey(173));
    const auto target = future();
    setTime(target);
    model->requestFifoWait();
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    // The explicit Wayland roundtrip does not dispatch the base-loop FIFO
    // wakeup; this is an outstanding barrier when DPMS withdraws the route.
    ASSERT_TRUE(compositor.hasFifoBarriers());
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_FALSE(drm->isEnabled());
    const auto blanked = events.size();
    test::runFor(std::chrono::milliseconds(40));
    ASSERT_LT(Timestamp::now().value(), target);
    EXPECT_EQ(model->buffer(), previous);
    EXPECT_EQ(model->heldCommitCount(), 1u);
    EXPECT_FALSE(compositor.hasFifoBarriers());
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; },
                               std::chrono::seconds(2)));
    EXPECT_GE(Timestamp::now().value(), target);
    EXPECT_NE(model->buffer(), previous);
    EXPECT_EQ(events.size(), blanked); // due while Off is memory only
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    ASSERT_TRUE(drm->isEnabled());
    // The blocking modeset may carry old/black content; the actual forced
    // scene image which follows it must render the eligible update.
    ASSERT_TRUE(waitEvents(blanked + 1));
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {173, 173, 173}));
    nativeFlip(blanked, 46);
}

class DrmVrrTimingWireTest : public DrmCommitTimingWireTest
{
protected:
    void addVrrProperties(Output::Config &config) const override
    {
        config.crtcProperties.insert("VRR_ENABLED", 25, 1);
        config.connectorProperties.insert("vrr_capable", 26, 1);
    }

    void addTestPlanes(Output::Config &config) const override
    {
        auto cursor = config.planes.front();
        cursor.id = 13;
        cursor.type = DRM_PLANE_TYPE_CURSOR;
        config.planes.push_back(cursor);
    }
};

TEST_F(DrmVrrTimingWireTest, RetiringTheFixedPublicRouteReleasesFifoButNotCommitTime)
{
    ASSERT_TRUE(drm->permitsFifoRoute());
    ASSERT_TRUE(compositor.fifoPacerFor(model));
    const auto previous = model->buffer();
    model->requestFifoBarrier();
    ASSERT_TRUE(model->commit());
    ASSERT_NO_FATAL_FAILURE(attachGrey(173));
    const auto target = future();
    setTime(target);
    model->requestFifoWait();
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(compositor.hasFifoBarriers());

    const auto oldEvents = events.size();
    const size_t writes = device.realCommitCount();
    // The adaptive policy's replacement path retires the old public native
    // route. FIFO forward progress is legitimate, but a presentation-clock
    // constraint is not a route lease and must survive the withdrawal.
    ASSERT_TRUE(drm->retireForReprobe(true, false));
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_TRUE(timingRegistry->available()); // clock global is not a FIFO route lease
    ASSERT_TRUE(test::runUntil([&] { return !compositor.hasFifoBarriers(); },
                               std::chrono::seconds(2)));
    ASSERT_LT(Timestamp::now().value(), target);
    EXPECT_EQ(model->buffer(), previous);
    EXPECT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; },
                               std::chrono::seconds(2)));
    EXPECT_GE(Timestamp::now().value(), target);
    EXPECT_NE(model->buffer(), previous);
    EXPECT_EQ(events.size(), oldEvents); // no new native image on the retired route
    EXPECT_EQ(device.realCommitCount(), writes + 1);
}

TEST_F(DrmOutputTest, RuntimeLogicalOnlyPublicationCannotAcceptAQueuedOldMappingTicket)
{
    struct IsolatedSeat final : backend::Session {
        std::string seatName() const override { return "seat0"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } injectedSeat;
    backend::DrmBackend native(&injectedSeat); // no real device or seat is opened
    Output *bound = drm.get();
    cutefish::testing::NativeOutputFixture::adopt(native, std::move(drm));
    repaintNeeded.reset();
    outputSubscriptions.clear(); // the production runtime, not the fixture, owns these callbacks
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager wm {&compositor, &seat};
    cursor::Cursor cursor {seat, *scene.root()};
    cutefish::display::DisplayManager manager;
    wm.setDisplayManager(&manager);
    output.name = bound->name();
    output.model = output.name;
    output.physicalSizeMm = {0, 0}; // no physical panel behind the virtual inventory
    output.refreshMilliHz = int(std::lround(bound->refreshRate() * 1000));
    // Seed logical inventory independently of physical device discovery. The
    // injected output has a real scheduling path, but no parent GPU/EDID.
    // The runtime below still binds that native output and publishes the layout.
    cutefish::display::DisplayRuntime::initialize(manager, nullptr, {&output}, "fifo-runtime",
                                                  compositor, input);
    ASSERT_TRUE(manager.applied());
    std::vector<wl_global *> globals {nullptr};
    wl_global *primary = nullptr;
    bool updating = false;
    auto runtime = std::make_unique<cutefish::display::DisplayRuntime>(
            manager, &native, std::vector<compositor::Output *> {&output}, globals, primary, server,
            compositor, input, wm, scene, cursor, nullptr, updating);
    render::OutputScheduler::Time aimed;
    ASSERT_NO_FATAL_FAILURE(establishFifoClockWithAnEarlierPendingImage(aimed, bound));
    auto *model = compositor.surfaces().front();
    const auto oldOwner = compositor.fifoPacerFor(model);
    ASSERT_TRUE(oldOwner);
    auto a = colorBuffer(81), b = colorBuffer(168);
    ASSERT_TRUE(a && b);
    unsigned drawn = 0, accepted = 0;
    auto draw = bound->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawn; });
    auto acceptance = bound->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    model->attach(a, {});
    model->damage(base::Rect(bound->size()));
    model->requestFifoBarrier();
    ASSERT_TRUE(model->commit());
    model->attach(b, {});
    model->damage(base::Rect(bound->size()));
    model->requestFifoWait();
    ASSERT_TRUE(model->commit());
    ASSERT_TRUE(test::runUntil([&] { return drawn != 0; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 2u);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    auto newcomer = compositor.createSurface();
    newcomer->reparentNode(compositor.surfaceContainer());
    auto c = colorBuffer(118), d = colorBuffer(214);
    ASSERT_TRUE(c && d);
    bool observed = false;
    auto layout = compositor.outputViewsChanged.connect([&] {
        if (std::exchange(observed, true))
            return;
        // This runs synchronously *inside* DisplayRuntime's mapping publication.
        // Deliver an actual pending event, causing the previously queued A to
        // enter the native slot. It was not selected under the new mapping.
        // New geometry is disjoint from all old pacing rectangles. Neither
        // placement reconciliation nor a fresh barrier without a chosen
        // output may mistake this transient state for genuine output loss.
        EXPECT_TRUE(compositor.fifoPacingPaused());
        model->setPosition({32, 0});
        compositor.takeMovedSurfaces();
        newcomer->setPosition({32, 0});
        newcomer->attach(c, {});
        newcomer->requestFifoBarrier();
        ASSERT_TRUE(newcomer->commit());
        newcomer->attach(d, {});
        newcomer->requestFifoWait();
        ASSERT_TRUE(newcomer->commit());
        EXPECT_EQ(newcomer->heldCommitCount(), 1u);
        EXPECT_EQ(newcomer->buffer(), c);
        *frozenClock = aimed + std::chrono::milliseconds(1);
        flipAt(1, aimed, 43);
        EXPECT_EQ(events.size(), 3u);
        EXPECT_EQ(accepted, 0u);
        EXPECT_EQ(model->heldCommitCount(), 1u);
        EXPECT_TRUE(compositor.hasFifoBarriers());
    });
    auto next = *manager.applied();
    ++next.revision;
    ASSERT_EQ(next.logicalDisplays.size(), 1u);
    auto &logical = next.logicalDisplays.front();
    logical.bounds = logical.bounds.translated(base::Point(32, 0));
    logical.workArea = logical.workArea.translated(base::Point(32, 0));
    ASSERT_TRUE(manager.installApplied(std::move(next)));
    ASSERT_TRUE(observed);
    const auto newOwner = compositor.fifoPacerFor(model);
    ASSERT_TRUE(newOwner && newOwner != oldOwner);
    EXPECT_EQ(model->heldCommitCount(), 1u);
    EXPECT_EQ(model->buffer(), a);
    EXPECT_FALSE(compositor.fifoPacingPaused());
    EXPECT_EQ(compositor.fifoPacerFor(newcomer.get()), newOwner);
    EXPECT_EQ(newcomer->heldCommitCount(), 1u);
    EXPECT_EQ(newcomer->buffer(), c);
    runtime.reset(); // explicit withdrawal, not a fake native latch
    ASSERT_TRUE(test::runUntil([&] { return !model->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(model->buffer(), b);
    ASSERT_TRUE(test::runUntil([&] { return !newcomer->heldCommitCount(); }, std::chrono::seconds(2)));
    EXPECT_EQ(newcomer->buffer(), d);
    EXPECT_EQ(accepted, 0u);
    seat.shutdown();
    for (auto *global : globals)
        wayland::removeOutputGlobal(global);
}

TEST_F(DrmOutputTest, RuntimeDrawnCallbackDoesNotNotifyCaptureAfterNestedDiscard)
{
    struct IsolatedSeat final : backend::Session {
        std::string seatName() const override { return "seat0"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } injectedSeat;
    backend::DrmBackend native(&injectedSeat);
    Output *bound = drm.get();
    cutefish::testing::NativeOutputFixture::adopt(native, std::move(drm));
    repaintNeeded.reset();
    outputSubscriptions.clear();
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager wm {&compositor, &seat};
    cursor::Cursor cursor {seat, *scene.root()};
    cursor.setHeld(true);
    display::DisplayManager manager;
    wm.setDisplayManager(&manager);
    output.name = output.model = bound->name();
    output.physicalSizeMm = {0, 0};
    output.refreshMilliHz = int(std::lround(bound->refreshRate() * 1000));
    display::DisplayRuntime::initialize(manager, nullptr, {&output}, "drawn-runtime",
                                        compositor, input);
    std::vector<wl_global *> globals {nullptr};
    wl_global *primary = nullptr;
    bool updating = false;
    auto runtime = std::make_unique<display::DisplayRuntime>(
            manager, &native, std::vector<compositor::Output *> {&output}, globals, primary,
            server, compositor, input, wm, scene, cursor, nullptr, updating);
    update();
    auto *model = compositor.surfaces().front();
    auto callbackRan = std::make_shared<bool>(false);
    model->requestFrameCallback([this, bound, callbackRan](auto timestamp) {
        if (!timestamp)
            return;
        *callbackRan = true;
        ASSERT_FALSE(events.empty());
        // Exercise the native protocol binding even if the owner normally
        // defers retirement until its notification stack has unwound.
        bound->frameDiscarded(events.back().frame);
    });
    ASSERT_TRUE(model->commit());
    std::vector<uint64_t> captureNotifications;
    auto drawn = compositor.outputDrawn.connect([&](uint64_t token, uint64_t) {
        captureNotifications.push_back(token);
    });
    ASSERT_TRUE(bound->enable());
    EXPECT_TRUE(*callbackRan);
    EXPECT_TRUE(captureNotifications.empty());
    ASSERT_EQ(events.size(), 1u);
    flip(0, 0);

    model->damage(base::Rect(bound->size()));
    ASSERT_TRUE(model->commit());
    bound->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_TRUE(test::runUntil([&] { return !captureNotifications.empty(); }));
    EXPECT_EQ(captureNotifications.size(), 1u);
    flip(1, 0);
    runtime.reset();
    seat.shutdown();
    for (auto *global : globals)
        wayland::removeOutputGlobal(global);
}

TEST_F(DrmOutputTest, RuntimeDirectAcceptanceKeepsIdleCallbacksAndRejectsAStalePlan)
{
    struct IsolatedSeat final : backend::Session {
        std::string seatName() const override { return "seat0"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } injectedSeat;
    backend::DrmBackend native(&injectedSeat);
    Output *bound = drm.get();
    cutefish::testing::NativeOutputFixture::adopt(native, std::move(drm));
    repaintNeeded.reset();
    outputSubscriptions.clear();
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager wm {&compositor, &seat};
    cursor::Cursor cursor {seat, *scene.root()};
    cursor.setHeld(true); // A painted cursor would veto fullscreen direct scanout.
    display::DisplayManager manager;
    wm.setDisplayManager(&manager);
    output.name = output.model = bound->name();
    output.physicalSizeMm = {0, 0};
    output.refreshMilliHz = int(std::lround(bound->refreshRate() * 1000));
    display::DisplayRuntime::initialize(manager, nullptr, {&output}, "direct-runtime",
                                        compositor, input);
    std::vector<wl_global *> globals {nullptr};
    wl_global *primary = nullptr;
    bool updating = false;
    const auto callbacks = std::make_shared<std::vector<std::optional<uint32_t>>>();
    auto runtime = std::make_unique<display::DisplayRuntime>(
            manager, &native, std::vector<compositor::Output *> {&output}, globals, primary,
            server, compositor, input, wm, scene, cursor, nullptr, updating);
    update();
    ASSERT_TRUE(bound->enable());
    ASSERT_TRUE(waitEvents(1));
    flip(0, 0);
    auto *model = compositor.surfaces().front();
    const base::Rect viewport(output.position, output.logicalSize());
    const render::OutputRenderContext context {output.name, viewport, output.pixelSize,
                                                output.renderScale, 0, 0, output.nativeContentRect};
    promote();
    model->damage(viewport);
    ASSERT_TRUE(model->commit());
    bound->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_EQ(bound->directScanoutFrames(), 1u);
    EXPECT_FALSE(scene.hasDamage(context)); // real accepted image, without Scene::render
    flip(1, 0);

    // The DMA-BUF import already supplies a texture. Install a DIFFERENT
    // applied attachment through the CPU metadata route, not a manually
    // pre-populated scanout node, and ensure the shared renderer is untouched.
    struct AlreadyImported final : render::DmaBufDevice {
        render::DmaBufFormats formats {{DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}}};
        render::EglRenderer *renderer = nullptr;
        const render::DmaBufFormats &dmaBufFormats() const override { return formats; }
        dev_t dmaBufMainDevice() const override { return 0; }
        std::shared_ptr<render::Texture> importDmaBuf(const render::DmaBufAttributes &attr) override
        {
            const auto pixels = solidRgba(attr.size, {127, 127, 127, 255});
            return renderer->createTexture(attr.size, pixels.data(), attr.size.width() * 4,
                                           render::PixelFormat::Bgrx8888);
        }
    } importer;
    importer.renderer = egl.get();
    render::DmaBufAttributes attrs;
    attrs.size = bound->size();
    attrs.format = DRM_FORMAT_XRGB8888;
    attrs.modifier = DRM_FORMAT_MOD_LINEAR;
    attrs.planes.push_back({ScopedFd(testsupport::makeMemfd(attrs.size.area() * 4)), 0,
                            uint32_t(attrs.size.width() * 4)});
    std::shared_ptr<compositor::DmaBufBuffer> incoming =
            compositor::DmaBufBuffer::create(&importer, std::move(attrs));
    ASSERT_TRUE(incoming);
    ASSERT_FALSE(incoming->heldForScanout());
    const auto begins = statCounter(*bound, "gpu-output-begins");
    const auto compositedAcquires = acquired;
    const auto existingContext = egl->outputContext();
    auto sentinel = existingContext;
    sentinel.outputId = "untouched-shared-renderer";
    egl->setOutputContext(sentinel);
    auto attachmentCallbacks = std::make_shared<unsigned>(0);
    model->attach(incoming, {});
    model->requestFrameCallback([attachmentCallbacks](auto timestamp) {
        *attachmentCallbacks += timestamp.has_value();
    });
    ASSERT_TRUE(model->commit());
    bound->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    ASSERT_TRUE(test::runUntil([&] { return *attachmentCallbacks == 1; }));
    EXPECT_EQ(bound->directScanoutFrames(), 2u);
    EXPECT_EQ(statCounter(*bound, "gpu-output-begins"), begins);
    EXPECT_EQ(acquired, compositedAcquires);
    EXPECT_EQ(egl->outputContext().outputId, sentinel.outputId);
    ASSERT_EQ(model->node()->scanoutBuffer().get(), incoming->scanoutBuffer());
    EXPECT_TRUE(incoming->heldForScanout());
    EXPECT_FALSE(scene.hasDamage(context));
    flip(2, 0);
    EXPECT_EQ(storage->references, 0);
    EXPECT_TRUE(incoming->heldForScanout());

    const auto commits = device.realCommitCount();
    const auto buffers = acquired;

    model->requestFrameCallback([callbacks](auto timestamp) { callbacks->push_back(timestamp); });
    ASSERT_TRUE(model->commit());
    ASSERT_TRUE(test::runUntil([&] { return !callbacks->empty(); }, std::chrono::seconds(2)));
    ASSERT_EQ(callbacks->size(), 1u);
    ASSERT_TRUE(callbacks->front());
    EXPECT_EQ(device.realCommitCount(), commits);
    EXPECT_EQ(acquired, buffers);

    // The selected plane originally covered the output, but TEST_ONLY can
    // synchronously run a scene mutation before the real submission. The
    // stale plane must not be sent while a later scene snapshot claims the
    // move has already been displayed.
    bool movedDuringTest = false;
    model->damage(base::Rect(model->contentSize()));
    ASSERT_TRUE(model->commit());
    accept = [&](const auto &commit) {
        if (!movedDuringTest && (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            movedDuringTest = true;
            model->setPosition(viewport.topLeft() + base::Point(1, 0));
            EXPECT_TRUE(scene.hasDamage(context));
        }
        return true;
    };
    bound->scheduleFrame();
    const bool submitted = waitEvents(4);
    accept = {};
    ASSERT_TRUE(submitted);
    ASSERT_TRUE(movedDuringTest);
    EXPECT_EQ(bound->directScanoutFrames(), 2u);
    EXPECT_GT(statCounter(*bound, "gpu-output-begins"), begins);
    flip(3, 0);
    EXPECT_GT(acquired, buffers);
    EXPECT_FALSE(scene.hasDamage(context));
    runtime.reset();
    seat.shutdown();
    for (auto *global : globals)
        wayland::removeOutputGlobal(global);
}

class DrmVrrOutputTest : public DrmOutputTest
{
protected:
    static constexpr uint32_t kVrrHint = 25;
    static constexpr uint32_t kVrrCapability = 26;

    void addVrrProperties(Output::Config &config) const override
    {
        config.crtcProperties.insert("VRR_ENABLED", kVrrHint, 1); // Former master.
        config.connectorProperties.insert("vrr_capable", kVrrCapability, 1);
    }

    static void expectFixed(const backend::AtomicRequest &request, uint32_t crtc = 7)
    {
        size_t count = 0;
        for (const auto &property : request.properties) {
            EXPECT_NE(property.propertyId, kVrrCapability);
            if (property.objectId != crtc || property.propertyId != kVrrHint)
                continue;
            EXPECT_EQ(property.value, 0u);
            ++count;
        }
        EXPECT_EQ(count, 1u);
    }
};

class ExperimentalVrrOutputTest : public DrmVrrOutputTest
{
protected:
    bool route = true;
    bool fullscreen = true;
    uint32_t sequence = 100;
    static constexpr uint32_t kCursorPlane = 13;
    void addTestPlanes(Output::Config &config) const override
    {
        backend::DrmPlane cursor = config.planes.front();
        cursor.id = kCursorPlane;
        cursor.type = DRM_PLANE_TYPE_CURSOR;
        // A cursor programmed by the previous master. Its metadata remains
        // present until the accepted native mode explicitly detaches it.
        cursor.properties.insert("FB_ID", cursor.properties.id("FB_ID"), 5678);
        cursor.properties.insert("CRTC_ID", cursor.properties.id("CRTC_ID"), config.crtcId);
        config.planes.push_back(cursor);
    }
    void configureTestCursor(cutefish::testing::FakeDrmDevice &device) const override
    {
        device.maxCursor = {64, 64};
    }
    std::shared_ptr<bool> lifetimeFault = std::make_shared<bool>(false);
    std::shared_ptr<bool> timingFault = std::make_shared<bool>(false);
    std::shared_ptr<bool> deviceAuthorityFault = std::make_shared<bool>(false);

    void configureExperiment(bool singlePhysical = true)
    {
        drm->setExperimentalVrr(true, lifetimeFault, timingFault, deviceAuthorityFault);
        drm->setVrrRouteQuery([this] { return route; }, singlePhysical);
        storage = std::make_shared<ScanoutStorage>();
        drm->setScanoutPlanner([this](const base::Size &size, size_t) {
            scene::OverlayPlan plan;
            if (fullscreen) {
                plan.primary.buffer = storage;
                plan.primary.sourceRect = base::Rect(size);
                plan.primary.displayRect = base::Rect(size);
                plan.primary.opaque = true;
            }
            return plan;
        });
        drm->setBeginFrameCallback([](double) { return render::FrameDemand::Draw; });
        drm->setPrepareCallback([this](render::Renderer &renderer, uint64_t frame) {
            ++prepared;
            renderer.setOutputContext(
                    {output.name, base::Rect(drm->size()), drm->size(), 1, 0, frame});
        });
        drm->setRenderCallback([](render::Renderer &renderer, uint64_t) {
            renderer.clear({0.1f, 0.2f, 0.3f, 1});
        });
    }

    std::unique_ptr<Output> privateCandidatePeer(bool vrrCapable = true)
    {
        auto config = initialConfig;
        config.name = "independent-native-peer";
        config.connectorId = 4;
        config.crtcId = 8;
        config.crtcIndex = 1;
        config.planeId += 10;
        config.connectorProperties.insert("vrr_capable", config.connectorProperties.id("vrr_capable"),
                                          vrrCapable ? 1 : 0);
        for (auto &plane : config.planes) {
            plane.id += 10;
            plane.possibleCrtcs = 2;
            if (plane.type == DRM_PLANE_TYPE_CURSOR)
                plane.properties.insert("CRTC_ID", plane.properties.id("CRTC_ID"), config.crtcId);
            device.currentPlanes.insert_or_assign(plane.id, plane.properties);
        }
        auto peer = std::make_unique<Output>(&device, config, [this] { return active; }, true,
                [this] { return frozenClock.value_or(std::chrono::steady_clock::now() + clockOffset); });
        auto target = createTarget({16, 16});
        if (!target || !peer->init(egl.get(), std::move(target), [this] { return acquireBuffer(); },
                                  [this](base::Size size) { return createTarget(size); }))
            return nullptr;
        peer->setExperimentalVrr(true);
        peer->setVrrRouteQuery([] { return true; }, false);
        peer->setBeginFrameCallback([](double) { return render::FrameDemand::None; });
        return peer;
    }

    std::unique_ptr<Output> sameDevicePrivatePeer(std::shared_ptr<bool> peerLifetime,
                                                  std::shared_ptr<bool> peerTiming)
    {
        auto config = initialConfig;
        config.name = "injected-private-peer";
        config.connectorId = 4;
        config.crtcId = 8;
        config.crtcIndex = 1;
        config.planeId += 10;
        for (auto &plane : config.planes) {
            plane.id += 10;
            plane.possibleCrtcs = 2;
            // Separate assigned resources, no inherited attachment to A.
            plane.properties.insert("CRTC_ID", plane.properties.id("CRTC_ID"), 0);
            plane.properties.insert("FB_ID", plane.properties.id("FB_ID"), 0);
            device.currentPlanes.emplace(plane.id, plane.properties);
        }
        auto peer = std::make_unique<Output>(&device, config, [this] { return active; }, true);
        auto target = createTarget({16, 16});
        if (!target || !peer->init(egl.get(), std::move(target),
                    [this] { return acquireBuffer(); },
                    [this](base::Size size) { return createTarget(size); }))
            return nullptr;
        peer->setExperimentalVrr(true, std::move(peerLifetime), std::move(peerTiming),
                                 deviceAuthorityFault);
        peer->setVrrRouteQuery([] { return true; }, true);
        auto scanout = std::make_shared<ScanoutStorage>();
        peer->setScanoutPlanner([scanout](const base::Size &size, size_t) {
            scene::OverlayPlan plan;
            plan.primary.buffer = scanout;
            plan.primary.sourceRect = base::Rect(size);
            plan.primary.displayRect = base::Rect(size);
            plan.primary.opaque = true;
            return plan;
        });
        peer->setBeginFrameCallback([](double) { return render::FrameDemand::Draw; });
        peer->setPrepareCallback([native = peer.get(), name = config.name](
                                        render::Renderer &renderer, uint64_t frame) {
            renderer.setOutputContext({name, base::Rect(native->size()), native->size(), 1, 0, frame});
        });
        peer->setRenderCallback([](render::Renderer &renderer, uint64_t) {
            renderer.clear({0.3f, 0.2f, 0.1f, 1});
        });
        return peer;
    }

    void activatePeer(Output &peer)
    {
        ASSERT_TRUE(peer.usesPrivateCursorPolicy());
        ASSERT_TRUE(peer.enable());
        actual(events.size() - 1);
        for (int i = 0; i < 4; ++i) {
            const auto before = events.size();
            peer.scheduleFrame(Output::Reason::Surface);
            ASSERT_TRUE(waitEvents(before + 1));
            ASSERT_EQ(events.size(), before + 1);
            actual(events.size() - 1);
        }
        EXPECT_EQ(peer.acceptedVrrHint(), std::optional<bool>(true));
    }

    void injectBadPhase()
    {
        ASSERT_FALSE(events.empty());
        const auto stamp = std::chrono::floor<std::chrono::microseconds>(
                std::chrono::steady_clock::now() + clockOffset + std::chrono::seconds(5));
        const auto micros = stamp.time_since_epoch().count();
        Output::dispatchPageFlip(events.back(), uint32_t(micros / 1000000),
                                uint32_t(micros % 1000000), ++sequence);
        // Deliberately no roundtrip: examine the receipt and local-resume
        // token before the posted event-loop turn.
    }

    void actual(size_t index, std::chrono::milliseconds offset = {})
    {
        ASSERT_LT(index, events.size());
        const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                (std::chrono::steady_clock::now() + clockOffset + offset).time_since_epoch());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(stamp);
        Output::dispatchPageFlip(events[index], uint32_t(seconds.count()),
                                 uint32_t((stamp - seconds).count()), ++sequence);
        ASSERT_GE(roundtrip(), 0);
    }

    void drawNext()
    {
        const size_t next = events.size();
        drm->scheduleFrame(Output::Reason::Surface);
        ASSERT_TRUE(waitEvents(next + 1));
        ASSERT_EQ(events.size(), next + 1);
    }

    void qualify()
    {
        configureExperiment();
        ASSERT_TRUE(drm->enable());
        actual(0);
        for (int i = 0; i < 3; ++i) {
            drawNext();
            EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
            actual(events.size() - 1);
        }
        EXPECT_EQ(storage->references, 0);
        EXPECT_EQ(drm->directScanoutFrames(), 0u);
    }

    void activate()
    {
        ASSERT_NO_FATAL_FAILURE(qualify());
        drawNext();
        ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
        actual(events.size() - 1);
    }

    bool hint(const cutefish::testing::FakeDrmDevice::Commit &commit, bool value) const
    {
        bool found = false;
        const auto actualValue = propertyValue(commit.request, 7, kVrrHint, &found);
        return found && actualValue == uint64_t(value);
    }
};

// The old experiment fixtures use a deliberately node-less fullscreen
// classifier to exercise the clocks. Direct scanout needs a live exact
// surface witness; use the actual scene planner and its real surface here.
class DirectVrrOutputTest : public ExperimentalVrrOutputTest
{
protected:
    void configureDirect()
    {
        configureExperiment();
        ASSERT_TRUE(drm->enable());
        actual(0);
        update();
        compositor.updateTextures(*egl);
        ASSERT_FALSE(compositor.surfaces().empty());
        auto *node = compositor.surfaces().front()->node();
        ASSERT_TRUE(node);
        node->setScanoutBuffer(storage);
        drm->setScanoutPlannerWithCursor([this](const base::Size &size, size_t count, uint64_t cursor) {
            return fullscreen ? scene::proposeOverlays(*scene.root(), size, count, scale, {}, cursor)
                              : scene::OverlayPlan();
        });
        ASSERT_TRUE(scene::proposeOverlays(*scene.root(), drm->size(), 0).hasDirectScanout());
    }

    void activateDirect()
    {
        ASSERT_NO_FATAL_FAILURE(configureDirect());
        for (int i = 0; i < 4; ++i) {
            drawNext();
            actual(events.size() - 1);
        }
        ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
        ASSERT_EQ(drm->directScanoutFrames(), 4u);
        ASSERT_EQ(storage->references, 1);
    }

    uint64_t primaryFb(const cutefish::testing::FakeDrmDevice::Commit &commit) const
    {
        return propertyValue(commit.request, initialConfig.planeId,
                             initialConfig.planes.front().properties.id("FB_ID"));
    }
};

TEST_F(DirectVrrOutputTest, ExactFullscreenClientAndVrrHintShareNativeTransaction)
{
    ASSERT_NO_FATAL_FAILURE(configureDirect());
    const auto before = acquired;
    const auto begins = statCounter(*drm, "gpu-output-begins");
    auto metadataPrepares = std::make_shared<unsigned>(0);
    drm->setScanoutMetadataCallback([this, metadataPrepares](uint64_t frame)
            -> std::optional<render::OutputRenderContext> {
        if (!compositor.prepareScanoutMetadata())
            return std::nullopt;
        ++*metadataPrepares;
        return render::OutputRenderContext {output.name, base::Rect(drm->size()), drm->size(), 1, 0, frame};
    });
    const auto directEvents = statCounter(*drm, "kernel-direct-events");
    for (int i = 0; i < 4; ++i) {
        const auto writes = device.commits.size();
        drawNext();
        ASSERT_GE(device.commits.size(), writes + 2);
        const auto &test = device.commits[device.commits.size() - 2];
        const auto &real = device.commits.back();
        EXPECT_TRUE(test.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        EXPECT_FALSE(real.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        EXPECT_EQ(primaryFb(test), primaryFb(real));
        EXPECT_NE(primaryFb(real), 0u);
        if (i == 3) {
            EXPECT_TRUE(hint(test, true));
            EXPECT_TRUE(hint(real, true));
        }
        EXPECT_EQ(storage->references, i == 0 ? 1 : 2);
        actual(events.size() - 1);
        EXPECT_EQ(storage->references, 1);
    }
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(acquired, before); // no GPU primary allocated
    EXPECT_EQ(*metadataPrepares, 3u); // established direct primary, after each actual flip
    EXPECT_EQ(statCounter(*drm, "gpu-output-begins"), begins + 1); // only first promotion
    EXPECT_EQ(statCounter(*drm, "kernel-direct-events"), directEvents + 4);
    drm->setScanoutMetadataCallback({});
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(DirectVrrOutputTest, StretchedFullscreenAdmitsGpuTimingAndLeavesItOnExit)
{
    ASSERT_NO_FATAL_FAILURE(configureDirect());
    auto *node = compositor.surfaces().front()->node();
    const base::Size pixels(8, 8);
    storage = std::make_shared<ScanoutStorage>(pixels);
    node->setScanoutBuffer(storage);
    std::array<uint8_t, 8 * 8 * 4> rgba;
    rgba.fill(255);
    node->setTexture(egl->createTexture(pixels, rgba.data()));
    const auto plan = scene::proposeOverlays(*scene.root(), drm->size(), 2);
    ASSERT_TRUE(plan.qualifiesForVrr());
    EXPECT_TRUE(plan.isEmpty());
    auto paint = [this](render::Renderer &renderer, uint64_t) { scene.render(renderer); };
    drm->setRenderCallback(paint);
    const auto before = acquired;
    size_t completed = events.size();
    const auto drawAndComplete = [&] {
        if (events.size() == completed)
            drm->scheduleFrame(Output::Reason::Surface);
        ASSERT_TRUE(waitEvents(completed + 1));
        actual(completed++);
    };
    // A replacement during an accepted real ioctl does not invalidate the
    // native owner, but the superseded source cannot count as a qualified flip.
    bool reattached = false;
    accept = [&](const auto &commit) {
        if (commit.userData && !std::exchange(reattached, true))
            node->setAcquireFence({});
        return true;
    };
    ASSERT_NO_FATAL_FAILURE(drawAndComplete());
    ASSERT_TRUE(reattached);
    EXPECT_EQ(statCounter(*drm, "experimental-vrr-qualified-flips"), 0u);
    accept = {};
    for (int i = 0; i < 3; ++i) {
        ASSERT_NO_FATAL_FAILURE(drawAndComplete());
        ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    }

    // Reusing storage with a new attachment during rendering must not
    // qualify the old GPU image, even though the new scene is still opaque.
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t frame) {
        paint(renderer, frame);
        node->setAcquireFence({});
    });
    ASSERT_NO_FATAL_FAILURE(drawAndComplete());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    drm->setRenderCallback(paint);
    for (int i = 0; i < 4; ++i) {
        ASSERT_NO_FATAL_FAILURE(drawAndComplete());
    }
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(storage->releases, 0);
    EXPECT_GT(acquired, before);

    node->setGeometry({0, 0, 15, 16});
    ASSERT_NO_FATAL_FAILURE(drawAndComplete());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_FALSE(*timingFault);
}

TEST_F(DirectVrrOutputTest, CompositionOnlyOutputStillQualifiesWithoutRetainingTheClientBuffer)
{
    ASSERT_NO_FATAL_FAILURE(configureDirect());
    bool revoked = false;
    accept = [&](const auto &commit) {
        if ((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && storage->references
            && !std::exchange(revoked, true))
            drm->setDirectScanoutEnabled(false);
        return true;
    };
    const auto before = acquired;
    for (int i = 0; i < 4; ++i) {
        drawNext();
        actual(events.size() - 1);
    }
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_TRUE(revoked);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_EQ(storage->references, 0);
    EXPECT_GT(acquired, before);
    accept = {};
}

TEST_F(DirectVrrOutputTest, DirectPermissionRevokedDuringAcceptedIoctlForcesGpuReplacement)
{
    ASSERT_NO_FATAL_FAILURE(activateDirect());
    const auto clientFb = primaryFb(device.commits.back());
    bool revoked = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && primaryFb(commit) == clientFb
            && !std::exchange(revoked, true)) {
            drm->setDirectScanoutEnabled(false);
            drm->setBeginFrameCallback([](double) { return render::FrameDemand::None; });
        }
        return true;
    };
    drawNext();
    ASSERT_TRUE(revoked);
    EXPECT_EQ(storage->references, 2); // the accepted ioctl still owns both images
    const auto replacement = events.size() + 1;
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 1);
    // No new scene work is requested; the revoked plane must retire anyway.
    ASSERT_TRUE(waitEvents(replacement));
    EXPECT_NE(primaryFb(device.commits.back()), clientFb);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 0);
    EXPECT_FALSE(*lifetimeFault);
    accept = {};
}

TEST_F(DirectVrrOutputTest, RejectedDirectPlanFallsBackToGpuWithoutInhibitingVrr)
{
    ASSERT_NO_FATAL_FAILURE(activateDirect());
    const auto clientFb = primaryFb(device.commits.back());
    int rejected = 0;
    accept = [&](const auto &commit) {
        if ((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && primaryFb(commit) == clientFb) {
            ++rejected;
            EXPECT_EQ(storage->references, 2); // old owner and selected candidate
            return false;
        }
        return true;
    };
    const auto before = acquired;
    drawNext();
    EXPECT_EQ(rejected, 1);
    EXPECT_GT(acquired, before);
    EXPECT_NE(primaryFb(device.commits.back()), clientFb);
    EXPECT_EQ(storage->references, 1); // old visible client remains leased
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 0);
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_FALSE(*timingFault);
    accept = {};
}

TEST_F(DirectVrrOutputTest, CapturePolicyWithdrawsDirectAndKeepsLeaseUntilReplacement)
{
    ASSERT_NO_FATAL_FAILURE(activateDirect());
    route = false; // same runtime route predicate as pending output capture
    drm->revalidateVrrRoute();
    drawNext();
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(storage->references, 1);
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 0);
    EXPECT_FALSE(*lifetimeFault);
    route = true;
    drawNext();
    EXPECT_EQ(storage->references, 1);
    actual(events.size() - 1);
    EXPECT_EQ(drm->directScanoutFrames(), 5u);
}

TEST_F(DirectVrrOutputTest, ChangedSceneDuringExactDirectTestReplansWithFreshPreparation)
{
    ASSERT_NO_FATAL_FAILURE(activateDirect());
    const auto clientFb = primaryFb(device.commits.back());
    const int beforePrepare = prepared;
    bool changed = false;
    accept = [&](const auto &commit) {
        if ((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && primaryFb(commit) == clientFb
            && !std::exchange(changed, true)) {
            compositor.surfaces().front()->setPosition({1, 0});
            EXPECT_EQ(storage->references, 2);
        }
        return true;
    };
    drawNext();
    ASSERT_TRUE(changed);
    EXPECT_GT(prepared, beforePrepare + 1);
    EXPECT_EQ(drm->directScanoutFrames(), 4u);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(storage->references, 1);
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 0);
    EXPECT_FALSE(*lifetimeFault);
    accept = {};
}

TEST_F(DirectVrrOutputTest, FailedOffAfterLostDirectFlipRetainsBothAndDoesNotAcknowledgeLock)
{
    ASSERT_NO_FATAL_FAILURE(activateDirect());
    drm->setFlipTimeout(std::chrono::milliseconds(80));
    drawNext();
    ASSERT_EQ(storage->references, 2);
    accept = [&](const auto &commit) {
        bool found = false;
        const auto active = propertyValue(commit.request, drm->crtcId(), 21, &found);
        return !(found && active == 0);
    };
    ASSERT_TRUE(test::runUntil([&] {
        return statCounter(*drm, "flip-timeouts") != 0;
    }));
    EXPECT_EQ(storage->references, 2);
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(storage->references, 2);
    accept = {};
    drm->disable(); // actual blocking Off establishes the two retirements
    EXPECT_EQ(storage->references, 0);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DirectVrrOutputTest, RejectedSecurePrimaryTestForcesProvenBlockingOff)
{
    ASSERT_NO_FATAL_FAILURE(configureDirect());
    drawNext();
    actual(events.size() - 1);
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    ASSERT_EQ(storage->references, 1);
    const auto clientFb = device.currentPlanes.at(initialConfig.planeId).value("FB_ID");
    const auto oldEvents = events.size();
    const auto oldPacing = pacing;
    int rejected = 0;
    bool offAccepted = false;
    accept = [&](const auto &commit) {
        const auto fb = primaryFb(commit);
        EXPECT_EQ(device.currentPlanes.at(initialConfig.planeId).value("FB_ID"), clientFb);
        EXPECT_EQ(storage->references, 1);
        EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
        if (fb) {
            EXPECT_NE(fb, clientFb);
            EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
            ++rejected;
            return false;
        }
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
        EXPECT_FALSE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        offAccepted = true;
        return true;
    };
    drm->setSecureScanout(true);
    ASSERT_FALSE(drm->lastPresentedFrameWasSecure());
    ASSERT_TRUE(test::runUntil([&] { return offAccepted && !drm->isEnabled(); },
                               std::chrono::seconds(2)));
    EXPECT_GE(rejected, 1);
    EXPECT_EQ(device.currentPlanes.at(initialConfig.planeId).value("FB_ID"), 0u);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(events.size(), oldEvents);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // Only the proven dark route.
    EXPECT_FALSE(*lifetimeFault);
    accept = {};
}

TEST_F(DirectVrrOutputTest, RejectedSecurePrimaryCommitAndOffRetainClientUntilProof)
{
    ASSERT_NO_FATAL_FAILURE(configureDirect());
    drawNext();
    actual(events.size() - 1);
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    ASSERT_EQ(storage->references, 1);
    const auto clientFb = device.currentPlanes.at(initialConfig.planeId).value("FB_ID");
    const auto oldEvents = events.size();
    const auto oldPacing = pacing;
    int rejected = 0;
    bool offRejected = false;
    accept = [&](const auto &commit) {
        const auto fb = primaryFb(commit);
        EXPECT_EQ(device.currentPlanes.at(initialConfig.planeId).value("FB_ID"), clientFb);
        EXPECT_EQ(storage->references, 1);
        EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
        if (fb) {
            EXPECT_NE(fb, clientFb);
            if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                return true;
            ++rejected;
            return false;
        }
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
        EXPECT_FALSE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        offRejected = true;
        return false;
    };
    drm->setSecureScanout(true);
    ASSERT_TRUE(test::runUntil([&] { return offRejected; }, std::chrono::seconds(2)));
    EXPECT_GE(rejected, 1);
    EXPECT_EQ(device.currentPlanes.at(initialConfig.planeId).value("FB_ID"), clientFb);
    EXPECT_EQ(storage->references, 1);
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(events.size(), oldEvents);
    EXPECT_EQ(pacing, oldPacing);
    accept = {};
    drm->disable(); // Fresh blocking Off finally retires the exact client lease.
    EXPECT_EQ(storage->references, 0);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DirectVrrOutputTest, PeerKeepsAdaptiveOwnerWhenDirectPrimaryReturnsToComposition)
{
    ASSERT_NO_FATAL_FAILURE(activateDirect());
    auto peerLifetime = std::make_shared<bool>(false);
    auto peerTiming = std::make_shared<bool>(false);
    auto peer = sameDevicePrivatePeer(peerLifetime, peerTiming);
    ASSERT_TRUE(peer);
    ASSERT_NO_FATAL_FAILURE(activatePeer(*peer));
    const auto peerEpoch = peer->nativeEpoch();
    const auto peerFb = device.currentPlanes.at(initialConfig.planeId + 10).value("FB_ID");
    ASSERT_NE(peerFb, 0u);
    route = false;
    drm->revalidateVrrRoute();
    drawNext();
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(peer->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(peer->nativeEpoch(), peerEpoch);
    EXPECT_EQ(device.currentPlanes.at(initialConfig.planeId + 10).value("FB_ID"), peerFb);
    EXPECT_FALSE(*peerLifetime);
    EXPECT_FALSE(*peerTiming);
}

class AtomicCursorVrrOutputTest : public ExperimentalVrrOutputTest
{
protected:
    static constexpr uint64_t kSystemCursor = 4242;
    std::shared_ptr<render::CursorImageStorage> cursorPixels;
    base::PointF cursorPosition {8, 8};
    bool allowCursor = true;
    std::vector<uint64_t> paintedCursorNodes;

    void addTestPlanes(Output::Config &config) const override
    {
        ExperimentalVrrOutputTest::addTestPlanes(config);
        for (auto &plane : config.planes) {
            plane.properties.insert("type", plane.properties.id("type"), plane.type);
            if (plane.type == DRM_PLANE_TYPE_CURSOR) {
                plane.formats[DRM_FORMAT_ARGB8888] = {DRM_FORMAT_MOD_LINEAR};
                plane.properties.insert("zpos", 100, 2);
            }
        }
    }

    void configureAtomicCursor()
    {
        configureExperiment();
        cursorPixels = std::make_shared<render::CursorImageStorage>();
        cursorPixels->size = {4, 4};
        cursorPixels->hotspot = {1, 1};
        cursorPixels->pixels.resize(4 * 4 * 4, 255);
        drm->setCursorPlanQuery([this](const render::OutputRenderContext &context) {
            const render::CursorSnapshot snapshot {
                    cursorPixels, cursorPosition, {cursorPosition.x() - 1, cursorPosition.y() - 1, 4, 4}, 1};
            return Output::CursorSelection {
                    cursor::planOutputCursor(snapshot, context, allowCursor), kSystemCursor};
        });
        drm->setScanoutPlannerWithCursor([this](const base::Size &size, size_t, uint64_t nativeCursorNode) {
            scene::OverlayPlan plan;
            if (fullscreen && nativeCursorNode == kSystemCursor) {
                plan.primary.buffer = storage;
                plan.primary.sourceRect = base::Rect(size);
                plan.primary.displayRect = base::Rect(size);
                plan.primary.opaque = true;
            }
            return plan; // The visible software system cursor vetoes direct admission.
        });
        drm->setRenderCallback([this](render::Renderer &renderer, uint64_t) {
            paintedCursorNodes.push_back(renderer.nativeCursorNode());
            renderer.clear({0.1f, 0.2f, 0.3f, 1});
        });
        ASSERT_TRUE(drm->enable());
        ASSERT_TRUE(waitEvents(1));
        actual(0);
        ASSERT_TRUE(drm->privateSoftwareCursorReady());
    }

    uint64_t cursorFbIn(const cutefish::testing::FakeDrmDevice::Commit &commit) const
    {
        return propertyValue(commit.request, kCursorPlane,
                             device.currentPlanes.at(kCursorPlane).id("FB_ID"));
    }

    uint64_t nativeCursorFb() const
    {
        return device.currentPlanes.at(kCursorPlane).value("FB_ID");
    }

    render::OutputRenderContext context() const
    {
        return {output.name, base::Rect(drm->size()), drm->size(), 1, 0, 0};
    }

    void cursorOnlyDemand(bool callbackDebt = false)
    {
        drm->setBeginFrameCallback([this, callbackDebt](double) {
            auto outputContext = context();
            bool only = false;
            if (!drm->cursorFrameDemand(outputContext, &only))
                return callbackDebt ? render::FrameDemand::CallbacksOnly : render::FrameDemand::None;
            if (!only)
                return render::FrameDemand::Draw;
            return callbackDebt ? render::FrameDemand::CursorOnlyWithCallbacks
                                : render::FrameDemand::CursorOnly;
        });
    }

    uint64_t primaryFb() const
    {
        return device.currentPlanes.at(initialConfig.planeId).value("FB_ID");
    }
};

TEST_F(AtomicCursorVrrOutputTest, CompositedImagesAndCursorShareExactAtomicVrrTransaction)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    EXPECT_EQ(nativeCursorFb(), 0u);
    const auto start = device.commits.size();
    drawNext();
    const auto cursorFb = nativeCursorFb();
    ASSERT_NE(cursorFb, 0u);
    ASSERT_GE(device.commits.size(), start + 2);
    const auto &real = device.commits.back();
    const auto &test = device.commits[device.commits.size() - 2];
    EXPECT_TRUE(test.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    EXPECT_FALSE(real.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    EXPECT_EQ(cursorFbIn(test), cursorFb);
    EXPECT_EQ(cursorFbIn(real), cursorFb);
    EXPECT_EQ(propertyValue(test.request, initialConfig.planeId,
                            initialConfig.planes.front().properties.id("FB_ID")),
              propertyValue(real.request, initialConfig.planeId,
                            initialConfig.planes.front().properties.id("FB_ID")));
    ASSERT_FALSE(paintedCursorNodes.empty());
    EXPECT_EQ(paintedCursorNodes.back(), kSystemCursor);
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    actual(events.size() - 1);

    auto damageContext = context();
    EXPECT_FALSE(drm->cursorFrameDemand(damageContext));
    EXPECT_EQ(damageContext.nativeCursorNode, kSystemCursor);
    cursorPosition = {10, 10};
    EXPECT_TRUE(drm->cursorFrameDemand(damageContext));
    EXPECT_EQ(damageContext.nativeCursorNode, kSystemCursor);
    // The same immutable cursor FB is reused while content still composited.
    for (int i = 0; i < 3; ++i) {
        drawNext();
        EXPECT_EQ(nativeCursorFb(), cursorFb);
        actual(events.size() - 1);
    }
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(device.liveFramebuffers.size(), 1u);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_EQ(drm->overlayFrames(), 0u);
    EXPECT_EQ(storage->references, 0);
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(AtomicCursorVrrOutputTest, DirectClientPrimaryAndTrustedCursorUseSameExactTransaction)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    update();
    compositor.updateTextures(*egl);
    ASSERT_FALSE(compositor.surfaces().empty());
    compositor.surfaces().front()->node()->setScanoutBuffer(storage);
    drm->setScanoutPlannerWithCursor([this](const base::Size &size, size_t count, uint64_t cursor) {
        return scene::proposeOverlays(*scene.root(), size, count, scale, {}, cursor);
    });
    const auto before = acquired;
    drawNext();
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    ASSERT_NE(nativeCursorFb(), 0u);
    const auto &test = device.commits[device.commits.size() - 2];
    const auto &real = device.commits.back();
    EXPECT_TRUE(test.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    EXPECT_EQ(cursorFbIn(test), cursorFbIn(real));
    EXPECT_EQ(propertyValue(test.request, initialConfig.planeId,
                            initialConfig.planes.front().properties.id("FB_ID")),
              propertyValue(real.request, initialConfig.planeId,
                            initialConfig.planes.front().properties.id("FB_ID")));
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(acquired, before);
    actual(events.size() - 1);
    EXPECT_EQ(storage->references, 1);
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(AtomicCursorVrrOutputTest, TestOnlyCursorRejectionRepaintsSameFrameInSoftware)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    const auto renders = paintedCursorNodes.size();
    const auto images = acquired;
    const auto prepares = prepared;
    const auto realBefore = device.realCommitCount();
    int rejected = 0;
    accept = [&](const auto &commit) {
        if (cursorFbIn(commit)) {
            EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
            ++rejected;
            return false;
        }
        return true;
    };
    drawNext();
    EXPECT_EQ(rejected, 1);
    EXPECT_EQ(device.realCommitCount(), realBefore + 1);
    ASSERT_EQ(paintedCursorNodes.size(), renders + 2);
    EXPECT_EQ(paintedCursorNodes[renders], kSystemCursor);
    EXPECT_EQ(paintedCursorNodes.back(), 0u);
    EXPECT_EQ(prepared, prepares + 1);
    EXPECT_EQ(acquired, images + 2);
    EXPECT_EQ(nativeCursorFb(), 0u);
    EXPECT_TRUE(device.liveFramebuffers.empty());
    EXPECT_FALSE(*lifetimeFault);
    actual(events.size() - 1);
    EXPECT_TRUE(drm->isEnabled());
}

TEST_F(AtomicCursorVrrOutputTest, RealCursorRejectionKeepsOldLeaseUntilFallbackReceipt)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    const auto oldFb = nativeCursorFb();
    ASSERT_NE(oldFb, 0u);
    actual(events.size() - 1);

    cursorPosition = {11, 10};
    const auto renders = paintedCursorNodes.size();
    int rejected = 0;
    accept = [&](const auto &commit) {
        if (cursorFbIn(commit) && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            EXPECT_EQ(nativeCursorFb(), oldFb);
            ++rejected;
            return false;
        }
        return true;
    };
    drawNext();
    EXPECT_EQ(rejected, 1);
    ASSERT_EQ(paintedCursorNodes.size(), renders + 2);
    EXPECT_EQ(paintedCursorNodes[renders], kSystemCursor);
    EXPECT_EQ(paintedCursorNodes.back(), 0u);
    EXPECT_EQ(nativeCursorFb(), 0u); // New full image+detach accepted, not yet retired.
    EXPECT_EQ(device.liveFramebuffers, std::vector<uint32_t>{uint32_t(oldFb)});
    actual(events.size() - 1);
    EXPECT_TRUE(device.liveFramebuffers.empty());
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_TRUE(drm->isEnabled());
}

TEST_F(AtomicCursorVrrOutputTest, LateCursorPolicyVetoRepaintsWithoutPublishingCandidate)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    const auto renders = paintedCursorNodes.size();
    int vetoed = 0;
    accept = [&](const auto &commit) {
        if (cursorFbIn(commit)) {
            EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
            allowCursor = false; // e.g. a capture request arrives during validation.
            ++vetoed;
        }
        return true;
    };
    drawNext();
    EXPECT_EQ(vetoed, 1);
    ASSERT_EQ(paintedCursorNodes.size(), renders + 2);
    EXPECT_EQ(paintedCursorNodes[renders], kSystemCursor);
    EXPECT_EQ(paintedCursorNodes.back(), 0u);
    EXPECT_EQ(nativeCursorFb(), 0u);
    actual(events.size() - 1);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);

    // A transient policy veto must not inhibit the hardware cursor itself.
    accept = {};
    allowCursor = true;
    drawNext();
    EXPECT_NE(nativeCursorFb(), 0u);
    EXPECT_EQ(paintedCursorNodes.back(), kSystemCursor);
    actual(events.size() - 1);
}

TEST_F(AtomicCursorVrrOutputTest, SceneMutationDuringExactTestRequiresFreshSoftwarePreparation)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    const auto renders = paintedCursorNodes.size();
    const auto prepares = prepared;
    int invalidated = 0;
    accept = [&](const auto &commit) {
        if (cursorFbIn(commit)) {
            EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
            scene.root()->notifyChanged();
            ++invalidated;
        }
        return true;
    };
    drawNext();
    EXPECT_EQ(invalidated, 1);
    EXPECT_EQ(prepared, prepares + 2); // The rejected paint cannot certify later scene pixels.
    ASSERT_EQ(paintedCursorNodes.size(), renders + 2);
    EXPECT_EQ(paintedCursorNodes[renders], kSystemCursor);
    EXPECT_EQ(paintedCursorNodes.back(), 0u);
    EXPECT_EQ(nativeCursorFb(), 0u);
    actual(events.size() - 1);
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_TRUE(drm->isEnabled());
}

TEST_F(AtomicCursorVrrOutputTest, SecureAcknowledgmentRequiresTheLandedCursorFreeOwner)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    ASSERT_NE(nativeCursorFb(), 0u);
    actual(events.size() - 1);
    ASSERT_FALSE(drm->lastPresentedFrameWasSecure());
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));

    const auto next = events.size();
    drm->setSecureScanout(true);
    ASSERT_FALSE(drm->lastPresentedFrameWasSecure());
    ASSERT_TRUE(waitEvents(next + 1));
    EXPECT_EQ(nativeCursorFb(), 0u); // Accepted secure image explicitly detached old cursor.
    EXPECT_EQ(paintedCursorNodes.back(), 0u);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    actual(events.size() - 1);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(AtomicCursorVrrOutputTest, RejectedSecureCursorDetachForcesProvenBlockingOff)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    const auto cursorFb = nativeCursorFb();
    ASSERT_NE(cursorFb, 0u);
    actual(events.size() - 1);
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    const auto oldEvents = events.size();
    const auto oldPacing = pacing;
    int rejected = 0;
    bool offAccepted = false;
    accept = [&](const auto &commit) {
        const auto primaryFb = propertyValue(commit.request, initialConfig.planeId,
                initialConfig.planes.front().properties.id("FB_ID"));
        bool cursorSpecified = false;
        const auto cursor = propertyValue(commit.request, kCursorPlane,
                device.currentPlanes.at(kCursorPlane).id("FB_ID"), &cursorSpecified);
        if (!cursorSpecified || cursor)
            return true;
        if (primaryFb) {
            EXPECT_EQ(nativeCursorFb(), cursorFb);
            EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
            ++rejected;
            return false; // Reject the secure image, including cursor detach.
        }
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
        EXPECT_EQ(nativeCursorFb(), cursorFb); // Off has not landed yet.
        offAccepted = true;
        return true;
    };
    drm->setSecureScanout(true);
    ASSERT_TRUE(test::runUntil([&] { return offAccepted && !drm->isEnabled(); },
                               std::chrono::seconds(2)));
    EXPECT_GE(rejected, 1);
    EXPECT_EQ(nativeCursorFb(), 0u);
    EXPECT_EQ(events.size(), oldEvents);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // Verified dark, not synthetic secure frame.
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(AtomicCursorVrrOutputTest, CursorOnlyReusesAcceptedPrimaryAndDoesNotEmitContentEvents)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    for (int i = 0; i < 4; ++i) {
        drawNext();
        actual(events.size() - 1);
    }
    ASSERT_NE(nativeCursorFb(), 0u);
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    const auto retainedPrimary = primaryFb();
    const auto retainedCursor = nativeCursorFb();
    const auto buffers = acquired;
    const auto releaseCount = released;
    const auto prepares = prepared;
    const auto renders = paintedCursorNodes.size();
    const auto completions = pacing;
    int submittedContent = 0, drawnContent = 0, presentedContent = 0, discardedContent = 0;
    drm->presentationSubmitted = [&](const auto &) { ++submittedContent; };
    const auto drawn = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawnContent; });
    const auto presented = drm->imagePresented.connect([&](uint64_t, uint64_t) { ++presentedContent; });
    const auto discarded = drm->frameDiscarded.connect([&](uint64_t) { ++discardedContent; });

    cursorOnlyDemand();
    cursorPosition = {10, 9};
    drawNext();
    ASSERT_TRUE(events.back().cursorOnly);
    EXPECT_EQ(events.back().cursorFramebuffer, retainedCursor);
    EXPECT_EQ(primaryFb(), retainedPrimary);
    EXPECT_EQ(nativeCursorFb(), retainedCursor);
    EXPECT_EQ(acquired, buffers);
    EXPECT_EQ(prepared, prepares);
    EXPECT_EQ(released, releaseCount);
    EXPECT_EQ(paintedCursorNodes.size(), renders);
    EXPECT_EQ(submittedContent, 0);
    EXPECT_EQ(drawnContent, 0);
    bool hintSpecified = false;
    propertyValue(device.commits.back().request, initialConfig.crtcId, kVrrHint, &hintSpecified);
    EXPECT_FALSE(hintSpecified);
    actual(events.size() - 1);

    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(pacing, completions);
    EXPECT_EQ(presentedContent, 0);
    EXPECT_EQ(discardedContent, 0);
    EXPECT_EQ(released, releaseCount);
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    EXPECT_FALSE(*lifetimeFault);
    auto outputContext = context();
    EXPECT_FALSE(drm->cursorFrameDemand(outputContext));
}

TEST_F(AtomicCursorVrrOutputTest, CursorOnlyCoalescesLatestPositionWhileNativeFlipPending)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    actual(events.size() - 1);
    const auto cursorFb = nativeCursorFb();
    ASSERT_NE(cursorFb, 0u);
    const auto retainedPrimary = primaryFb();
    const auto renders = paintedCursorNodes.size();
    cursorOnlyDemand();
    cursorPosition = {9, 9};
    drawNext();
    ASSERT_TRUE(events.back().cursorOnly);
    const auto pending = events.size();
    for (int x = 10; x <= 14; ++x) {
        cursorPosition = {double(x), 10};
        drm->scheduleFrame(Output::Reason::Scene);
    }
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(events.size(), pending); // no second outstanding native owner
    actual(pending - 1);
    ASSERT_TRUE(waitEvents(pending + 1));
    ASSERT_TRUE(events.back().cursorOnly);
    EXPECT_EQ(primaryFb(), retainedPrimary);
    EXPECT_EQ(nativeCursorFb(), cursorFb);
    EXPECT_EQ(propertyValue(device.commits.back().request, kCursorPlane,
                            device.currentPlanes.at(kCursorPlane).id("CRTC_X")), 13u);
    EXPECT_EQ(propertyValue(device.commits.back().request, kCursorPlane,
                            device.currentPlanes.at(kCursorPlane).id("CRTC_Y")), 9u);
    EXPECT_EQ(paintedCursorNodes.size(), renders);
    actual(events.size() - 1);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false)); // motion never qualifies VRR
}

TEST_F(AtomicCursorVrrOutputTest, CursorOnlyCallbackDebtDoesNotInventAContentToken)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    actual(events.size() - 1);
    const auto renders = paintedCursorNodes.size();
    const auto paces = pacing;
    int callbacks = 0, drawnContent = 0, presentedContent = 0, submittedContent = 0;
    const auto callback = drm->frameCallbacksDue.connect([&] { ++callbacks; });
    const auto drawn = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawnContent; });
    const auto presented = drm->imagePresented.connect([&](uint64_t, uint64_t) { ++presentedContent; });
    drm->presentationSubmitted = [&](const auto &) { ++submittedContent; };
    cursorOnlyDemand(true);
    cursorPosition = {7, 7};
    drawNext();
    ASSERT_TRUE(events.back().cursorOnly);
    EXPECT_EQ(callbacks, 1);
    EXPECT_EQ(drawnContent, 0);
    EXPECT_EQ(submittedContent, 0);
    actual(events.size() - 1);
    EXPECT_EQ(presentedContent, 0);
    EXPECT_EQ(pacing, paces);
    EXPECT_EQ(paintedCursorNodes.size(), renders);
}

TEST_F(AtomicCursorVrrOutputTest, UnchangedNativeCursorDoesNotInventAnIdenticalKmsFlip)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    actual(events.size() - 1);
    const auto cursorFb = nativeCursorFb();
    ASSERT_NE(cursorFb, 0u);
    const auto images = acquired;
    const auto prepares = prepared;
    const auto realBefore = device.realCommitCount();
    const auto allBefore = device.commits.size();
    const auto eventsBefore = events.size();
    int callbacks = 0;
    const auto callback = drm->frameCallbacksDue.connect([&] { ++callbacks; });
    cursorOnlyDemand(true);
    // A new CPU snapshot with identical pixels and placement is not
    // new native work. It must not issue even a redundant TEST_ONLY.
    cursorPixels = std::make_shared<render::CursorImageStorage>(*cursorPixels);
    drm->scheduleFrame(Output::Reason::Scene);
    ASSERT_TRUE(test::runUntil([&] { return callbacks == 1; }, std::chrono::seconds(2)));
    EXPECT_EQ(device.realCommitCount(), realBefore);
    EXPECT_EQ(device.commits.size(), allBefore);
    EXPECT_EQ(events.size(), eventsBefore);
    EXPECT_EQ(nativeCursorFb(), cursorFb);
    EXPECT_EQ(acquired, images);
    EXPECT_EQ(prepared, prepares);
    auto outputContext = context();
    EXPECT_FALSE(drm->cursorFrameDemand(outputContext));
}

TEST_F(AtomicCursorVrrOutputTest, CursorOnlyShapeKeepsBothCursorFramebuffersUntilReceipt)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    actual(events.size() - 1);
    const auto old = nativeCursorFb();
    const auto retainedPrimary = primaryFb();
    const auto renders = paintedCursorNodes.size();
    ASSERT_NE(old, 0u);
    cursorOnlyDemand();
    cursorPixels = std::make_shared<render::CursorImageStorage>(*cursorPixels);
    cursorPixels->pixels[0] = 1;
    drawNext();
    ASSERT_TRUE(events.back().cursorOnly);
    const auto replacement = nativeCursorFb();
    ASSERT_NE(replacement, old);
    EXPECT_EQ(primaryFb(), retainedPrimary);
    EXPECT_EQ(device.liveFramebuffers.size(), 2u);
    actual(events.size() - 1);
    EXPECT_EQ(device.liveFramebuffers, std::vector<uint32_t>{uint32_t(replacement)});
    EXPECT_EQ(paintedCursorNodes.size(), renders);
}

TEST_F(AtomicCursorVrrOutputTest, RejectedCursorOnlyTestRepaintsSoftwareAndRetainsOldLease)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    actual(events.size() - 1);
    const auto old = nativeCursorFb();
    ASSERT_NE(old, 0u);
    const auto retainedPrimary = primaryFb();
    const auto renders = paintedCursorNodes.size();
    const auto buffers = acquired;
    const auto prepares = prepared;
    cursorOnlyDemand();
    cursorPosition = {12, 12};
    int rejected = 0;
    accept = [&](const auto &commit) {
        if (cursorFbIn(commit)) {
            EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
            EXPECT_EQ(propertyValue(commit.request, initialConfig.planeId,
                         initialConfig.planes.front().properties.id("FB_ID")), retainedPrimary);
            EXPECT_EQ(nativeCursorFb(), old);
            ++rejected;
            return false;
        }
        return true;
    };
    drawNext();
    EXPECT_EQ(rejected, 1);
    ASSERT_FALSE(events.back().cursorOnly);
    EXPECT_EQ(nativeCursorFb(), 0u);
    EXPECT_NE(primaryFb(), retainedPrimary);
    EXPECT_EQ(paintedCursorNodes.size(), renders + 1);
    EXPECT_EQ(paintedCursorNodes.back(), 0u);
    EXPECT_EQ(acquired, buffers + 1);
    EXPECT_EQ(prepared, prepares + 1);
    EXPECT_EQ(device.liveFramebuffers, std::vector<uint32_t>{uint32_t(old)});
    actual(events.size() - 1);
    EXPECT_TRUE(device.liveFramebuffers.empty());
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(AtomicCursorVrrOutputTest, CursorOnlyTimeoutDoesNotDiscardNonexistentClientImage)
{
    ASSERT_NO_FATAL_FAILURE(configureAtomicCursor());
    drawNext();
    actual(events.size() - 1);
    ASSERT_NE(nativeCursorFb(), 0u);
    cursorOnlyDemand();
    cursorPosition = {6, 6};
    int discardedContent = 0;
    const auto discarded = drm->frameDiscarded.connect([&](uint64_t) { ++discardedContent; });
    drm->setFlipTimeout(std::chrono::milliseconds(30));
    drawNext();
    ASSERT_TRUE(events.back().cursorOnly);
    ASSERT_TRUE(test::runUntil([&] { return !drm->isEnabled(); }, std::chrono::seconds(2)));
    EXPECT_EQ(discardedContent, 0);
    EXPECT_EQ(nativeCursorFb(), 0u);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // proven Off, no fake client image
}

TEST_F(ExperimentalVrrOutputTest, PrivateFixedAdaptiveAndReanchorNeverEstablishOrCaptureFifoPacing)
{
    display::FifoPacingBridge bridge(compositor);
    bridge.bind(*drm);
    bridge.publish({{drm.get(), {"panel", {0, 0, 16, 16}, {16, 16},
                                    {0, 0, 16, 16}, 1.0, 0}}});
    wayland::FifoRegistry advertisement(server, compositor);
    unsigned proof = 0, available = 0, accepted = 0, idle = 0, selected = 0;
    auto discovery = compositor.fifoPacingProven.connect([&] { ++proof; });
    auto availability = drm->fifoPacingAvailabilityChanged.connect([&] { ++available; });
    auto image = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto opportunity = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    configureExperiment();
    ASSERT_FALSE(drm->permitsFifoRoute());
    drm->setFifoRouteSerial(99); // cannot inject a public route into this private owner
    drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t generation) {
        ++selected;
        EXPECT_FALSE(drm->fifoSelectionAvailable(generation));
        EXPECT_EQ(bridge.imageLease(*drm, generation), 0u);
        EXPECT_FALSE(drm->noteFifoSelection(generation));
        renderer.setOutputContext({output.name, base::Rect(drm->size()), drm->size(), 1, 0,
                                   generation});
    });
    const auto privateReceipt = [&] {
        EXPECT_EQ(events.back().fifoClockEpoch, 0u);
        EXPECT_EQ(events.back().fifoSubmitStarted, render::OutputScheduler::Time {});
        actual(events.size() - 1);
        EXPECT_FALSE(drm->fifoPacingAvailable());
        EXPECT_FALSE(compositor.hasProvenFifoPacing());
    };
    ASSERT_TRUE(drm->enable()); // initial private Fixed
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    privateReceipt();
    for (int i = 0; i < 3; ++i) {
        drawNext();
        privateReceipt();
    }
    drawNext(); // actual accepted adaptive transition
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    privateReceipt();
    route = false;
    const auto before = events.size();
    drm->revalidateVrrRoute();
    ASSERT_TRUE(waitEvents(before + 1)); // accepted return to fixed; real reanchor not yet measured
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_FALSE(drm->fifoPacingAvailable());
    privateReceipt();
    drawNext();
    privateReceipt();
    EXPECT_EQ(selected, 7u);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_FALSE(compositor.hasProvenFifoPacing());
    EXPECT_EQ(proof, 0u);
    EXPECT_EQ(available, 0u);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(idle, 0u);
    drm->setBeginFrameCallback([](double) { return render::FrameDemand::None; });
    const auto count = events.size();
    drm->requestFifoOpportunity();
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), count);
}

TEST_F(ExperimentalVrrOutputTest, NonAdmittedOrdinaryFixedRouteStillProvesFifoAndCannotBecomePrivateAfterUse)
{
    configureExperiment(false); // requested, but not a single eligible physical route
    ASSERT_TRUE(drm->permitsFifoRoute());
    ASSERT_TRUE(drm->enable());
    actual(0);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    EXPECT_NE(events.front().fifoClockEpoch, 0u);
    drm->disable();
    EXPECT_FALSE(drm->fifoPacingAvailable());
    drm->setVrrRouteQuery([] { return true; }, true);
    EXPECT_TRUE(drm->permitsFifoRoute()); // only a fresh allocation may enter private ownership
    EXPECT_FALSE(drm->waitingForPrivateNativeCursorClear());
}

TEST_F(ExperimentalVrrOutputTest, ProspectivePrivateReservationPublishesOnlyAcceptedModeset)
{
    configureExperiment(false); // binding does not reserve from connector inventory
    route = false; // old published layout is not yet the prospective singleton
    const std::vector<Output::Configuration> change {{drm.get(), drm->mode(), true, false, true}};
    const auto &cursor = initialConfig.planes.back();
    const auto cursorFb = cursor.properties.id("FB_ID");
    const auto cursorCrtc = cursor.properties.id("CRTC_ID");
    const auto expectUnchanged = [&] {
        EXPECT_TRUE(drm->permitsFifoRoute());
        EXPECT_FALSE(drm->isEnabled());
        EXPECT_FALSE(drm->usesPrivateCursorPolicy());
        EXPECT_EQ(drm->nativeEpoch(), 0u);
        EXPECT_EQ(device.setCursorCalls, 0);
        EXPECT_EQ(device.currentPlanes.at(kCursorPlane).value("FB_ID"), 5678u);
        EXPECT_EQ(acquired, released);
        EXPECT_FALSE(*lifetimeFault);
    };
    const auto expectDetach = [&](const auto &commit) {
        bool fbFound = false, crtcFound = false;
        EXPECT_EQ(propertyValue(commit.request, kCursorPlane, cursorFb, &fbFound), 0u);
        EXPECT_EQ(propertyValue(commit.request, kCursorPlane, cursorCrtc, &crtcFound), 0u);
        EXPECT_TRUE(fbFound);
        EXPECT_TRUE(crtcFound);
        expectFixed(commit.request);
    };

    ASSERT_TRUE(Output::configure(change, true));
    ASSERT_EQ(device.commits.size(), 1u);
    expectDetach(device.commits.back());
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_ATOMIC_TEST_ONLY);
    expectUnchanged();

    accept = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    ASSERT_FALSE(Output::configure(change, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    expectDetach(device.commits.back());
    expectUnchanged();

    accept = [&](const auto &commit) {
        expectDetach(commit);
        EXPECT_TRUE(drm->permitsFifoRoute()); // neither test nor entering actual ioctl publishes
        EXPECT_FALSE(drm->usesPrivateCursorPolicy());
        return true;
    };
    const bool configured = Output::configure(change, false);
    accept = {};
    ASSERT_TRUE(configured);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(drm->usesPrivateCursorPolicy());
    EXPECT_FALSE(drm->permitsFifoRoute());
    EXPECT_TRUE(drm->privateSoftwareCursorReady());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(device.currentPlanes.at(kCursorPlane).value("FB_ID"), 0u);
    EXPECT_EQ(device.currentPlanes.at(kCursorPlane).value("CRTC_ID"), 0u);
    EXPECT_EQ(device.setCursorCalls, 0); // no inherited legacy cursor ioctl
    EXPECT_EQ(acquired - released, 1);
}

TEST_F(ExperimentalVrrOutputTest, MultiplePristineReservationsAreAtomicAndObservationalUntilCommit)
{
    configureExperiment(false);
    auto peer = privateCandidatePeer();
    ASSERT_TRUE(peer);
    const std::vector<Output::Configuration> changes {{drm.get(), drm->mode(), true, false, true},
                                                      {peer.get(), peer->mode(), true, false, true}};
    const auto checkUnchanged = [&] {
        EXPECT_FALSE(drm->usesPrivateCursorPolicy());
        EXPECT_FALSE(peer->usesPrivateCursorPolicy());
        EXPECT_TRUE(drm->permitsFifoRoute());
        EXPECT_TRUE(peer->permitsFifoRoute());
        EXPECT_EQ(drm->nativeEpoch(), 0u);
        EXPECT_EQ(peer->nativeEpoch(), 0u);
        EXPECT_EQ(device.currentPlanes.at(kCursorPlane).value("FB_ID"), 5678u);
        EXPECT_EQ(device.currentPlanes.at(kCursorPlane + 10).value("FB_ID"), 5678u);
        EXPECT_EQ(acquired, released);
        EXPECT_EQ(device.setCursorCalls, 0);
    };
    const auto checkBoth = [&](const auto &commit) {
        expectFixed(commit.request, drm->crtcId());
        expectFixed(commit.request, peer->crtcId());
        for (const auto id : {kCursorPlane, kCursorPlane + 10}) {
            const auto &properties = device.currentPlanes.at(id);
            bool found = false;
            EXPECT_EQ(propertyValue(commit.request, id, properties.id("FB_ID"), &found), 0u);
            EXPECT_TRUE(found);
            EXPECT_EQ(propertyValue(commit.request, id, properties.id("CRTC_ID"), &found), 0u);
            EXPECT_TRUE(found);
        }
    };

    ASSERT_TRUE(Output::configure(changes, true));
    checkBoth(device.commits.back());
    checkUnchanged();
    EXPECT_EQ(device.realCommitCount(), 0u);
    accept = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(changes, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    checkUnchanged();

    accept = {};
    ASSERT_TRUE(Output::configure(changes, false));
    ASSERT_TRUE(drm->usesPrivateCursorPolicy());
    ASSERT_TRUE(peer->usesPrivateCursorPolicy());
    EXPECT_TRUE(drm->privateSoftwareCursorReady());
    EXPECT_TRUE(peer->privateSoftwareCursorReady());
    EXPECT_FALSE(drm->permitsFifoRoute());
    EXPECT_FALSE(peer->permitsFifoRoute());
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(acquired - released, 2);
    checkBoth(device.commits.back());
}

TEST_F(ExperimentalVrrOutputTest, PartialMultiDeviceAdmissionKeepsOnlyAcceptedPrivateOwner)
{
    configureExperiment(false);
    cutefish::testing::FakeDrmDevice other;
    for (const auto &plane : initialConfig.planes)
        other.currentPlanes.emplace(plane.id, plane.properties);
    auto peer = secondOutput(false, &other);
    ASSERT_TRUE(peer);
    peer->setExperimentalVrr(true);
    peer->setVrrRouteQuery([] { return true; }, false);
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    const bool configured = Output::configure({{drm.get(), drm->mode(), true, false, true},
                                               {peer.get(), peer->mode(), true, false, true}}, false, &status);
    other.commitFilter = {};
    EXPECT_FALSE(configured);
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_TRUE(drm->usesPrivateCursorPolicy()); // the accepted native image remains ours
    EXPECT_FALSE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->acceptedVrrHint()); // no invented compensation hint
    EXPECT_TRUE(peer->permitsFifoRoute());
    EXPECT_FALSE(peer->usesPrivateCursorPolicy());
    EXPECT_EQ(peer->nativeEpoch(), 0u);
    EXPECT_EQ(other.currentPlanes.at(kCursorPlane).value("FB_ID"), 5678u);
    EXPECT_EQ(acquired - released, 1);
    ASSERT_TRUE(drm->retireForReprobe(true));
}

TEST_F(ExperimentalVrrOutputTest, DetachedPrivatePeerDoesNotModesetAnUnchangedAdaptiveCrtc)
{
    configureExperiment(false);
    auto peer = privateCandidatePeer();
    ASSERT_TRUE(peer);
    // Both CRTCs are on the same device. The startup batch explicitly
    // disables the peer, consuming its timing epoch but no public image.
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, false, true},
                                   {peer.get(), peer->mode(), false}}, false));
    ASSERT_TRUE(drm->privateSoftwareCursorReady());
    ASSERT_FALSE(peer->isEnabled());
    ASSERT_GT(peer->nativeEpoch(), 0u);
    ASSERT_FALSE(peer->hasUnconfirmedNativeScanout());
    for (int frame = 0; frame < 5 && drm->acceptedVrrHint() != true; ++frame) {
        ASSERT_NO_FATAL_FAILURE(drawNext());
        ASSERT_NO_FATAL_FAILURE(actual(events.size() - 1));
    }
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    const auto epoch = drm->nativeEpoch();
    device.commits.clear();

    ASSERT_TRUE(Output::configure({{peer.get(), peer->mode(), true, false, true}}, false));
    ASSERT_EQ(device.realCommitCount(), 1u);
    EXPECT_TRUE(peer->usesPrivateCursorPolicy());
    EXPECT_TRUE(peer->privateSoftwareCursorReady());
    EXPECT_EQ(peer->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(drm->nativeEpoch(), epoch);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_TRUE(drm->isEnabled());
    for (const auto &commit : device.commits)
        for (const auto &property : commit.request.properties) {
            EXPECT_NE(property.objectId, drm->crtcId());
            EXPECT_NE(property.objectId, kCursorPlane);
        }
}

TEST_F(ExperimentalVrrOutputTest, UnsupportedCandidateBecomesVerifiedOrdinarySoftwarePeer)
{
    configureExperiment(false);
    auto peer = privateCandidatePeer(false);
    ASSERT_TRUE(peer);
    const std::vector<Output::Configuration> changes {{drm.get(), drm->mode(), true, false, true},
                                                      {peer.get(), peer->mode(), true, false, true}};
    ASSERT_TRUE(Output::configure(changes, true));
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_TRUE(peer->permitsFifoRoute());
    EXPECT_FALSE(peer->ordinarySoftwareCursorReady());

    ASSERT_TRUE(Output::configure(changes, false));
    EXPECT_TRUE(drm->usesPrivateCursorPolicy());
    EXPECT_TRUE(drm->privateSoftwareCursorReady());
    EXPECT_TRUE(peer->permitsFifoRoute());
    EXPECT_TRUE(peer->ordinarySoftwareCursorReady());
    EXPECT_EQ(device.currentPlanes.at(kCursorPlane + 10).value("CRTC_ID"), 0u);
    EXPECT_EQ(device.currentPlanes.at(kCursorPlane + 10).value("FB_ID"), 0u);
    EXPECT_EQ(device.setCursorCalls, 0);
}

TEST_F(ExperimentalVrrOutputTest, UnprovedFallbackPeerVetoesOnlyProspectiveExperiment)
{
    configureExperiment(false);
    auto peer = privateCandidatePeer(false);
    ASSERT_TRUE(peer);
    auto &cursor = device.currentPlanes.at(kCursorPlane + 10);
    cursor.insert("CRTC_ID", cursor.id("CRTC_ID"), 999); // another CRTC owns it
    const std::vector<Output::Configuration> changes {{drm.get(), drm->mode(), true, false, true},
                                                      {peer.get(), peer->mode(), true, false, true}};
    ASSERT_TRUE(Output::configure(changes, false)); // ordinary fixed configuration remains allowed
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_TRUE(peer->permitsFifoRoute());
    EXPECT_FALSE(drm->usesPrivateCursorPolicy());
    EXPECT_FALSE(peer->ordinarySoftwareCursorReady());
    EXPECT_EQ(cursor.value("CRTC_ID"), 999u);
    EXPECT_EQ(device.setCursorCalls, 0);
}

TEST_F(ExperimentalVrrOutputTest, ConflictingNonPrimaryPlaneAssignmentsRejectBeforeNativeQuery)
{
    configureExperiment(false);
    // The old fixture offset +2 collides first cursor 13 and peer overlay
    // 13 even though connector, CRTC and primary plane differ.
    auto peer = secondOutput();
    ASSERT_TRUE(peer);
    peer->setExperimentalVrr(true);
    peer->setVrrRouteQuery([] { return true; }, false);
    unsigned reads = 0;
    device.onPlaneRead = [&](uint32_t, backend::DrmPropertyMap &) { ++reads; };
    backend::DrmCommitStatus status;
    const bool accepted = Output::configure({{drm.get(), drm->mode(), true, false, true},
                                             {peer.get(), peer->mode(), true, false, true}}, false, &status);
    device.onPlaneRead = {};
    EXPECT_FALSE(accepted);
    EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    EXPECT_EQ(reads, 0u);
    EXPECT_EQ(device.commits.size(), 0u);
    EXPECT_EQ(acquired, 0);
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_TRUE(peer->permitsFifoRoute());
}

TEST_F(ExperimentalVrrOutputTest, ProspectiveReservationInvalidatedInsideTestDoesNotBecomePrivate)
{
    configureExperiment(false);
    const std::vector<Output::Configuration> change {{drm.get(), drm->mode(), true, false, true}};
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        drm->invalidateVrrNativeAuthority(); // even a loss and reacquire on this turn invalidates
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(change, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->nativeEpoch(), 0u);
    EXPECT_EQ(acquired, released);
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_FALSE(*lifetimeFault);

    accept = {};
    ASSERT_TRUE(Output::configure(change, false)); // no sticky reservation or destroyed cursor
    EXPECT_TRUE(drm->privateSoftwareCursorReady());
}

TEST_F(ExperimentalVrrOutputTest, AcceptedProspectiveReservationRetainsOwnerAcrossAuthorityLoss)
{
    configureExperiment(false);
    const std::vector<Output::Configuration> change {{drm.get(), drm->mode(), true, false, true}};
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            EXPECT_TRUE(drm->permitsFifoRoute());
            active = false;
            drm->disable(); // accepted on the old seat, but cannot claim current cursor/scanout proof
        }
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(change, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_TRUE(drm->usesPrivateCursorPolicy()); // real private owner cannot revert to public
    EXPECT_FALSE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(acquired - released, 1);

    active = true;
    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(acquired, released);
}

TEST_F(ExperimentalVrrOutputTest, ProspectiveReservationCannotPromoteLivePublicAllocation)
{
    configureExperiment(false);
    ASSERT_TRUE(drm->enable());
    actual(0);
    ASSERT_TRUE(drm->fifoPacingAvailable());

    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, false, true}}, false));
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->usesPrivateCursorPolicy());
    EXPECT_FALSE(drm->waitingForPrivateNativeCursorClear());
}

class SharedDeviceFaultTest : public ExperimentalVrrOutputTest, public ::testing::WithParamInterface<bool>
{
protected:
    void prepareChange(Output::Configuration &change, bool secure)
    {
        configureExperiment(false);
        change = {drm.get(), drm->mode(), true, false, false, !GetParam()};
        if (!GetParam())
            return;
        if (secure)
            drm->setSecureScanout(true);
        ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, false, true}}, false));
        change.mode = drm->mode();
        change.mode.clock += 5;
        device.commits.clear();
    }
};

TEST_P(SharedDeviceFaultTest, FaultDuringTestOnlyPreventsRealModeset)
{
    Output::Configuration change {};
    ASSERT_NO_FATAL_FAILURE(prepareChange(change, true));
    if (GetParam()) {
        ASSERT_TRUE(drm->usesPrivateCursorPolicy());
        ASSERT_TRUE(drm->lastPresentedFrameWasSecure());
    }
    const auto nativeEpoch = drm->nativeEpoch();
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        *deviceAuthorityFault = true;
        return true;
    };
    backend::DrmCommitStatus status;
    const bool configured = Output::configure({change}, false, &status);
    accept = {};
    EXPECT_FALSE(configured);
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->nativeEpoch(), nativeEpoch);
    if (GetParam()) {
        EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
        EXPECT_FALSE(drm->permitsFifoRoute());
    } else {
        EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
        EXPECT_EQ(drm->nativeEpoch(), 0u);
        EXPECT_FALSE(Output::configure({change}, false, &status)); // old allocation cannot rebase fault
        EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    }
}

TEST_P(SharedDeviceFaultTest, FaultDuringRealModesetRetainsAcceptedOwner)
{
    Output::Configuration change {};
    ASSERT_NO_FATAL_FAILURE(prepareChange(change, false));
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            bool found = false;
            const auto enabled = propertyValue(commit.request, drm->crtcId(), 21, &found);
            if (GetParam() && found && enabled == 0)
                return false; // native Off cannot yet be established
            *deviceAuthorityFault = true;
        }
        return true;
    };
    backend::DrmCommitStatus status;
    const bool configured = Output::configure({change}, false, &status);
    accept = {};
    EXPECT_FALSE(configured);
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(acquired - released, 1); // accepted image held across failed Off
    if (GetParam()) {
        EXPECT_TRUE(drm->usesPrivateCursorPolicy());
        EXPECT_FALSE(drm->permitsFifoRoute());
        EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    } else {
        EXPECT_EQ(device.realCommitCount(), 1u);
        EXPECT_TRUE(drm->permitsFifoRoute());
        EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
        EXPECT_TRUE(drm->setCursorImage({}));
        EXPECT_EQ(device.setCursorCalls, 0);
    }
    ASSERT_TRUE(drm->retireForReprobe(true));
}

INSTANTIATE_TEST_SUITE_P(Routes, SharedDeviceFaultTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool> &info) {
                             return info.param ? "Private" : "Ordinary";
                         });

TEST_F(ExperimentalVrrOutputTest, FreshOrdinaryPeerCanProveCursorWithPersistentDeviceInhibitor)
{
    *deviceAuthorityFault = true; // already latched before this fresh binding
    configureExperiment(false);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, false, true, true}}, false));
    EXPECT_FALSE(drm->usesPrivateCursorPolicy()); // persistent flag still inhibits private admission
    EXPECT_TRUE(drm->permitsFifoRoute());
    ASSERT_TRUE(drm->ordinarySoftwareCursorReady()); // verified fresh ordinary modeset on new allocation
    EXPECT_TRUE(drm->setCursorImage({})); // global software policy excludes legacy writes
    EXPECT_EQ(device.setCursorCalls, 0);
}

TEST_F(ExperimentalVrrOutputTest, OldOrdinaryPeerCannotReproveOrRestoreAfterSharedFault)
{
    configureExperiment(false);
    const std::vector<Output::Configuration> change {{drm.get(), drm->mode(), true, false, false, true}};
    ASSERT_TRUE(Output::configure(change, false));
    ASSERT_TRUE(drm->ordinarySoftwareCursorReady());
    *deviceAuthorityFault = true;
    EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    const auto writes = device.realCommitCount();
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(change, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), writes);
    drm->restoreOrdinaryHardwareCursor();
    const uint8_t pixels[] = {255, 255, 255, 255};
    EXPECT_TRUE(drm->setCursorImage({pixels, {1, 1}, 4, {0, 0}}));
    EXPECT_EQ(device.setCursorCalls, 0); // cannot release old uncertain peer to legacy hardware
}

TEST_F(ExperimentalVrrOutputTest, OrdinaryPeerMustProveAndCommitNativeCursorDetach)
{
    configureExperiment(false);
    const std::vector<Output::Configuration> change {{drm.get(), drm->mode(), true, false, false, true}};
    const auto &cursor = initialConfig.planes.back();
    const auto cursorCrtcId = cursor.properties.id("CRTC_ID");
    const auto cursorFbId = cursor.properties.id("FB_ID");
    auto &properties = device.currentPlanes.at(kCursorPlane);
    // Invisible in our legacy object does not mean unused or assigned to us.
    properties.insert("CRTC_ID", cursorCrtcId, 999);
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(change, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.commits.size(), 0u);
    EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
    EXPECT_EQ(properties.value("CRTC_ID"), 999u);

    properties.insert("CRTC_ID", cursorCrtcId, 7);
    ASSERT_TRUE(Output::configure(change, true));
    EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
    EXPECT_EQ(properties.value("FB_ID"), 5678u);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, kCursorPlane, cursorFbId, &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_EQ(propertyValue(device.commits.back().request, kCursorPlane, cursorCrtcId, &found), 0u);
    EXPECT_TRUE(found);

    accept = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(Output::configure(change, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
    EXPECT_EQ(properties.value("FB_ID"), 5678u);
    EXPECT_EQ(device.setCursorCalls, 0);

    accept = {};
    ASSERT_TRUE(Output::configure(change, false));
    ASSERT_TRUE(drm->ordinarySoftwareCursorReady());
    EXPECT_TRUE(drm->permitsFifoRoute()); // peer cursor policy does not create private ownership
    EXPECT_EQ(properties.value("FB_ID"), 0u);
    EXPECT_EQ(properties.value("CRTC_ID"), 0u);
    const uint8_t pixels[] = {255, 255, 255, 255};
    render::CursorImage image;
    image.pixels = pixels;
    image.size = {1, 1};
    image.stride = 4;
    EXPECT_TRUE(drm->setCursorImage(image)); // consume without a legacy write
    EXPECT_EQ(device.setCursorCalls, 0);
    drm->restoreOrdinaryHardwareCursor();
    EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
    ASSERT_TRUE(drm->setCursorImage(image));
    EXPECT_EQ(device.setCursorCalls, 1);
}

TEST_F(ExperimentalVrrOutputTest, OrdinaryPeerUnconfirmedAfterAcceptedModesetDoesNotRenderOrProgramCursor)
{
    configureExperiment(false);
    const std::vector<Output::Configuration> change {{drm.get(), drm->mode(), true, false, false, true}};
    const auto &cursor = initialConfig.planes.back();
    const auto cursorFbId = cursor.properties.id("FB_ID");
    const auto cursorCrtcId = cursor.properties.id("CRTC_ID");
    device.onPlaneRead = [&](uint32_t id, backend::DrmPropertyMap &properties) {
        if (id == kCursorPlane && device.realCommitCount()) {
            // Accepted ioctl, but the actual current plane still cannot
            // establish detach. Never publish this as safe software cursor.
            properties.insert("FB_ID", cursorFbId, 5678);
            properties.insert("CRTC_ID", cursorCrtcId, 7);
        }
    };
    backend::DrmCommitStatus status;
    const bool configured = Output::configure(change, false, &status);
    device.onPlaneRead = {};
    EXPECT_FALSE(configured);
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_FALSE(drm->ordinarySoftwareCursorReady());
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_EQ(acquired - released, 1); // the accepted framebuffer is still owned
    EXPECT_TRUE(drm->setCursorImage({}));
    EXPECT_EQ(device.setCursorCalls, 0);
    const auto count = events.size();
    drm->scheduleFrame(Output::Reason::Surface);
    test::runFor(std::chrono::milliseconds(40));
    EXPECT_EQ(events.size(), count);
}

TEST_F(ExperimentalVrrOutputTest, StartupAuthorityCannotSelectRequestedOrAdmittedPrivateRoute)
{
    auto lower = drm->mode();
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    const std::vector<Output::Configuration> change {{drm.get(), lower, true}};
    const auto authority = [] { return true; };
    backend::DrmCommitStatus status;
    drm->setExperimentalVrr(true, lifetimeFault);
    drm->setVrrRouteQuery([] { return true; }, false); // requested, not admitted
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->permitsStartupLowRefresh());
    EXPECT_FALSE(Output::configure(change, true, &status, nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_FALSE(Output::configure(change, false, &status, nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.commits.size(), 0u);

    configureExperiment(); // pristine native allocation can enter private policy
    ASSERT_TRUE(drm->usesPrivateCursorPolicy());
    EXPECT_FALSE(drm->permitsStartupLowRefresh());
    EXPECT_FALSE(Output::configure(change, true, &status, nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_FALSE(Output::configure(change, false, &status, nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.commits.size(), 0u);
    EXPECT_EQ(acquired, 0);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false)); // no authority: ordinary V2 path
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_TRUE(drm->usesPrivateCursorPolicy());
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, StartupAuthorityCallbackCannotAdmitPrivateOrAuthorizeLower)
{
    auto lower = drm->mode();
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    bool called = false;
    const auto authority = [&] {
        if (!std::exchange(called, true)) {
            drm->setExperimentalVrr(true, lifetimeFault);
            drm->setVrrRouteQuery([] { return true; }, true);
            EXPECT_TRUE(drm->permitsFifoRoute()); // configuring guard prevents admission
            EXPECT_FALSE(drm->permitsStartupLowRefresh());
        }
        return true; // the predicate itself must not lend stale authority
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), lower, true}}, false, &status,
                                   nullptr, nullptr, authority));
    EXPECT_TRUE(called);
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.commits.size(), 0u);
    EXPECT_EQ(acquired, 0);
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_EQ(drm->nativeEpoch(), 0u);
    drm->setVrrRouteQuery([] { return true; }, true); // after the guard, still a pristine allocation
    EXPECT_TRUE(drm->usesPrivateCursorPolicy());
}

TEST_F(ExperimentalVrrOutputTest, ReentrantVrrRequestDuringStartupCommitTestCannotReachRealModeset)
{
    const auto original = drm->mode();
    auto lower = original;
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    const std::vector<Output::Configuration> change {{drm.get(), lower, true}};
    const auto authority = [] { return true; };
    backend::DrmCommitStatus status;
    ASSERT_TRUE(Output::configure(change, true, &status, nullptr, nullptr, authority));
    ASSERT_EQ(device.realCommitCount(), 0u);
    device.commits.clear();
    bool nested = false;
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        nested = true;
        drm->setExperimentalVrr(true, lifetimeFault);
        drm->setVrrRouteQuery([] { return true; }, true);
        EXPECT_TRUE(drm->permitsFifoRoute());
        EXPECT_FALSE(drm->permitsStartupLowRefresh());
        return true;
    };
    EXPECT_FALSE(Output::configure(change, false, &status, nullptr, nullptr, authority));
    EXPECT_TRUE(nested);
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->mode().clock, original.clock);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_EQ(drm->nativeEpoch(), 0u);
    accept = {};
    drm->setVrrRouteQuery([] { return true; }, true);
    EXPECT_TRUE(drm->usesPrivateCursorPolicy()); // admission only on the original untouched route
}

TEST_F(ExperimentalVrrOutputTest, VrrRequestAfterAcceptedStartupLowerRestoresSameOrdinaryNativeRoute)
{
    const auto original = drm->mode();
    auto lower = original;
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    const auto authority = [] { return true; };
    bool requested = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && !std::exchange(requested, true)) {
            drm->setExperimentalVrr(true, lifetimeFault);
            drm->setVrrRouteQuery([] { return true; }, true);
            EXPECT_TRUE(drm->permitsFifoRoute()); // private owner cannot arise during ordinary commit
            EXPECT_FALSE(drm->permitsStartupLowRefresh());
        }
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), lower, true}}, false, &status,
                                   nullptr, nullptr, authority));
    EXPECT_TRUE(requested);
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    ASSERT_EQ(device.realCommitCount(), 2u); // real lower, then its ordinary prior disabled route
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_EQ(drm->mode().clock, original.clock);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_EQ(acquired, released);
    accept = {};
    drm->setVrrRouteQuery([] { return true; }, true);
    EXPECT_TRUE(drm->permitsFifoRoute()); // actual prior native work is not a pristine allocation
    // A complete prospective batch cannot turn this compensated ordinary
    // allocation into a private route, even though it is now verified Off.
    ASSERT_TRUE(Output::configure({{drm.get(), original, true, false, true}}, false));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->usesPrivateCursorPolicy());
}

TEST_F(ExperimentalVrrOutputTest, StartupLowerAcceptedBeforeLockAndSeatLossCannotCompensateOrClaimSecure)
{
    auto lower = drm->mode();
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    const auto authority = [&] { return active; };
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            drm->setSecureScanout(true);
            active = false; // lost native authority; the accepted image remains owned
        }
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), lower, true}}, false, &status,
                                   nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 1u); // no stale compensation
    EXPECT_EQ(drm->mode().clock, lower.clock);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(acquired - released, 1); // accepted owner retained
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->permitsFifoRoute());
    EXPECT_FALSE(drm->fifoPacingAvailable());
    accept = {};
    active = true;
}

TEST_F(ExperimentalVrrOutputTest, ThreeActualPrivateFlipsQualifySameImageHintAndFixedExit)
{
    ASSERT_NO_FATAL_FAILURE(qualify());
    device.commits.clear();
    drawNext();
    ASSERT_EQ(device.commits.size(), 2u);
    ASSERT_TRUE(device.commits[0].flags & DRM_MODE_ATOMIC_TEST_ONLY);
    ASSERT_TRUE(hint(device.commits[0], true));
    ASSERT_TRUE(hint(device.commits[1], true));
    const auto tested = propertyValue(device.commits[0].request, 10, 1);
    EXPECT_NE(tested, 0u);
    EXPECT_EQ(propertyValue(device.commits[1].request, 10, 1), tested);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    actual(events.size() - 1);

    device.commits.clear();
    route = false; // Capture/topology/policy veto.
    const auto before = events.size();
    drm->revalidateVrrRoute();
    ASSERT_TRUE(waitEvents(before + 1));
    ASSERT_EQ(device.commits.size(), 2u);
    EXPECT_TRUE(hint(device.commits[0], false));
    EXPECT_TRUE(hint(device.commits[1], false));
    EXPECT_EQ(propertyValue(device.commits[0].request, 10, 1),
              propertyValue(device.commits[1].request, 10, 1));
    actual(before); // Actual fixed reanchor, not the blocking request alone.
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    drawNext();
    actual(events.size() - 1);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_EQ(storage->references, 0);
}

TEST_F(ExperimentalVrrOutputTest, RejectedEnableTestLatchesFixedPrivateFallback)
{
    ASSERT_NO_FATAL_FAILURE(qualify());
    int attempted = 0;
    accept = [&](const auto &commit) {
        if (hint(commit, true)) {
            ++attempted;
            EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
            return false;
        }
        return true;
    };
    for (int i = 0; i < 5; ++i) {
        drawNext();
        actual(events.size() - 1);
    }
    EXPECT_EQ(attempted, 1);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(storage->references, 0);
}

TEST_F(ExperimentalVrrOutputTest, RejectedRealEnableDoesNotPublishAdaptiveHint)
{
    ASSERT_NO_FATAL_FAILURE(qualify());
    int tests = 0, real = 0;
    accept = [&](const auto &commit) {
        if (!hint(commit, true))
            return true;
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            ++tests;
            return true;
        }
        ++real;
        return false;
    };
    drawNext(); // Fixed private fallback only after rejected real transition.
    actual(events.size() - 1);
    EXPECT_EQ(tests, 1);
    EXPECT_EQ(real, 1);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, EligibilityLostAfterTestPreventsRealEnable)
{
    ASSERT_NO_FATAL_FAILURE(qualify());
    int tests = 0, real = 0;
    accept = [&](const auto &commit) {
        if (!hint(commit, true))
            return true;
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            ++tests;
            route = false;
        } else {
            ++real;
        }
        return true;
    };
    drawNext();
    actual(events.size() - 1);
    EXPECT_EQ(tests, 1);
    EXPECT_EQ(real, 0);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, LostFlipRetainsBothImagesUntilVerifiedOff)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setFlipTimeout(std::chrono::milliseconds(20));
    drawNext(); // A real image was submitted, but no event arrives.
    const int beforeReleased = released;
    const int beforePacing = pacing;
    accept = [&](const auto &commit) {
        bool found = false;
        const auto active = propertyValue(commit.request, 7, 21, &found);
        return !(found && active == 0); // Refuse the blocking recovery-off request.
    };
    test::runFor(std::chrono::milliseconds(80));
    EXPECT_EQ(released, beforeReleased);
    EXPECT_EQ(pacing, beforePacing);
    EXPECT_TRUE(drm->isEnabled()); // Not proven dark.
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(drm->acceptedVrrHint());
    const auto beforeEvents = events.size();
    drm->scheduleFrame(Output::Reason::Surface);
    test::runFor(std::chrono::milliseconds(40));
    EXPECT_EQ(events.size(), beforeEvents);

    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(released, beforeReleased + 2);
    expectFixed(device.commits.back().request);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &found), 0u);
    EXPECT_TRUE(found);
}

TEST_F(ExperimentalVrrOutputTest, InvalidActualTimestampIsNotALatchOrPresentation)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    const int beforePacing = pacing;
    const int beforeReleased = released;
    actual(events.size() - 1, -std::chrono::seconds(1));
    EXPECT_EQ(pacing, beforePacing);
    EXPECT_EQ(released, beforeReleased + 2); // Receipt retires old owner; verified Off retires new.
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}


TEST_F(ExperimentalVrrOutputTest, LegalFuturePhaseRetiresNativeOwnerBeforePresentationAndDoesNotFault)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    frozenClock = std::chrono::steady_clock::now() + clockOffset;
    const auto before = *frozenClock;
    const auto stamp = std::chrono::floor<std::chrono::microseconds>(before)
            + std::chrono::microseconds(159);
    ASSERT_GT(stamp, before);
    const auto micros = stamp.time_since_epoch().count();
    const auto cookie = events.back(); // safe copy for duplicate fixture
    auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
    ASSERT_NE(raw, nullptr);
    const int oldPacing = pacing, oldReleased = released;
    const auto writes = device.realCommitCount();
    const auto completions = statCounter(*drm, "unique-completions");
    uint64_t presentedNs = 0;
    int images = 0, discarded = 0;
    auto presented = drm->imagePresented.connect([&](uint64_t frame, uint64_t nanos) {
        EXPECT_EQ(frame, cookie.frame);
        presentedNs = nanos;
        ++images;
    });
    auto discard = drm->frameDiscarded.connect([&](uint64_t frame) {
        if (frame == cookie.frame)
            ++discarded;
    });

    // Actual kernel cookie/CRTC, exact +159 us phase. No event-loop turn
    // or time advance yet: old native ownership ends here, not feedback.
    Output::dispatchPageFlip(raw, 7, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    const auto releasedAtReceipt = released;
    const auto completionsAtReceipt = statCounter(*drm, "unique-completions");
    const auto imagesAtReceipt = images, pacingAtReceipt = pacing;
    const bool secureAtReceipt = drm->lastPresentedFrameWasSecure();
    const bool enabledAtReceipt = drm->isEnabled(), faultAtReceipt = *lifetimeFault;
    const auto writesAtReceipt = device.realCommitCount();

    // Duplicate fixture dispatch cannot replace the stored native stamp.
    // Neither dispatch spins the event loop. Snapshot synchronously and
    // advance the fake clock before processing the actual timerfd wake;
    // a deliberately frozen test clock must not trigger an early wake.
    Output::dispatchPageFlip(cookie, uint32_t(micros / 1000000) + 5,
                             uint32_t(micros % 1000000), sequence + 1);
    const auto duplicateCompletions = statCounter(*drm, "unique-completions");
    const auto duplicateReleased = released;
    *frozenClock = stamp + std::chrono::microseconds(1);
    EXPECT_EQ(releasedAtReceipt, oldReleased + 1);
    EXPECT_EQ(completionsAtReceipt, completions + 1);
    EXPECT_EQ(imagesAtReceipt, 0);
    EXPECT_EQ(pacingAtReceipt, oldPacing);
    EXPECT_FALSE(secureAtReceipt);
    EXPECT_TRUE(enabledAtReceipt);
    EXPECT_FALSE(faultAtReceipt);
    EXPECT_EQ(writesAtReceipt, writes);
    EXPECT_EQ(duplicateCompletions, completions + 1);
    EXPECT_EQ(duplicateReleased, oldReleased + 1);
    ASSERT_TRUE(test::runUntil([&] { return images == 1; }));
    EXPECT_EQ(presentedNs, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           stamp.time_since_epoch()).count()));
    EXPECT_EQ(discarded, 0);
    EXPECT_EQ(pacing, oldPacing + 1);
    EXPECT_EQ(released, oldReleased + 1);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
}

TEST_F(ExperimentalVrrOutputTest, FixedReanchorAcceptsFuturePhaseWithinOldVariableInterval)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    route = false;
    const auto next = events.size();
    drm->revalidateVrrRoute();
    ASSERT_TRUE(waitEvents(next + 1));
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    // Fake mode's nominal blank is 2.667 ms, but a first fixed-reanchor
    // image may complete across the previous variable blank. Four ms is
    // inside the conservative former nominal refresh interval, not blank.
    frozenClock = std::chrono::steady_clock::now() + clockOffset;
    const auto stamp = std::chrono::floor<std::chrono::microseconds>(*frozenClock)
            + std::chrono::milliseconds(4);
    const auto micros = stamp.time_since_epoch().count();
    const int oldPacing = pacing, oldReleased = released;
    auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
    ASSERT_NE(raw, nullptr);
    Output::dispatchPageFlip(raw, 7, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    const auto pacingAtReceipt = pacing, releasedAtReceipt = released;
    *frozenClock = stamp + std::chrono::microseconds(1);
    EXPECT_EQ(pacingAtReceipt, oldPacing);
    EXPECT_EQ(releasedAtReceipt, oldReleased + 1);
    ASSERT_TRUE(test::runUntil([&] { return pacing == oldPacing + 1; }));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_FALSE(*timingFault);
}

TEST_F(ExperimentalVrrOutputTest, LockCancelsFuturePresentationAfterNativeOwnerRelease)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    frozenClock = std::chrono::steady_clock::now() + clockOffset;
    const auto stamp = std::chrono::floor<std::chrono::microseconds>(*frozenClock)
            + std::chrono::microseconds(159);
    const auto micros = stamp.time_since_epoch().count();
    const auto cookie = events.back();
    const int oldPacing = pacing, oldReleased = released;
    int discarded = 0, images = 0;
    auto discard = drm->frameDiscarded.connect([&](uint64_t frame) {
        if (frame == cookie.frame)
            ++discarded;
    });
    auto presented = drm->imagePresented.connect([&](uint64_t, uint64_t) { ++images; });
    auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
    ASSERT_NE(raw, nullptr);
    Output::dispatchPageFlip(raw, 7, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    ASSERT_EQ(released, oldReleased + 1);
    EXPECT_EQ(images, 0);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());

    drm->setSecureScanout(true);
    EXPECT_EQ(discarded, 1);
    EXPECT_EQ(released, oldReleased + 2); // exactly old then new
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // verified native Off
    EXPECT_FALSE(*lifetimeFault); // intentional recovery
    *frozenClock = stamp + std::chrono::seconds(1);
    test::runFor(std::chrono::milliseconds(10));
    EXPECT_EQ(discarded, 1);
    EXPECT_EQ(images, 0);
    EXPECT_EQ(pacing, oldPacing);
}

TEST_F(ExperimentalVrrOutputTest, WrongKernelCrtcDoesNotConsumeExpectedCookieOrReleaseOwner)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    std::vector<std::unique_ptr<Output::FlipEvent>> retired;
    drm->setEventRetirementHandler([&](auto event) { retired.push_back(std::move(event)); });
    const auto oldPacing = pacing, oldReleased = released;
    auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
    ASSERT_NE(raw, nullptr);
    const auto stamp = std::chrono::floor<std::chrono::microseconds>(
            std::chrono::steady_clock::now() + clockOffset);
    const auto micros = stamp.time_since_epoch().count();
    Output::dispatchPageFlip(raw, 8, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(released, oldReleased + 2); // verified Off, not wrong CRTC
    EXPECT_TRUE(*lifetimeFault);
    ASSERT_EQ(retired.size(), 1u);
    EXPECT_EQ(retired.front().get(), raw);
    EXPECT_FALSE(retired.front()->delivered);
    EXPECT_FALSE(retired.front()->output);
    EXPECT_EQ(retired.front()->expectedCrtcId, 7u);
    // Use the actual retired production dispatcher. A second wrong-CRTC
    // callback in a later batch must not make this cookie collectible.
    Output::dispatchPageFlip(raw, 8, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    EXPECT_FALSE(retired.front()->delivered);
    Output::dispatchPageFlip(raw, 7, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    EXPECT_TRUE(retired.front()->delivered);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(released, oldReleased + 2);
    drm->setEventRetirementHandler({});
}

TEST_F(ExperimentalVrrOutputTest, ReceiptSessionQueryCannotReplaceOwnerOrAcknowledgeStaleSecurity)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
    ASSERT_NE(raw, nullptr);
    const auto stamp = std::chrono::floor<std::chrono::microseconds>(
            std::chrono::steady_clock::now() + clockOffset);
    const auto micros = stamp.time_since_epoch().count();
    const int oldPacing = pacing, oldReleased = released;
    const auto oldWrites = device.realCommitCount();
    bool entered = false;
    activeQuery = [&] {
        if (!entered) {
            entered = true;
            drm->setSecureScanout(true);
            // The native query is adversarially reentrant but the receipt
            // owns its transaction. No old owner or nested Off yet.
            EXPECT_EQ(released, oldReleased);
            EXPECT_EQ(device.realCommitCount(), oldWrites);
        }
        return active;
    };
    Output::dispatchPageFlip(raw, 7, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    activeQuery = {};
    EXPECT_TRUE(entered);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(released, oldReleased + 2); // only verified Off releases both
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(*lifetimeFault); // intentional lock, intact authority
}

TEST_F(ExperimentalVrrOutputTest, DuplicateSequenceIsNotQualificationOrPresentation)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    const int beforePacing = pacing;
    --sequence;
    actual(events.size() - 1); // Same counter as the last actual event.
    EXPECT_EQ(pacing, beforePacing);
    EXPECT_FALSE(drm->isEnabled());
}

TEST_F(ExperimentalVrrOutputTest, PartialNativeModeChangeDoesNotRestoreOldAdaptiveHint)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    device.commits.clear();
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    auto mode = drm->mode();
    mode.clock += 5;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true},
                                   {second.get(), mode, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.realCommitCount(), 1u);
    expectFixed(device.commits.back().request);
    EXPECT_FALSE(drm->acceptedVrrHint()); // Recovery required, not an invented old hint.
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
}

TEST_F(ExperimentalVrrOutputTest, AdaptiveDeviceReturnsFixedBeforeAnotherDeviceIsEnabled)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    route = false;
    std::vector<std::string> writes;
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            expectFixed(commit.request);
            writes.push_back("fixed");
        }
        return true;
    };
    other.commitFilter = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            EXPECT_EQ(writes, (std::vector<std::string> {"fixed"}));
            writes.push_back("second");
        }
        return true;
    };
    // Enumeration order is deliberately opposite native timing dependency.
    const bool configured = Output::configure({{second.get(), second->mode(), true},
                                               {drm.get(), drm->mode(), true}}, false);
    accept = {};
    other.commitFilter = {};
    ASSERT_TRUE(configured);
    EXPECT_EQ(writes, (std::vector<std::string> {"fixed", "second"}));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(second->isEnabled());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_FALSE(drm->permitsFifoRoute());
}

TEST_F(ExperimentalVrrOutputTest, RejectedDisableHintDoesNotContinueAdaptiveFrames)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    route = false;
    int rejected = 0;
    accept = [&](const auto &commit) {
        if ((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && hint(commit, false)) {
            ++rejected;
            return false;
        }
        return true;
    };
    const int beforePacing = pacing;
    drm->revalidateVrrRoute();
    test::runFor(std::chrono::milliseconds(100));
    EXPECT_EQ(rejected, 1);
    EXPECT_FALSE(drm->isEnabled()); // Verified blocking off recovery was accepted.
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(pacing, beforePacing);
}

TEST_F(ExperimentalVrrOutputTest, BlockingModesetTestsDoNotChangeHintAndRealModeReturnsFixed)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    auto mode = drm->mode();
    mode.clock += 5;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, true));
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    const auto before = events.size();
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    ASSERT_TRUE(waitEvents(before + 1));
    actual(before);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
}

TEST_F(ExperimentalVrrOutputTest, LockDuringPendingPrivateFrameDoesNotClaimSecureOnFailedOff)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    const auto beforeReleased = released;
    accept = [&](const auto &commit) {
        bool found = false;
        const auto active = propertyValue(commit.request, 7, 21, &found);
        return !(found && active == 0);
    };
    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, beforeReleased);
    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(released, beforeReleased + 2);
}

TEST_F(ExperimentalVrrOutputTest, UnsupportedCounterTripsLifetimeCircuitBreakerAcrossReprobe)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    sequence = UINT32_MAX;
    actual(0); // First zero without observed wrap cannot qualify a real clock.
    ASSERT_FALSE(drm->isEnabled());
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // Real blocking off.
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    cutefish::testing::FakeDrmDevice other;
    auto replacement = secondOutput(false, &other);
    ASSERT_TRUE(replacement);
    replacement->setExperimentalVrr(true, lifetimeFault);
    replacement->setVrrRouteQuery([] { return true; }, true);
    EXPECT_NE(replacement->statsLine().find("experimental-vrr-private false"), std::string::npos);
    EXPECT_NE(replacement->statsLine().find("experimental-vrr-lifetime-fault true"), std::string::npos);
    ASSERT_TRUE(replacement->enable());
    EXPECT_EQ(replacement->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, CountedNativeSequenceCanWrap)
{
    configureExperiment();
    sequence = UINT32_MAX - 1;
    ASSERT_TRUE(drm->enable());
    actual(0); // UINT32_MAX.
    drawNext();
    actual(events.size() - 1); // Observed wrap through zero.
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(ExperimentalVrrOutputTest, LockPolicyChangeInOrdinaryAcceptedCommitRecoversBeforePresenting)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    const auto beforePacing = pacing;
    bool changed = false;
    accept = [&](const auto &commit) {
        if (!changed && (commit.flags & DRM_MODE_ATOMIC_NONBLOCK)) {
            changed = true;
            drm->setSecureScanout(true);
        }
        return true;
    };
    drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(test::runUntil([&] { return changed && !drm->isEnabled(); },
                              std::chrono::milliseconds(1000)));
    EXPECT_EQ(pacing, beforePacing);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // Verified off, never old pixels.
    expectFixed(device.commits.back().request);
    bool present = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &present), 0u);
    EXPECT_TRUE(present);
}

TEST_F(ExperimentalVrrOutputTest, SecureGenerationChangeDuringPrepareCannotCommitThatImage)
{
    configureExperiment();
    bool changed = false;
    drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t frame) {
        renderer.setOutputContext({output.name, base::Rect(drm->size()), drm->size(), 1, 0, frame});
        if (!changed) {
            changed = true;
            drm->setSecureScanout(true);
            drm->setSecureScanout(false);
        }
    });
    EXPECT_FALSE(drm->enable());
    EXPECT_TRUE(changed);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_TRUE(events.empty());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
}

TEST_F(ExperimentalVrrOutputTest, CaptureBecomingPendingDuringDrawExitsAdaptiveInSameImage)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    device.commits.clear();
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        route = false;
    });
    drawNext();
    ASSERT_EQ(device.commits.size(), 2u);
    EXPECT_TRUE(hint(device.commits[0], false));
    EXPECT_TRUE(hint(device.commits[1], false));
    EXPECT_EQ(propertyValue(device.commits[0].request, 10, 1),
              propertyValue(device.commits[1].request, 10, 1));
    actual(events.size() - 1);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, IntentionalSecureDarknessAllowsExplicitPowerOff)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setSecureScanout(true);
    ASSERT_FALSE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    auto mode = drm->mode();
    ASSERT_TRUE(Output::configure({{drm.get(), mode, false}}, false));
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    expectFixed(device.commits.back().request);
}

TEST_F(ExperimentalVrrOutputTest, InactiveSeatCannotCertifyDarkOrDropPendingOwners)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    const auto beforeReleased = released;
    active = false;
    drm->disable();
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_EQ(released, beforeReleased);
    EXPECT_TRUE(*lifetimeFault);
    active = true;
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(released, beforeReleased + 2);
}

TEST_F(ExperimentalVrrOutputTest, RetirePrivateFixedRouteIgnoresCarryAndClearsAssignedPlanes)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    const int oldReleased = released;
    device.commits.clear();
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    ASSERT_EQ(device.realCommitCount(), 1u);
    EXPECT_EQ(released, oldReleased + 1);
    const auto &request = device.commits.back().request;
    expectFixed(request);
    bool found = false;
    EXPECT_EQ(propertyValue(request, 7, 21, &found), 0u);
    EXPECT_TRUE(found);
    for (const auto &plane : initialConfig.planes) {
        EXPECT_EQ(propertyValue(request, plane.id, plane.properties.id("FB_ID"), &found), 0u);
        EXPECT_TRUE(found);
        EXPECT_EQ(propertyValue(request, plane.id, plane.properties.id("CRTC_ID"), &found), 0u);
        EXPECT_TRUE(found);
    }
}

TEST_F(ExperimentalVrrOutputTest, RawModeChangeDiscardsOldPrivateFeedbackAndLateEventExactlyOnce)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    auto content = std::make_shared<render::PresentationContent>();
    auto results = std::make_shared<std::vector<render::PresentationResult>>();
    content->add([results](const auto &r) { results->push_back(r); });
    drm->setRenderCallback([content](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        renderer.presentationSubmission->add(content, false);
    });
    drawNext();
    const auto oldEvent = events.size() - 1;
    ASSERT_TRUE(results->empty());
    auto mode = drm->mode();
    mode.clock += 5;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    ASSERT_EQ(results->size(), 1u);
    EXPECT_FALSE(results->front().valid());
    actual(oldEvent);
    EXPECT_EQ(results->size(), 1u);
    auto next = std::make_shared<render::PresentationContent>();
    next->add([results](const auto &r) { results->push_back(r); });
    drm->setRenderCallback([next](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        renderer.presentationSubmission->add(next, false);
    });
    drawNext();
    actual(events.size() - 1);
    ASSERT_EQ(results->size(), 2u);
    EXPECT_TRUE(results->back().valid());
}

TEST_F(ExperimentalVrrOutputTest, ExplicitDisableDiscardsPrivateFeedbackOnce)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    auto content = std::make_shared<render::PresentationContent>();
    auto results = std::make_shared<std::vector<render::PresentationResult>>();
    content->add([results](const auto &r) { results->push_back(r); });
    drm->setRenderCallback([content](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        renderer.presentationSubmission->add(content, false);
    });
    drawNext();
    const auto oldEvent = events.size() - 1;
    ASSERT_TRUE(results->empty());
    drm->disable();
    ASSERT_EQ(results->size(), 1u);
    EXPECT_FALSE(results->front().valid());
    actual(oldEvent);
    EXPECT_EQ(results->size(), 1u);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(ExperimentalVrrOutputTest, VerifiedDarknessMustBeReestablishedAfterSeatLoss)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setSecureScanout(true);
    ASSERT_TRUE(drm->lastPresentedFrameWasSecure());
    ASSERT_FALSE(drm->hasUnconfirmedPrivateScanout());
    const int cursorCalls = device.setCursorCalls;
    const auto writes = device.realCommitCount();

    active = false;
    drm->disable(); // A different master may now program the CRTC.
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_EQ(device.realCommitCount(), writes);
    EXPECT_EQ(device.setCursorCalls, cursorCalls);

    active = true;
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure()); // Cached prior dark proof is invalid.
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_TRUE(*lifetimeFault);
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(ExperimentalVrrOutputTest, LosingAuthorityDuringAcceptedOffDoesNotProveCurrentDarkness)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    const auto previousReleased = released;
    accept = [&](const auto &commit) {
        bool found = false;
        if (propertyValue(commit.request, 7, 21, &found) == 0 && found)
            active = false; // Native blocking ioctl accepted, authority changed.
        return true;
    };
    drm->setSecureScanout(true);
    EXPECT_EQ(released, previousReleased + 2); // Former owned route was replaced.
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_TRUE(*lifetimeFault);
    accept = {};
    active = true;
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    const auto writes = device.realCommitCount();
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(ExperimentalVrrOutputTest, ReenteredPowerOffDuringDiscardCancelsOnlyOldRecoveryEpoch)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    // Exact native invalidation carries the predicate to its execution turn.
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) { scheduled->push_back(std::move(valid)); });
    auto content = std::make_shared<render::PresentationContent>();
    auto discarded = std::make_shared<int>(0);
    content->add([weak = drm->weakPtr(), discarded](const auto &r) {
        EXPECT_FALSE(r.valid());
        ++*discarded;
        if (auto *native = weak.get())
            EXPECT_TRUE(Output::configure({{native, native->mode(), false}}, false));
    });
    drm->setRenderCallback([content](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        renderer.presentationSubmission->add(content, false);
    });
    drawNext();
    drm->setSecureScanout(true); // Recover; abandoning feedback reenters explicit Off.
    EXPECT_EQ(*discarded, 1);
    EXPECT_FALSE(drm->isEnabled());
    ASSERT_EQ(scheduled->size(), 1u);
    EXPECT_FALSE(scheduled->front()()); // Epoch captured before abandoning old feedback.
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(ExperimentalVrrOutputTest, InterposedPowerOffCancelsThePendingNativeInvalidation)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) { scheduled->push_back(std::move(valid)); });
    drm->setSecureScanout(true);
    ASSERT_EQ(scheduled->size(), 1u);
    ASSERT_TRUE(scheduled->front()());
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    EXPECT_FALSE(scheduled->front()()); // Guard must be checked at invalidation, not before a second post.
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
}

TEST_F(ExperimentalVrrOutputTest, FaultDarknessAllowsExplicitOffAndCancelsOldReprobe)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) { scheduled->push_back(std::move(valid)); });
    drm->setFlipTimeout(std::chrono::milliseconds(20));
    drawNext();
    ASSERT_TRUE(test::runUntil([&] {
        return !drm->isEnabled() && !scheduled->empty();
    }));
    ASSERT_TRUE(*lifetimeFault);
    ASSERT_TRUE(drm->lastPresentedFrameWasSecure()); // actual blocking Off and readback
    ASSERT_EQ(scheduled->size(), 1u);
    ASSERT_TRUE(scheduled->front()());
    const auto before = device.realCommitCount();
    // The administrator's requested Off is not another enable nor a
    // resurrection of the failed timing domain. Accept the disabled layout.
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    EXPECT_EQ(device.realCommitCount(), before + 1);
    EXPECT_FALSE(scheduled->front()()); // No stale recovery may reopen the explicitly dark route.
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    expectFixed(device.commits.back().request);
}

TEST_F(ExperimentalVrrOutputTest, AwaitingDiscardedLockDoesNotMaskWrongCrtcReceipt)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext(); // An exact native image is still accepted and pending a receipt.
    render::EglRenderTargetTestAccess::awaitDiscardedLock(*initialTarget);
    ASSERT_FALSE(initialTarget->requiresRecreation());
    std::vector<std::unique_ptr<Output::FlipEvent>> retired;
    drm->setEventRetirementHandler([&](auto event) { retired.push_back(std::move(event)); });
    const auto oldReleased = released, oldPacing = pacing;
    auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
    ASSERT_NE(raw, nullptr);
    bool off = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            off = true;
            EXPECT_EQ(released, oldReleased);
        }
        return true;
    };
    const auto stamp = std::chrono::floor<std::chrono::microseconds>(
            std::chrono::steady_clock::now() + clockOffset);
    const auto micros = stamp.time_since_epoch().count();
    Output::dispatchPageFlip(raw, 8, uint32_t(micros / 1000000),
                             uint32_t(micros % 1000000), ++sequence);
    accept = {};
    EXPECT_TRUE(off);
    EXPECT_TRUE(*lifetimeFault); // Independent native authority fault must survive.
    EXPECT_EQ(released, oldReleased + 2);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    ASSERT_EQ(retired.size(), 1u);
    EXPECT_EQ(retired.front().get(), raw);
    EXPECT_FALSE(retired.front()->delivered);
}

TEST_F(ExperimentalVrrOutputTest, UnusableEglTargetHandsOffWithoutALocalVrrResume)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setVrrLocalResumeQuery([] () -> std::optional<Output::VrrLocalResumeAuthority> {
        return Output::VrrLocalResumeAuthority {1, true};
    });
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) { scheduled->push_back(std::move(valid)); });
    const auto writes = device.realCommitCount();
    const auto formerReleased = released;
    bool off = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            off = true;
            EXPECT_EQ(released, formerReleased); // The old native lease still exists.
        }
        return true;
    };
    render::EglRenderTargetTestAccess::poison(*initialTarget);
    drm->warmUp();
    ASSERT_TRUE(test::runUntil([&] { return !scheduled->empty(); }));
    accept = {};
    EXPECT_TRUE(off);
    EXPECT_EQ(released, formerReleased + 1);
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_FALSE(*lifetimeFault); // No measured timing failure.
    EXPECT_FALSE(*deviceAuthorityFault);
    ASSERT_EQ(scheduled->size(), 1u);
    EXPECT_TRUE(scheduled->front()());
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    EXPECT_FALSE(scheduled->front()()); // Explicit Off supersedes the handoff.
}

TEST_F(ExperimentalVrrOutputTest, TimingFaultResumesOnlyItsVerifiedRouteAndLeavesPeerAdaptive)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    auto peerLifetime = std::make_shared<bool>(false), peerTiming = std::make_shared<bool>(false);
    auto peer = sameDevicePrivatePeer(peerLifetime, peerTiming);
    ASSERT_TRUE(peer);
    ASSERT_NO_FATAL_FAILURE(activatePeer(*peer));
    const auto peerEpoch = peer->nativeEpoch();
    const auto peerFb = device.currentPlanes.at(20).value("FB_ID");
    ASSERT_NE(peerFb, 0u);

    bool ready = false; // unrelated runtime transaction temporarily unstable
    std::optional<uint64_t> desired = 1;
    drm->setVrrLocalResumeQuery([&]() -> std::optional<Output::VrrLocalResumeAuthority> {
        if (!desired)
            return std::nullopt;
        return Output::VrrLocalResumeAuthority {*desired, ready};
    });
    int globalRecovery = 0;
    drm->setRecoveryReprobeSchedule([&](auto) { ++globalRecovery; });
    drawNext();
    const auto oldPacing = pacing, oldReleased = released;
    const size_t before = device.commits.size();
    injectBadPhase();
    EXPECT_EQ(released, oldReleased + 2); // actual receipt + verified blocking Off
    EXPECT_EQ(pacing, oldPacing); // no fabricated presentation
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->hasPendingVrrLocalResume());
    EXPECT_TRUE(*timingFault);
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_FALSE(*deviceAuthorityFault);
    EXPECT_EQ(globalRecovery, 0);

    test::runFor(std::chrono::milliseconds(15));
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->hasPendingVrrLocalResume());
    EXPECT_EQ(device.commits.size(), before + 1); // only A's blocking Off
    ready = true;
    drm->reevaluateVrrLocalResume();
    ASSERT_TRUE(test::runUntil([&] { return drm->isEnabled(); }));
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_FALSE(drm->hasFailedVrrLocalResume());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(pacing, oldPacing); // initial resume modeset still owes exact receipt
    actual(events.size() - 1);
    EXPECT_EQ(pacing, oldPacing + 1);
    EXPECT_EQ(globalRecovery, 0);
    EXPECT_TRUE(peer->isEnabled());
    EXPECT_EQ(peer->nativeEpoch(), peerEpoch);
    EXPECT_EQ(peer->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(device.currentPlanes.at(20).value("FB_ID"), peerFb);
    EXPECT_FALSE(*peerLifetime);
    EXPECT_FALSE(*peerTiming);
    for (size_t j = before; j < device.commits.size(); ++j)
        for (const auto &property : device.commits[j].request.properties)
            EXPECT_NE(property.objectId, 8u); // no peer CRTC modeset

    // A second unusable stamp in local fixed rendering must not form a
    // dark/re-enable loop or reset healthy B. Leave only A verified dark.
    drawNext();
    injectBadPhase();
    EXPECT_TRUE(drm->hasFailedVrrLocalResume());
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(*deviceAuthorityFault);
    EXPECT_EQ(globalRecovery, 0);
    test::runFor(std::chrono::milliseconds(15));
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(peer->isEnabled());
    EXPECT_EQ(peer->nativeEpoch(), peerEpoch);
    EXPECT_EQ(peer->acceptedVrrHint(), std::optional<bool>(true));
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, SecureTransitionKeepsGuardedNativeReprobeWithLocalRecoveryBound)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    bool secure = false;
    drm->setVrrLocalResumeQuery([&]() -> std::optional<Output::VrrLocalResumeAuthority> {
        return secure ? std::nullopt
                      : std::optional(Output::VrrLocalResumeAuthority {1, true});
    });
    std::vector<std::function<bool()>> scheduled;
    drm->setRecoveryReprobeSchedule([&](auto valid) { scheduled.push_back(std::move(valid)); });
    drawNext();
    const auto beforePacing = pacing;
    secure = true;
    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // only verified Off
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_EQ(pacing, beforePacing);
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_FALSE(*deviceAuthorityFault);
    ASSERT_EQ(scheduled.size(), 1u); // secure policy uses authoritative reprobe
    EXPECT_TRUE(scheduled.front()());
    // Unlock before the posted reprobe must not lose the desired On route.
    secure = false;
    drm->setSecureScanout(false);
    EXPECT_TRUE(scheduled.front()());
    // An explicit power Off is still authoritative and cancels reopening.
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    EXPECT_FALSE(scheduled.front()());
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, LockDuringDeferredLocalRecoveryCannotLoseWantedOnRoute)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setVrrLocalResumeQuery([] {
        return std::optional(Output::VrrLocalResumeAuthority {5, false});
    });
    std::vector<std::function<bool()>> scheduled;
    drm->setRecoveryReprobeSchedule([&](auto valid) { scheduled.push_back(std::move(valid)); });
    drawNext();
    injectBadPhase();
    ASSERT_TRUE(drm->hasPendingVrrLocalResume());
    ASSERT_FALSE(drm->isEnabled());
    EXPECT_TRUE(scheduled.empty());
    const auto writes = device.realCommitCount();
    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    ASSERT_EQ(scheduled.size(), 1u);
    EXPECT_TRUE(scheduled.front()());
    test::runFor(std::chrono::milliseconds(15));
    EXPECT_EQ(device.realCommitCount(), writes); // old local attempt canceled
    drm->setSecureScanout(false);
    EXPECT_TRUE(scheduled.front()());
    drm->disable();
    EXPECT_FALSE(scheduled.front()());
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, ConfirmedGeometryRetargetRechecksNewAuthorityWithoutDroppingLocalTicket)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    uint64_t generation = 1;
    bool ready = false;
    int confirmedQueries = 0;
    drm->setVrrLocalResumeQuery([&]() -> std::optional<Output::VrrLocalResumeAuthority> {
        const auto observed = generation;
        if (ready) {
            ++confirmedQueries;
            if (observed == 1) {
                // Reenter publication while the local resume's session and
                // native owner checks are busy. The old observation cannot
                // authorize enabling, nor erase the newly confirmed token.
                generation = 2;
                drm->retargetVrrLocalResume(1, 2);
            }
        }
        return Output::VrrLocalResumeAuthority {observed, ready};
    });
    int globalRecovery = 0;
    drm->setRecoveryReprobeSchedule([&](auto) { ++globalRecovery; });
    drawNext();
    injectBadPhase();
    ASSERT_TRUE(drm->hasPendingVrrLocalResume());
    ASSERT_FALSE(drm->isEnabled());
    test::runFor(std::chrono::milliseconds(15));
    EXPECT_TRUE(drm->hasPendingVrrLocalResume());
    ready = true;
    drm->reevaluateVrrLocalResume();
    ASSERT_TRUE(test::runUntil([&] { return drm->isEnabled(); }));
    EXPECT_GE(confirmedQueries, 2);
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_FALSE(drm->hasFailedVrrLocalResume());
    EXPECT_EQ(globalRecovery, 0);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    actual(events.size() - 1);
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, ExplicitPowerOffCancelsDeferredLocalResume)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    bool desiredOn = true, ready = false;
    drm->setVrrLocalResumeQuery([&]() -> std::optional<Output::VrrLocalResumeAuthority> {
        if (!desiredOn)
            return std::nullopt;
        return Output::VrrLocalResumeAuthority {42, ready};
    });
    int globalRecovery = 0;
    drm->setRecoveryReprobeSchedule([&](auto) { ++globalRecovery; });
    drawNext();
    injectBadPhase();
    ASSERT_TRUE(drm->hasPendingVrrLocalResume());
    ASSERT_FALSE(drm->isEnabled());
    desiredOn = false;
    drm->disable(); // explicit target Off invalidates the native token
    const auto writes = device.realCommitCount();
    ready = true;
    drm->reevaluateVrrLocalResume();
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_EQ(device.realCommitCount(), writes);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_FALSE(drm->hasFailedVrrLocalResume());
    EXPECT_EQ(globalRecovery, 0);
    EXPECT_FALSE(*deviceAuthorityFault);
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, RejectedLocalFixedResumeStaysDarkWithoutGlobalReprobe)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setVrrLocalResumeQuery([] {
        return std::optional(Output::VrrLocalResumeAuthority {7, true});
    });
    int globalRecovery = 0;
    drm->setRecoveryReprobeSchedule([&](auto) { ++globalRecovery; });
    drawNext();
    injectBadPhase();
    ASSERT_TRUE(drm->hasPendingVrrLocalResume());
    // The freshly acquired fixed mode cannot be submitted, but the old
    // CRTC is still independently proved dark. Do not blame its peers.
    acquireFails = true;
    ASSERT_TRUE(test::runUntil([&] { return drm->hasFailedVrrLocalResume(); }));
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // proved Off, not a fake frame
    EXPECT_FALSE(*deviceAuthorityFault);
    EXPECT_EQ(globalRecovery, 0);
    const auto writes = device.realCommitCount();
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_EQ(device.realCommitCount(), writes);

    // An explicit later valid enable may restore this fixed route.
    acquireFails = false;
    ASSERT_TRUE(drm->enable());
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(drm->hasFailedVrrLocalResume());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    actual(events.size() - 1);
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, UnprovedOffEscalatesDeviceAndStopsActivePrivatePeer)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    auto peerLifetime = std::make_shared<bool>(false), peerTiming = std::make_shared<bool>(false);
    auto peer = sameDevicePrivatePeer(peerLifetime, peerTiming);
    ASSERT_TRUE(peer);
    ASSERT_NO_FATAL_FAILURE(activatePeer(*peer));
    drm->setVrrLocalResumeQuery([] {
        return std::optional(Output::VrrLocalResumeAuthority {1, true});
    });
    int globalRecovery = 0;
    drm->setRecoveryReprobeSchedule([&](auto) { ++globalRecovery; });
    drawNext();
    const auto oldReleased = released;
    accept = [&](const auto &commit) {
        bool found = false;
        const auto activeValue = propertyValue(commit.request, 7, 21, &found);
        return !(found && activeValue == 0); // A's actual blocking Off rejected
    };
    injectBadPhase();
    EXPECT_EQ(released, oldReleased + 1); // real receipt only; new owner retained
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(drm->hasPendingVrrLocalResume());
    EXPECT_TRUE(*deviceAuthorityFault);
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_EQ(globalRecovery, 1);
    // Shared device flag immediately prevents more private KMS work on B.
    const auto oldEvents = events.size();
    peer->scheduleFrame(Output::Reason::Surface);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_EQ(events.size(), oldEvents);
    peer->revalidateVrrRoute(); // native global reprobe would perform this retirement
    EXPECT_FALSE(peer->isEnabled());
    EXPECT_EQ(peer->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_FALSE(*peerTiming);
    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true));
    drm->setRecoveryReprobeSchedule({});
    drm->setVrrLocalResumeQuery({});
}

TEST_F(ExperimentalVrrOutputTest, FixedPrivateNativeModeChangeAlwaysAcquiresFreshImage)
{
    ASSERT_NO_FATAL_FAILURE(qualify()); // real fixed owned flips, no queued image
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    const auto &primary = initialConfig.planes.front();
    const auto oldFb = propertyValue(device.commits.back().request, primary.id,
                                    primary.properties.id("FB_ID"));
    ASSERT_NE(oldFb, 0u);
    auto mode = drm->mode();
    mode.clock += 5; // same pixel size; ordinarily a retained-FB candidate
    const int beforeAcquire = acquired, beforeRelease = released;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, beforeAcquire + 1);
    EXPECT_EQ(released, beforeRelease + 1);
    const auto newFb = propertyValue(device.commits.back().request, primary.id,
                                    primary.properties.id("FB_ID"));
    EXPECT_NE(newFb, 0u);
    EXPECT_NE(newFb, oldFb);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
}

TEST_F(ExperimentalVrrOutputTest, RawModesetAndRetireCannotReenterOrdinaryPrivateIoctl)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    int checked = 0;
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_NONBLOCK) {
            ++checked;
            auto mode = drm->mode();
            mode.clock += 5;
            backend::DrmCommitStatus status;
            EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false, &status));
            EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
            EXPECT_FALSE(drm->retireForReprobe(true, true));
        }
        return true;
    };
    drawNext();
    ASSERT_EQ(checked, 1);
    EXPECT_EQ(device.realCommitCount(), 1u);
    actual(events.size() - 1);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, PostAcceptClassifierCannotReplacePrivateOwnerBeforeInstallation)
{
    ASSERT_NO_FATAL_FAILURE(qualify());
    bool accepted = false;
    int checked = 0;
    drm->setVrrRouteQuery([&] {
        if (accepted) {
            ++checked;
            auto mode = drm->mode();
            mode.clock += 5;
            backend::DrmCommitStatus status;
            EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false, &status));
            EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
            EXPECT_FALSE(drm->retireForReprobe(true, true));
        }
        return true;
    }, true);
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && hint(commit, true))
            accepted = true;
        return true;
    };
    drawNext();
    ASSERT_TRUE(accepted);
    ASSERT_GT(checked, 0);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    accepted = false;
    actual(events.size() - 1);
    EXPECT_TRUE(drm->isEnabled());
}

TEST_F(ExperimentalVrrOutputTest, LateNativeStampAfterSeatLossCannotEstablishClock)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext();
    const auto oldPacing = pacing, oldReleased = released;
    active = false;
    actual(events.size() - 1);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(released, oldReleased);
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    active = true;
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(released, oldReleased + 2);
}

TEST_F(ExperimentalVrrOutputTest, PrivateAdmissionDetachesInheritedCursorOnlyOnAcceptedMode)
{
    ASSERT_TRUE(drm->probedCursor().has_value());
    ASSERT_GT(device.liveDumbBuffers, 0);
    configureExperiment();
    EXPECT_EQ(device.liveDumbBuffers, 0); // Never-owned legacy allocation retired, no native hide.
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    EXPECT_TRUE(drm->waitingForPrivateNativeCursorClear());
    const uint8_t pixel[] = {20, 40, 80, 255};
    EXPECT_TRUE(drm->setCursorImage({pixel, {1, 1}, 4, {}})); // Suppress duplicate scene cursor.
    drm->moveCursor({5, 6});
    drm->hideCursor();
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, true));
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
    EXPECT_TRUE(drm->waitingForPrivateNativeCursorClear());
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, kCursorPlane,
                            initialConfig.planes.back().properties.id("FB_ID"), &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_EQ(device.setCursorCalls, 0);

    accept = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_TRUE(drm->waitingForPrivateNativeCursorClear());
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
    EXPECT_TRUE(drm->setCursorImage({pixel, {1, 1}, 4, {}}));
    accept = {};
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_FALSE(drm->waitingForPrivateNativeCursorClear());
    EXPECT_TRUE(drm->privateSoftwareCursorReady());
    const auto &request = device.commits.back().request;
    EXPECT_EQ(propertyValue(request, kCursorPlane,
                            initialConfig.planes.back().properties.id("FB_ID"), &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_EQ(propertyValue(request, kCursorPlane,
                            initialConfig.planes.back().properties.id("CRTC_ID"), &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_FALSE(drm->setCursorImage({pixel, {1, 1}, 4, {}})); // Scene cursor, only after clear.
    drm->moveCursor({50, 60});
    drm->hideCursor();
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
}

TEST_F(ExperimentalVrrOutputTest, AcceptedModesetAndOffWithContradictoryReadbackCannotCertifyDarkness)
{
    configureExperiment();
    bool accepted = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            accepted = true;
        return true;
    };
    device.onPlaneRead = [&](uint32_t id, backend::DrmPropertyMap &properties) {
        if (accepted && id == kCursorPlane) {
            properties.insert("FB_ID", properties.id("FB_ID"), 1234);
            properties.insert("CRTC_ID", properties.id("CRTC_ID"), drm->crtcId());
        }
    };
    EXPECT_FALSE(drm->enable());
    EXPECT_TRUE(accepted);
    EXPECT_EQ(device.realCommitCount(), 2u); // Owned mode, then blocking off; neither certifies cursor clear.
    EXPECT_EQ(released, 1); // Accepted off replaced the owned primary.
    EXPECT_EQ(pacing, 0);
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->waitingForPrivateNativeCursorClear());
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
    EXPECT_FALSE(drm->acceptedVrrHint().has_value());
    EXPECT_FALSE(drm->retireForReprobe(true)); // Do not reopen while native readback contradicts detach.
    device.onPlaneRead = {};
    EXPECT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
}

TEST_F(ExperimentalVrrOutputTest, ActualOffConfigurationRequiresClearedCursorInSameAuthority)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    // Invalidate mastership inside the post-accept property query, not before.
    bool acceptedOff = false, invalidated = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found)
            acceptedOff = true;
        return true;
    };
    device.onPlaneRead = [&](uint32_t id, backend::DrmPropertyMap &) {
        if (acceptedOff && id == kCursorPlane && !invalidated) {
            invalidated = true;
            active = false;
            drm->invalidateVrrNativeAuthority();
        }
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), false}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_TRUE(invalidated);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_EQ(released, 1); // Replacing an owned primary is not evidence about the new master.
    device.onPlaneRead = {};
    active = true;
    EXPECT_TRUE(drm->retireForReprobe(true));
}

TEST_F(ExperimentalVrrOutputTest, StationaryRuntimeCursorSurvivesOffPublicationAndWake)
{
    class Session final : public backend::Session {
    public:
        std::string seatName() const override { return "test"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } session;
    backend::DrmBackend backend(&session);
    compositor::Output model;
    model.name = model.model = "injected-native";
    model.physicalSizeMm = {0, 0}; // A valid unknown size in DisplaySnapshot.
    model.pixelSize = {16, 16};
    model.refreshMilliHz = 60000;
    input::Seat seat(&compositor);
    input::InputManager input(&seat);
    wm::WindowManager wm(&compositor, &seat);
    cursor::OutputCursorRouter router;
    cursor::Cursor cursor(seat, *scene.root(), 24);
    const auto *image = scene.root()->children().back();
    display::DisplayManager manager;
    display::DisplayRuntime::initialize(manager, nullptr, {&model}, "cursor-power-test", compositor, input);
    ASSERT_TRUE(manager.applied());
    // The virtual discovery fixture's mode has the same exact timings as our injected native mode.
    const auto &mode = *manager.hardware()->displays.front().currentMode;
    auto nativeMode = initialConfig.mode;
    nativeMode.htotal = mode.horizontalTotal;
    nativeMode.vtotal = mode.verticalTotal;
    nativeMode.clock = mode.pixelClockKHz;
    initialConfig.modes = {nativeMode};
    auto native = secondOutput(false, &device);
    ASSERT_TRUE(native);
    native->setExperimentalVrr(true, lifetimeFault);
    auto *route = native.get();
    backend::DrmBackendTestAccess::adopt(backend, std::move(native));
    wl_global *primary = nullptr;
    std::vector<wl_global *> globals{nullptr};
    bool updating = false;
    {
        display::DisplayRuntime runtime(manager, &backend, {&model}, globals, primary, server,
                                        compositor, input, wm, scene, cursor, &router, updating);
        ASSERT_FALSE(route->waitingForPrivateNativeCursorClear());
        ASSERT_FALSE(route->usesPrivateCursorPolicy()); // Binding is not native admission.
        ASSERT_TRUE(cursor.isHardware()); // The disabled sink consumes the cursor image.
        ASSERT_FALSE(image->isVisible());
        cursor.setHeld(true);
        runtime.privateCursorReady = [&] { cursor.setHeld(false); };
        const auto position = seat.cursorPosition();
        using Power = display::NativeDisplayDelegate::PowerState;
        // The first accepted active modeset reserves and verifies the private route.
        ASSERT_TRUE(runtime.setPower({}, Power::On).succeeded);
        ASSERT_TRUE(route->privateSoftwareCursorReady());
        ASSERT_FALSE(cursor.isHardware());
        // A stationary cursor survives Off and On without a route/shape change.
        ASSERT_TRUE(runtime.setPower({}, Power::Off).succeeded);
        EXPECT_TRUE(route->privateSoftwareCursorReady());
        EXPECT_FALSE(cursor.isHardware());
        auto republished = *manager.applied();
        ++republished.revision;
        ASSERT_TRUE(manager.installApplied(std::move(republished)));
        EXPECT_FALSE(cursor.isHardware());
        ASSERT_TRUE(runtime.setPower({}, Power::On).succeeded);
        EXPECT_TRUE(route->isEnabled());
        EXPECT_TRUE(image->isVisible());
        EXPECT_FALSE(cursor.isHardware());
        EXPECT_EQ(seat.cursorPosition(), position);
        EXPECT_EQ(device.setCursorCalls, 0);
        EXPECT_EQ(device.moveCursorCalls, 0);

        const display::DisplayId id(model.displayId);
        runtime.setPowerLayoutStable(false); // provisional layout must not authorize idle work
        const auto writes = device.realCommitCount();
        EXPECT_FALSE(runtime.hasAuthoritativePowerLayout());
        EXPECT_FALSE(runtime.setPower({id}, Power::Off,
                                      display::DisplayRuntime::PowerOrigin::Idle).succeeded);
        EXPECT_EQ(device.realCommitCount(), writes);
        runtime.setPowerLayoutStable(true);
        int locks = 0, secureAcks = 0;
        runtime.lockRequested = [&] {
            ++locks;
            runtime.setSecureScanout(true);
        };
        runtime.securelyPresented = [&](const std::string &destination) {
            EXPECT_EQ(destination, model.displayId);
            ++secureAcks;
        };
        ASSERT_TRUE(runtime.setPower({id}, Power::Off,
                                     display::DisplayRuntime::PowerOrigin::Idle).succeeded);
        EXPECT_EQ(locks, 1);
        EXPECT_TRUE(route->lastPresentedFrameWasSecure());
        EXPECT_EQ(secureAcks, 1);
        ASSERT_EQ(runtime.autoWakeDestinations(), std::vector<display::DisplayId>{id});

        runtime.setPowerLayoutStable(false);
        EXPECT_TRUE(runtime.autoWakeDestinations().empty()); // preview does not expose wake targets
        runtime.setPowerLayoutStable(true);
        ASSERT_EQ(runtime.autoWakeDestinations(), std::vector<display::DisplayId>{id});
        // Explicit targeted Off (closed lid) takes priority after an idle
        // all-off. No user-activity wake may silently undo it.
        ASSERT_TRUE(runtime.setPower({id}, Power::Off).succeeded);
        EXPECT_TRUE(runtime.autoWakeDestinations().empty());
        const auto manualOff = device.realCommitCount();
        input.userActivity();
        EXPECT_EQ(device.realCommitCount(), manualOff);
        EXPECT_FALSE(route->isEnabled());
        ASSERT_TRUE(runtime.setPower({id}, Power::On).succeeded);
        EXPECT_TRUE(image->isVisible());
        EXPECT_FALSE(cursor.isHardware());

        // Real blocking Off accepted, but readback contradicts the native
        // cursor clear. No power state publication or secure acknowledgment.
        runtime.lockRequested = {};
        bool offAccepted = false;
        accept = [&](const auto &commit) {
            bool found = false;
            if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                && propertyValue(commit.request, route->crtcId(), 21, &found) == 0 && found)
                offAccepted = true;
            return true;
        };
        device.onPlaneRead = [&](uint32_t plane, backend::DrmPropertyMap &properties) {
            if (offAccepted && plane == kCursorPlane) {
                properties.insert("FB_ID", properties.id("FB_ID"), 8765);
                properties.insert("CRTC_ID", properties.id("CRTC_ID"), route->crtcId());
            }
        };
        const auto acks = secureAcks;
        EXPECT_FALSE(runtime.setPower({id}, Power::Off).succeeded);
        EXPECT_TRUE(offAccepted);
        EXPECT_EQ(secureAcks, acks);
        EXPECT_FALSE(route->lastPresentedFrameWasSecure());
        EXPECT_FALSE(route->privateSoftwareCursorReady());
        EXPECT_FALSE(manager.applied());
        EXPECT_TRUE(*lifetimeFault);
        EXPECT_EQ(device.setCursorCalls, 0);
        EXPECT_EQ(device.moveCursorCalls, 0);
        device.onPlaneRead = {};
        accept = {};
    }
    for (auto *global : globals)
        wayland::removeOutputGlobal(global);
    seat.shutdown();
}

class RuntimeVrrRoutesTest : public ExperimentalVrrOutputTest
{
protected:
    class Session final : public backend::Session {
    public:
        std::string seatName() const override { return "test"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } session;
    cutefish::testing::FakeDrmDevice panelDevice;
    std::unique_ptr<backend::DrmBackend> nativeBackend;
    compositor::Output panelModel, externalModel;
    input::Seat runtimeSeat {&compositor};
    input::InputManager runtimeInput {&runtimeSeat};
    wm::WindowManager runtimeWm {&compositor, &runtimeSeat};
    cursor::OutputCursorRouter router;
    cursor::Cursor runtimeCursor {runtimeSeat, *scene.root(), 24};
    display::DisplayManager manager;
    std::vector<wl_global *> globals {nullptr, nullptr};
    wl_global *primary = nullptr;
    bool updating = false;
    std::unique_ptr<display::DisplayRuntime> runtime;
    Output *panel = nullptr, *external = nullptr;
    std::vector<Output::FlipEvent> panelEvents;
    uint32_t panelSequence = 100;
    size_t completedExternal = 0, completedPanel = 0;

    display::DisplayId panelId() const { return display::DisplayId(panelModel.displayId); }
    display::DisplayId externalId() const { return display::DisplayId(externalModel.displayId); }

    // Discovery sorts physical snapshots by port key; native outputs and
    // logical models use a different ordering. Resolve the actual route ID.
    static decltype(auto) physical(auto &snapshots, const display::DisplayId &id)
    {
        const auto it = std::ranges::find(snapshots, id, &display::DisplaySnapshot::sessionId);
        return snapshots.at(it - snapshots.begin());
    }

    void SetUp() override
    {
        ExperimentalVrrOutputTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        panelModel.name = panelModel.model = "eDP-1";
        externalModel.name = externalModel.model = "HDMI-A-1";
        panelModel.pixelSize = externalModel.pixelSize = {16, 16};
        panelModel.physicalSizeMm = externalModel.physicalSizeMm = {0, 0};
        panelModel.refreshMilliHz = 60000;
        externalModel.refreshMilliHz = 240000;
        externalModel.position = {16, 0};
        display::DisplayRuntime::initialize(manager, nullptr, {&panelModel, &externalModel},
                                            "runtime-native-topology", compositor, runtimeInput);
        ASSERT_TRUE(manager.applied());
        // Keep the tiny software render targets while representing exact
        // 60/240 Hz native timings: 25 * 20 total pixels, 30/120 kHz.
        auto hardware = *manager.hardware();
        auto applied = *manager.applied();
        ++hardware.topologyGeneration;
        applied.topologyGeneration = hardware.topologyGeneration;
        ++applied.revision;
        ASSERT_EQ(hardware.displays.size(), 2u);
        for (const auto &id : {panelId(), externalId()}) {
            auto &snapshot = physical(hardware.displays, id);
            auto mode = *snapshot.currentMode;
            const bool internal = id == panelId();
            mode.horizontalTotal = 25;
            mode.verticalTotal = 20;
            mode.pixelClockKHz = internal ? 30 : 120;
            mode.refreshMilliHz = internal ? 60000 : 240000;
            snapshot.currentMode = snapshot.nativeMode = mode;
            snapshot.modes = {mode};
            if (internal) {
                auto lower = mode;
                lower.pixelClockKHz = 25;
                lower.refreshMilliHz = 50000;
                snapshot.modes.push_back(lower);
            }
        }
        applied.physicalDisplays = hardware.displays;
        ASSERT_TRUE(manager.installHardware(std::move(hardware)));
        ASSERT_TRUE(manager.installApplied(std::move(applied)));

        // Two independent native devices: the same connector/CRTC numbers
        // on distinct GPUs must not alias either native timing domain.
        initialConfig.mode.htotal = 25;
        initialConfig.mode.vtotal = 20;
        initialConfig.mode.clock = 30;
        initialConfig.modes = {initialConfig.mode};
        auto lowerPanelMode = initialConfig.mode;
        lowerPanelMode.clock = 25;
        initialConfig.modes.push_back(lowerPanelMode);
        for (const auto &plane : initialConfig.planes)
            panelDevice.currentPlanes.emplace(plane.id, plane.properties);
        configureTestCursor(panelDevice);
        auto internal = secondOutput(false, &panelDevice);
        initialConfig.mode.clock = 120;
        initialConfig.modes = {initialConfig.mode};
        auto hdmi = secondOutput(false, &device);
        ASSERT_TRUE(internal && hdmi);
        internal->setExperimentalVrr(true);
        hdmi->setExperimentalVrr(true, lifetimeFault, timingFault);
        panelDevice.commitFilter = [this](const auto &commit) {
            if (commit.userData) {
                EXPECT_FALSE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
                panelEvents.push_back(*static_cast<Output::FlipEvent *>(commit.userData));
            }
            return true;
        };
        panel = internal.get();
        external = hdmi.get();
        nativeBackend = std::make_unique<backend::DrmBackend>(&session);
        backend::DrmBackendTestAccess::adopt(*nativeBackend, std::move(internal));
        backend::DrmBackendTestAccess::adopt(*nativeBackend, std::move(hdmi));
        runtime = std::make_unique<display::DisplayRuntime>(
                manager, nativeBackend.get(),
                std::vector<compositor::Output *>{&panelModel, &externalModel},
                globals, primary, server, compositor, runtimeInput, runtimeWm, scene,
                runtimeCursor, &router, updating);
        ASSERT_FALSE(external->usesPrivateCursorPolicy());
        ASSERT_FALSE(panel->usesPrivateCursorPolicy());
    }

    void TearDown() override
    {
        runtime.reset();
        for (auto *global : globals)
            wayland::removeOutputGlobal(global);
        runtimeSeat.shutdown();
        accept = {};
        panelDevice.commitFilter = {};
        nativeBackend.reset(); // native targets must retire before the EGL fixture
        ExperimentalVrrOutputTest::TearDown();
    }

    display::DisplayConfiguration request(bool internalEnabled, bool externalEnabled) const
    {
        const auto &hardware = *manager.hardware();
        display::DisplayConfiguration configuration;
        configuration.base = {hardware.compositorInstanceId, hardware.topologyGeneration,
                              manager.applied()->revision};
        configuration.displays = {
                {panelId(), internalEnabled, *physical(hardware.displays, panelId()).currentMode, {}, display::DisplayRotation::Normal},
                {externalId(), externalEnabled, *physical(hardware.displays, externalId()).currentMode, {}, display::DisplayRotation::Normal}};
        configuration.primary = externalEnabled ? externalId() : panelId();
        if (internalEnabled && externalEnabled)
            configuration.placements.push_back({panelId(), externalId(), display::LayoutEdge::Left, 0});
        return configuration;
    }

    void publishConfirmedLayout()
    {
        auto applied = *manager.applied();
        ++applied.revision;
        ASSERT_TRUE(manager.installApplied(std::move(applied)));
    }

    void drawExternal()
    {
        external->scheduleFrame(Output::Reason::Surface);
        ASSERT_TRUE(waitEvents(completedExternal + 1));
        actual(completedExternal++);
    }

    void drawPanel()
    {
        panel->scheduleFrame(Output::Reason::Surface);
        ASSERT_TRUE(test::runUntil([&] { return panelEvents.size() > completedPanel; },
                                   std::chrono::milliseconds(3000)));
        const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(stamp);
        Output::dispatchPageFlip(panelEvents[completedPanel++], uint32_t(seconds.count()),
                                 uint32_t((stamp - seconds).count()), ++panelSequence);
        ASSERT_GE(roundtrip(), 0);
    }

    void makeFullscreen(Output &route)
    {
        route.setScanoutPlanner([buffer = std::make_shared<ScanoutStorage>()]
                               (const base::Size &size, size_t) {
            scene::OverlayPlan plan;
            plan.primary.buffer = buffer;
            plan.primary.sourceRect = plan.primary.displayRect = base::Rect(size);
            plan.primary.opaque = true;
            return plan;
        });
        route.setBeginFrameCallback([](double) { return render::FrameDemand::Draw; });
    }
};

TEST_F(RuntimeVrrRoutesTest, ScopedSceneWakeQueuesOnlyNativeDestinationsWithOldOrNewPixels)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    panel->setExperimentalVrr(false);
    ASSERT_TRUE(runtime->configure(request(true, true), Mode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    ASSERT_TRUE(panel->isEnabled());
    ASSERT_TRUE(external->isEnabled());
    auto *leaf = static_cast<scene::ColorNode *>(scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color{1, 1, 1, 1})));
    const base::Rect left(panelModel.position, panelModel.logicalSize());
    const base::Rect right(externalModel.position, externalModel.logicalSize());
    ASSERT_FALSE(left.intersects(right));
    leaf->setGeometry({left.x() + 4, left.y() + 4, 4, 4});
    struct ResetCallback {
        scene::Node *root;
        ~ResetCallback() { root->setChangeCallback({}); }
    } reset {scene.root()};
    scene.root()->setScopedChangeCallback([this](const scene::WakeHint &hint) {
        runtime->scheduleSceneChange(hint, true, true);
    });
    const auto counts = [&] {
        return std::pair(statCounter(*panel, "requests"), statCounter(*external, "requests"));
    };

    auto before = counts();
    leaf->setColor({0, 1, 0, 1});
    EXPECT_EQ(counts(), std::pair(before.first + 1, before.second));

    before = counts();
    leaf->setPosition({right.x() + 4, right.y() + 4});
    EXPECT_EQ(counts(), std::pair(before.first + 1, before.second + 1));

    before = counts();
    leaf->setColor({0, 0, 1, 1});
    EXPECT_EQ(counts(), std::pair(before.first, before.second + 1));

    before = counts();
    leaf->requestFrame(); // Not a geometric mutation; preserve all debt.
    EXPECT_EQ(counts(), std::pair(before.first + 1, before.second + 1));

    runtime->capturePending = [](const std::string &) { return true; };
    before = counts();
    leaf->setColor({1, 0, 0, 1});
    EXPECT_EQ(counts(), std::pair(before.first + 1, before.second + 1));
    runtime->capturePending = {};

    runtime->setPowerLayoutStable(false);
    before = counts();
    leaf->setColor({1, 1, 0, 1});
    EXPECT_EQ(counts(), std::pair(before.first + 1, before.second + 1));
    runtime->setPowerLayoutStable(true);

    before = counts();
    scene.root()->removeChild(leaf);
    EXPECT_EQ(counts(), std::pair(before.first, before.second + 1));
}

TEST_F(RuntimeVrrRoutesTest, AnimationUrgencyIsLocalEvenWhenFrameDemandIsGlobal)
{
    panel->setExperimentalVrr(false);
    ASSERT_TRUE(runtime->configure(request(true, true), display::NativeDisplayDelegate::ConfigureMode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    const base::Rect left(panelModel.position, panelModel.logicalSize());
    const base::Rect right(externalModel.position, externalModel.logicalSize());
    ASSERT_FALSE(left.intersects(right));
    struct ResetCallback {
        scene::Node *root;
        ~ResetCallback() { root->setChangeCallback({}); }
    } reset {scene.root()};
    scene.root()->setScopedChangeCallback([this](const scene::WakeHint &hint) {
        runtime->scheduleSceneChange(hint, false, true);
    });
    const auto counts = [&](const char *label) {
        return std::pair(statCounter(*panel, label), statCounter(*external, label));
    };
    const auto check = [&](base::Region area, int leftInteractive, int rightInteractive) {
        const auto all = counts("requests");
        const auto raised = counts("interactive-animation-requests");
        scene.root()->requestInteractiveFrame(std::move(area));
        // Both may owe unrelated paint, callbacks, or presentation. The
        // urgency hint must never filter that demand.
        EXPECT_EQ(counts("requests"), std::pair(all.first + 1, all.second + 1));
        EXPECT_EQ(counts("interactive-animation-requests"),
                  std::pair(raised.first + leftInteractive, raised.second + rightInteractive));
    };

    check(left, 1, 0);
    check(right, 0, 1);
    check(base::Region(left) | right, 1, 1); // A transition covering both.
    check({}, 1, 1); // Explicitly unknown location.
    runtime->setPowerLayoutStable(false);
    check(left, 1, 1); // No authoritative mapping during topology changes.
}

class RuntimeVrrRoutesWithDisabledTest : public RuntimeVrrRoutesTest
{
protected:
    cutefish::testing::FakeDrmDevice thirdDevice;
    compositor::Output thirdModel;
    Output *third = nullptr;

    display::DisplayId thirdId() const { return display::DisplayId(thirdModel.displayId); }

    display::DisplayConfiguration threeRoutes(bool thirdEnabled) const
    {
        auto configuration = request(true, true);
        const auto &snapshot = physical(manager.hardware()->displays, thirdId());
        configuration.displays.push_back({thirdId(), thirdEnabled, *snapshot.currentMode,
                                          {}, display::DisplayRotation::Normal});
        if (thirdEnabled)
            configuration.placements.push_back({thirdId(), externalId(), display::LayoutEdge::Right, 0});
        return configuration;
    }

    void SetUp() override
    {
        RuntimeVrrRoutesTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        thirdModel.name = thirdModel.model = "DP-1";
        thirdModel.displayId = "disabled-route";
        thirdModel.pixelSize = {16, 16};
        thirdModel.physicalSizeMm = {0, 0};
        thirdModel.refreshMilliHz = 240000;
        thirdModel.position = {32, 0};
        auto hardware = *manager.hardware();
        auto applied = *manager.applied();
        auto snapshot = physical(hardware.displays, externalId());
        snapshot.sessionId = thirdId();
        snapshot.connectorName = snapshot.model = thirdModel.name;
        snapshot.portKey = "virtual/" + thirdModel.name;
        snapshot.persistentKey = "session:" + thirdModel.name;
        snapshot.baseConnectorKey = thirdModel.name;
        hardware.displays.push_back(snapshot);
        snapshot.currentMode.reset();
        applied.physicalDisplays.push_back(snapshot);
        ++hardware.topologyGeneration;
        applied.topologyGeneration = hardware.topologyGeneration;
        ++applied.revision;

        // A third real DrmOutput (with its own fake native device) remains
        // connected, but the confirmed layout explicitly leaves it disabled.
        configureTestCursor(thirdDevice);
        auto disabled = secondOutput(false, &thirdDevice);
        ASSERT_TRUE(disabled);
        third = disabled.get();
        backend::DrmBackendTestAccess::adopt(*nativeBackend, std::move(disabled));
        runtime->replaceOutputs({&panelModel, &externalModel, &thirdModel});
        ASSERT_TRUE(manager.installHardware(std::move(hardware)));
        ASSERT_TRUE(manager.installApplied(std::move(applied)));
        panel->setExperimentalVrr(false);
        external->setExperimentalVrr(false);
        using Mode = display::NativeDisplayDelegate::ConfigureMode;
        ASSERT_TRUE(runtime->configure(threeRoutes(false), Mode::Commit).succeeded);
        ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
        ASSERT_TRUE(panel->isEnabled());
        ASSERT_TRUE(external->isEnabled());
        ASSERT_FALSE(third->isEnabled());
        ASSERT_GT(thirdDevice.realCommitCount(), 0u);
        ASSERT_FALSE(manager.mappingFor(thirdId()));
        ASSERT_FALSE(third->hasUnconfirmedNativeScanout());
    }
};

TEST_F(RuntimeVrrRoutesWithDisabledTest, ConfirmedDisabledDestinationDoesNotPoisonScopedSceneWake)
{
    const base::Rect left(panelModel.position, panelModel.logicalSize());
    const base::Rect right(externalModel.position, externalModel.logicalSize());
    ASSERT_FALSE(left.intersects(right));
    const auto counts = [&](const char *label) {
        return std::array{statCounter(*panel, label), statCounter(*external, label),
                          statCounter(*third, label)};
    };
    const auto check = [&](scene::WakeHint hint, const std::array<uint64_t, 3> &requests,
                           const std::array<uint64_t, 3> &interactive) {
        const auto before = counts("requests");
        const auto raised = counts("interactive-animation-requests");
        runtime->scheduleSceneChange(hint, false, true);
        const auto after = counts("requests");
        const auto afterRaised = counts("interactive-animation-requests");
        for (size_t index = 0; index < before.size(); ++index) {
            SCOPED_TRACE(index);
            EXPECT_EQ(after[index] - before[index], requests[index]);
            EXPECT_EQ(afterRaised[index] - raised[index], interactive[index]);
        }
    };

    scene::WakeHint bounded;
    bounded.bounded = true;
    bounded.before = bounded.after = left;
    check(bounded, {1, 0, 0}, {0, 0, 0});
    bounded.after = right; // Moving between both active destinations.
    check(bounded, {1, 1, 0}, {0, 0, 0});

    scene::WakeHint interactive;
    interactive.interactiveArea = left;
    check(interactive, {1, 1, 0}, {1, 0, 0}); // Global debt, only local urgency.
    interactive.interactiveArea = right;
    check(interactive, {1, 1, 0}, {0, 1, 0});

    // Unknown capture/topology must still force the conservative broadcast,
    // even if the capture target itself is the disabled destination.
    runtime->capturePending = [this](const auto &name) { return name == thirdModel.name; };
    check(interactive, {1, 1, 1}, {1, 1, 1});
    runtime->capturePending = {};
    runtime->setPowerLayoutStable(false);
    check(interactive, {1, 1, 1}, {1, 1, 1});
    runtime->setPowerLayoutStable(true);

    const auto confirmed = *manager.applied();
    auto partial = confirmed;
    ++partial.revision;
    std::erase_if(partial.physicalDisplays, [this](const auto &snapshot) {
        return snapshot.sessionId == thirdId();
    });
    ASSERT_TRUE(manager.installApplied(std::move(partial)));
    check(interactive, {1, 1, 1}, {1, 1, 1}); // Missing physical identity is unknown.

    partial = confirmed;
    partial.revision = manager.applied()->revision + 1;
    physical(partial.physicalDisplays, thirdId()).currentMode =
            physical(manager.hardware()->displays, thirdId()).currentMode;
    ASSERT_TRUE(manager.installApplied(std::move(partial)));
    check(interactive, {1, 1, 1}, {1, 1, 1}); // Mode without a viewport is inconsistent.

    partial = confirmed;
    partial.revision = manager.applied()->revision + 1;
    ASSERT_TRUE(manager.installApplied(std::move(partial)));
    check(interactive, {1, 1, 0}, {0, 1, 0});

    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    ASSERT_TRUE(runtime->configure(threeRoutes(true), Mode::Commit).succeeded);
    ASSERT_TRUE(third->isEnabled());
    // Native state contradicts the still-disabled publication.
    check(interactive, {1, 1, 1}, {1, 1, 1});
}

TEST_F(RuntimeVrrRoutesTest, DisabledConnectedPanelDoesNotPreventFreshExternalPrivateCommit)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    const auto configuration = request(false, true);
    // A speculative or rejected native test cannot reserve a private domain.
    accept = [](const auto &commit) { return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(runtime->configure(configuration, Mode::TestOnly).succeeded);
    EXPECT_TRUE(external->permitsFifoRoute());
    accept = {};
    ASSERT_TRUE(runtime->configure(configuration, Mode::TestOnly).succeeded);
    EXPECT_TRUE(external->permitsFifoRoute());
    ASSERT_TRUE(runtime->configure(configuration, Mode::Commit).succeeded);
    EXPECT_TRUE(external->isEnabled());
    EXPECT_FALSE(panel->isEnabled());
    EXPECT_TRUE(external->privateSoftwareCursorReady());
    EXPECT_FALSE(external->permitsFifoRoute());
    EXPECT_TRUE(panel->permitsFifoRoute());

    auto applied = *manager.applied();
    ++applied.revision;
    applied.logicalDisplays.erase(applied.logicalDisplays.begin());
    applied.logicalDisplays.front().primary = true;
    applied.logicalDisplays.front().bounds = {0, 0, 16, 16};
    applied.logicalDisplays.front().workArea = applied.logicalDisplays.front().bounds;
    physical(applied.physicalDisplays, panelId()).currentMode.reset();
    applied.placements.clear();
    ASSERT_TRUE(manager.installApplied(std::move(applied)));
    EXPECT_FALSE(runtimeCursor.isHardware());

    // An omitted live private route cannot be bypassed by a native batch
    // which enables only the other connector.
    auto incomplete = request(true, false);
    incomplete.displays.pop_back();
    const auto externalWrites = device.realCommitCount();
    const auto panelWrites = panelDevice.realCommitCount();
    EXPECT_EQ(runtime->configure(incomplete, Mode::TestOnly).error.code,
              display::DisplayErrorCode::InvalidLayout);
    EXPECT_EQ(runtime->configure(incomplete, Mode::Commit).error.code,
              display::DisplayErrorCode::InvalidLayout);
    EXPECT_EQ(device.realCommitCount(), externalWrites);
    EXPECT_EQ(panelDevice.realCommitCount(), panelWrites);
    EXPECT_TRUE(external->isEnabled());
    EXPECT_FALSE(panel->isEnabled());
}

TEST_F(RuntimeVrrRoutesTest, SettingsEnablesPreviouslyDetachedPanelWithIndependentVrr)
{
    base::file::TemporaryDirectory preferences {std::filesystem::temp_directory_path().string()};
    ASSERT_TRUE(preferences.isValid());
    // Real Settings path: test, commit, publish the preview and confirm it.
    display::CallbackNativeDisplayDelegate delegate(*manager.hardware(),
            [this](const auto &configuration, auto mode) {
                return runtime->configure(configuration, mode);
            },
            [this](const auto &displays, auto state) {
                return runtime->setPower(displays, state);
            });
    display::DisplayConfigurationController controller(&manager, &delegate,
            display::DisplayPreferences(preferences.path() + "/display.json"));
    const auto authority = controller.powerAuthorityChanged.connect([&] {
        runtime->setPowerLayoutStable(controller.powerLayoutStable());
    });
    std::optional<display::ConfigurationResult> finished;
    const auto completion = controller.operationFinished.connect(
            [&](const auto &, const auto &result) { finished = result; });
    const auto apply = [&](bool panelEnabled, const char *owner, int timeoutMs) {
        finished.reset();
        controller.apply(request(panelEnabled, true), owner, timeoutMs);
        ASSERT_TRUE(test::runUntil([&] { return finished.has_value(); }));
        ASSERT_TRUE(finished->succeeded) << finished->error.message;
    };

    // Start docked, with the explicitly disabled eDP route detached by
    // a real blocking native commit (not an omitted connector).
    ASSERT_NO_FATAL_FAILURE(apply(false, "topology", -1));
    ASSERT_FALSE(panel->isEnabled());
    ASSERT_FALSE(manager.mappingFor(panelId()));
    ASSERT_GT(panelDevice.realCommitCount(), 0u);
    ASSERT_GT(panel->nativeEpoch(), 0u);
    ASSERT_TRUE(panelEvents.empty());
    ASSERT_FALSE(panel->hasUnconfirmedNativeScanout());
    ASSERT_TRUE(external->privateSoftwareCursorReady());
    makeFullscreen(*external);
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));

    const auto externalEpoch = external->nativeEpoch();
    const auto externalModesets = [&] {
        return std::ranges::count_if(device.commits, [](const auto &commit) {
            return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                    && (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) && !commit.userData;
        });
    };
    const auto modesets = externalModesets();
    ASSERT_NO_FATAL_FAILURE(apply(true, "settings", 10000));
    ASSERT_FALSE(controller.previewToken().empty());
    finished.reset();
    controller.confirm(controller.previewToken(), "settings");
    ASSERT_TRUE(finished && finished->succeeded);
    ASSERT_TRUE(controller.powerLayoutStable());
    ASSERT_TRUE(panel->isEnabled());
    ASSERT_TRUE(manager.mappingFor(panelId()));
    EXPECT_TRUE(panel->privateSoftwareCursorReady());
    EXPECT_FALSE(panel->permitsFifoRoute());

    makeFullscreen(*panel);
    for (int frame = 0; frame < 5 && panel->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawPanel());
    EXPECT_EQ(panel->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(external->nativeEpoch(), externalEpoch);
    EXPECT_EQ(externalModesets(), modesets);
}

TEST_F(RuntimeVrrRoutesTest, PreviouslyLitOrdinaryPanelCannotBecomePrivateAfterOff)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    // An incomplete earlier configuration has ordinary native ownership.
    auto incomplete = request(true, false);
    incomplete.displays.pop_back();
    ASSERT_TRUE(runtime->configure(incomplete, Mode::Commit).succeeded);
    ASSERT_TRUE(panel->isEnabled());
    ASSERT_TRUE(panel->permitsFifoRoute());

    ASSERT_TRUE(runtime->configure(request(false, true), Mode::Commit).succeeded);
    ASSERT_FALSE(panel->isEnabled());
    ASSERT_FALSE(panel->hasUnconfirmedNativeScanout());
    ASSERT_TRUE(external->privateSoftwareCursorReady());

    ASSERT_TRUE(runtime->configure(request(true, true), Mode::Commit).succeeded);
    ASSERT_TRUE(panel->isEnabled());
    EXPECT_TRUE(panel->permitsFifoRoute());
    EXPECT_FALSE(panel->usesPrivateCursorPolicy());
    EXPECT_EQ(panel->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(RuntimeVrrRoutesTest, DockedPowerRouteAdmitsUnusedPanelWhenItWakes)
{
    using Power = display::NativeDisplayDelegate::PowerState;
    // Keep both logical destinations in the published layout. The powered
    // off panel has no native route, unlike a software-blanked CRTC.
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::Off).succeeded);
    ASSERT_EQ(manager.applied()->logicalDisplays.size(), 2u);
    ASSERT_TRUE(external->privateSoftwareCursorReady());
    ASSERT_FALSE(panel->isEnabled());
    ASSERT_TRUE(external->isEnabled());
    EXPECT_FALSE(runtimeCursor.isHardware());
    makeFullscreen(*external);
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));

    const auto externalEpoch = external->nativeEpoch();
    const auto externalWrites = device.realCommitCount();
    const auto woke = runtime->setPower({panelId()}, Power::On);
    ASSERT_TRUE(woke.succeeded);
    ASSERT_TRUE(panel->isEnabled());
    ASSERT_TRUE(external->isEnabled());
    EXPECT_EQ(external->nativeEpoch(), externalEpoch);
    EXPECT_EQ(device.realCommitCount(), externalWrites);
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_FALSE(external->permitsFifoRoute()); // retains its adaptive native domain
    EXPECT_FALSE(panel->permitsFifoRoute()); // unused, positively detached panel obtains private domain
    EXPECT_TRUE(panel->privateSoftwareCursorReady());
    EXPECT_FALSE(runtimeCursor.isHardware()); // no mixed hardware/software cursor routing
    runtimeInput.warpPointer({8.0, 8.0});
    runtimeInput.warpPointer({24.0, 8.0});
    EXPECT_FALSE(runtimeCursor.isHardware());
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    EXPECT_EQ(panelDevice.setCursorCalls, 0);
    EXPECT_EQ(panelDevice.moveCursorCalls, 0);

    // Closing the lid again does not reset the external CRTC's phase or
    // replace its private owner.
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::Off).succeeded);
    EXPECT_FALSE(panel->isEnabled());
    EXPECT_FALSE(external->permitsFifoRoute());
    EXPECT_EQ(external->nativeEpoch(), externalEpoch);
    EXPECT_EQ(device.realCommitCount(), externalWrites);
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
}

TEST_F(RuntimeVrrRoutesTest, Mixed240And60HzFirstModesetReservesOnlyCapableRoute)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    using Power = display::NativeDisplayDelegate::PowerState;
    panel->setExperimentalVrr(false);
    const auto configuration = request(true, true);
    ASSERT_TRUE(runtime->configure(configuration, Mode::TestOnly).succeeded);
    EXPECT_TRUE(external->permitsFifoRoute());
    EXPECT_TRUE(panel->permitsFifoRoute());
    ASSERT_TRUE(runtime->configure(configuration, Mode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    ASSERT_TRUE(external->privateSoftwareCursorReady());
    ASSERT_TRUE(panel->ordinarySoftwareCursorReady());
    EXPECT_DOUBLE_EQ(external->refreshRate(), 240);
    EXPECT_DOUBLE_EQ(panel->refreshRate(), 60);
    EXPECT_FALSE(external->permitsFifoRoute());
    EXPECT_TRUE(panel->permitsFifoRoute());
    EXPECT_EQ(panel->acceptedVrrHint(), std::optional<bool>(false));

    makeFullscreen(*external);
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    // The configuration controller temporarily revokes desired-power
    // authority during any preview. A confirmed, unchanged live route
    // keeps its adaptive timing even while the other mapping is previewed.
    runtime->setPowerLayoutStable(false);
    auto preview = *manager.applied();
    ++preview.revision;
    preview.logicalDisplays.front().rotation = display::DisplayRotation::Rotate180;
    ASSERT_TRUE(manager.installApplied(std::move(preview)));
    ASSERT_NO_FATAL_FAILURE(drawExternal());
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    runtime->setPowerLayoutStable(true);

    const auto externalEpoch = external->nativeEpoch();
    const auto externalWrites = device.realCommitCount();
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::Off).succeeded);
    EXPECT_FALSE(panel->isEnabled());
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::On).succeeded);
    EXPECT_TRUE(panel->isEnabled());
    EXPECT_EQ(panel->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(external->nativeEpoch(), externalEpoch);
    EXPECT_EQ(device.realCommitCount(), externalWrites);
    EXPECT_FALSE(runtimeCursor.isHardware());
}

TEST_F(RuntimeVrrRoutesTest, TwoFreshCapableRoutesKeepIndependentNativeOwnership)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    using Power = display::NativeDisplayDelegate::PowerState;
    const auto configuration = request(true, true);
    ASSERT_TRUE(runtime->configure(configuration, Mode::TestOnly).succeeded);
    EXPECT_TRUE(panel->permitsFifoRoute());
    EXPECT_TRUE(external->permitsFifoRoute());
    ASSERT_TRUE(runtime->configure(configuration, Mode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    ASSERT_TRUE(panel->privateSoftwareCursorReady());
    ASSERT_TRUE(external->privateSoftwareCursorReady());
    EXPECT_FALSE(panel->permitsFifoRoute());
    EXPECT_FALSE(external->permitsFifoRoute());
    makeFullscreen(*panel);
    makeFullscreen(*external);
    // Independent fake DRM queues and native sequence counters at different
    // nominal refresh rates. The second route must qualify even while the
    // first is already adaptive.
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    for (int frame = 0; frame < 5 && panel->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawPanel());
    ASSERT_EQ(panel->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    const auto epoch = external->nativeEpoch();
    const auto writes = device.realCommitCount();
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::Off).succeeded);
    EXPECT_FALSE(panel->isEnabled());
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(external->nativeEpoch(), epoch);
    EXPECT_EQ(device.realCommitCount(), writes);
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::On).succeeded);
    EXPECT_TRUE(panel->privateSoftwareCursorReady());
    EXPECT_EQ(panel->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(external->nativeEpoch(), epoch);
    EXPECT_EQ(device.realCommitCount(), writes);
}

TEST_F(RuntimeVrrRoutesTest, FractionalPanelReservesIndependentCompositedTiming)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    auto configuration = request(true, true);
    configuration.displays.front().scale = *compositor::OutputScale::fromNumerator(210);
    const auto validation = display::DisplayConfigurationValidator::validateExtended(
            *manager.hardware(), manager.applied()->revision, configuration);
    ASSERT_TRUE(validation.succeeded);
    ASSERT_TRUE(runtime->configure(configuration, Mode::TestOnly).succeeded);
    EXPECT_TRUE(panel->permitsFifoRoute());
    ASSERT_TRUE(runtime->configure(configuration, Mode::Commit).succeeded);
    ASSERT_TRUE(panel->privateSoftwareCursorReady());
    ASSERT_TRUE(external->privateSoftwareCursorReady());

    auto applied = *manager.applied();
    ++applied.revision;
    for (auto &logical : applied.logicalDisplays) {
        const bool isPanel = logical.hasDestination(panelId());
        logical.bounds = validation.logicalBounds.at(isPanel ? panelId() : externalId());
        logical.workArea = logical.bounds;
        logical.primary = !isPanel;
        if (isPanel)
            logical.scale = configuration.displays.front().scale;
    }
    applied.placements = validation.normalized.placements;
    ASSERT_TRUE(manager.installApplied(std::move(applied)));
    EXPECT_EQ(panelModel.logicalSize(), base::Size(10, 10));
    EXPECT_TRUE(manager.allowsVrrMapping(panelId(), panelModel.pixelSize));
    EXPECT_FALSE(manager.allowsDirectScanout(panelId(), panelModel.pixelSize));
    makeFullscreen(*panel);
    for (int frame = 0; frame < 5 && panel->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawPanel());
    ASSERT_EQ(panel->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_EQ(panel->directScanoutFrames(), 0u);
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(false));

    // Withdraw timing authority through a transform without changing the
    // native mode. The affected route must return to fixed before publication.
    const auto externalEpoch = external->nativeEpoch();
    configuration.base.appliedRevision = manager.applied()->revision;
    configuration.displays.front().rotation = display::DisplayRotation::Rotate180;
    ASSERT_TRUE(runtime->configure(configuration, Mode::Commit).succeeded);
    EXPECT_EQ(panel->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(external->nativeEpoch(), externalEpoch);
}

TEST_F(RuntimeVrrRoutesTest, LocalFixedResumeDefersUntilUnrelatedPreviewSettles)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    panel->setExperimentalVrr(false);
    ASSERT_TRUE(runtime->configure(request(true, true), Mode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    makeFullscreen(*external);
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));

    const auto panelEpoch = panel->nativeEpoch();
    const auto panelModesets = [&] {
        return std::ranges::count_if(panelDevice.commits, [](const auto &commit) {
            return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                    && (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) && !commit.userData;
        });
    };
    const auto panelWrites = panelModesets();
    runtime->setPowerLayoutStable(false);
    // A fault at A must not reenable anything during an unconfirmed
    // preview, nor tear down B. Keep the actual local verified-Off ticket.
    external->setFlipTimeout(std::chrono::milliseconds(20));
    external->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(completedExternal + 1));
    ASSERT_TRUE(test::runUntil([&] {
        return !external->isEnabled() && external->hasPendingVrrLocalResume();
    }));
    EXPECT_TRUE(panel->isEnabled());
    EXPECT_EQ(panel->nativeEpoch(), panelEpoch);
    EXPECT_EQ(panelModesets(), panelWrites);

    // An unrelated confirmed publication does not change A's own desired
    // mapping/generation. Once stable, the exact existing owner can resume
    // fixed composition without a blanket re-enable or global reprobe.
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    runtime->setPowerLayoutStable(true);
    ASSERT_TRUE(test::runUntil([&] { return external->isEnabled(); }));
    EXPECT_FALSE(external->hasPendingVrrLocalResume());
    EXPECT_FALSE(external->permitsFifoRoute());
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(panel->nativeEpoch(), panelEpoch);
    EXPECT_EQ(panelModesets(), panelWrites);
}

TEST_F(RuntimeVrrRoutesTest, VerifiedDarkRouteAdoptsItsOwnConfirmedGeometry)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    panel->setExperimentalVrr(false);
    ASSERT_TRUE(runtime->configure(request(true, true), Mode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    makeFullscreen(*external);
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));

    const auto panelEpoch = panel->nativeEpoch();
    runtime->setPowerLayoutStable(false);
    // Move the adaptive destination itself without changing its mode,
    // native owner, or desired power. During preview only its old
    // confirmed authority is valid.
    auto preview = *manager.applied();
    ++preview.revision;
    preview.logicalDisplays.back().bounds = {0, 16, 16, 16};
    preview.logicalDisplays.back().workArea = preview.logicalDisplays.back().bounds;
    preview.placements = {{externalId(), panelId(), display::LayoutEdge::Bottom, 0}};
    ASSERT_TRUE(manager.installApplied(std::move(preview)));

    external->setFlipTimeout(std::chrono::milliseconds(20));
    external->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(completedExternal + 1));
    ASSERT_TRUE(test::runUntil([&] {
        return !external->isEnabled() && external->hasPendingVrrLocalResume();
    }));
    // The old token must not reopen the output during unconfirmed preview.
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_FALSE(external->isEnabled());
    ASSERT_TRUE(external->hasPendingVrrLocalResume());

    // The new confirmed viewport authorizes the *same* native dark
    // owner to consume its existing bounded local fixed-resume attempt.
    runtime->setPowerLayoutStable(true);
    ASSERT_TRUE(test::runUntil([&] { return external->isEnabled(); }));
    EXPECT_FALSE(external->hasPendingVrrLocalResume());
    EXPECT_FALSE(external->permitsFifoRoute());
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(panel->nativeEpoch(), panelEpoch);
    EXPECT_TRUE(panel->isEnabled());
    EXPECT_EQ(manager.mappingFor(externalId())->logicalBounds, (base::Rect{0, 16, 16, 16}));
}

TEST_F(RuntimeVrrRoutesTest, UnchangedDarkRecoveryDoesNotBlockPeerLayoutChange)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    using Power = display::NativeDisplayDelegate::PowerState;
    panel->setExperimentalVrr(false);
    // Match the actual published arrangement: the panel is primary at (0,0),
    // the external output remains at (16,0) through both refresh changes.
    auto original = request(true, true);
    original.primary = panelId();
    original.placements = {{externalId(), panelId(), display::LayoutEdge::Right, 0}};
    ASSERT_TRUE(runtime->configure(original, Mode::Commit).succeeded);
    ASSERT_NO_FATAL_FAILURE(publishConfirmedLayout());
    makeFullscreen(*external);
    for (int frame = 0; frame < 5 && external->acceptedVrrHint() != true; ++frame)
        ASSERT_NO_FATAL_FAILURE(drawExternal());
    ASSERT_EQ(external->acceptedVrrHint(), std::optional<bool>(true));

    // A is logically On but native Off during a deferred local recovery.
    runtime->setPowerLayoutStable(false);
    external->setFlipTimeout(std::chrono::milliseconds(20));
    external->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(completedExternal + 1));
    ASSERT_TRUE(test::runUntil([&] {
        return !external->isEnabled() && external->hasPendingVrrLocalResume();
    }));
    ASSERT_FALSE(external->hasUnconfirmedPrivateScanout());
    // A rejects every attempt to turn it back on; this must not prevent B
    // testing or applying its own mode (even in a complete layout request).
    accept = [&](const auto &commit) {
        bool found = false;
        const auto active = propertyValue(commit.request, external->crtcId(), 21, &found);
        return !found || active == 0;
    };
    original.base.appliedRevision = manager.applied()->revision;
    auto lower = original;
    lower.displays.front().mode = physical(manager.hardware()->displays, panelId()).modes.back();
    ASSERT_EQ(lower.displays.front().mode.refreshMilliHz, 50000);
    const auto darkEpoch = external->nativeEpoch();
    const auto writes = device.commits.size();
    ASSERT_TRUE(runtime->configure(lower, Mode::TestOnly).succeeded);
    EXPECT_EQ(device.commits.size(), writes);
    EXPECT_TRUE(external->hasPendingVrrLocalResume());
    ASSERT_TRUE(runtime->configure(lower, Mode::Commit).succeeded);
    EXPECT_EQ(panel->mode().clock, 25u);
    EXPECT_EQ(device.commits.size(), writes);
    EXPECT_EQ(external->nativeEpoch(), darkEpoch);
    EXPECT_TRUE(external->hasPendingVrrLocalResume());
    EXPECT_FALSE(external->isEnabled());

    auto applied = *manager.applied();
    ++applied.revision;
    physical(applied.physicalDisplays, panelId()).currentMode = lower.displays.front().mode;
    ASSERT_TRUE(manager.installApplied(std::move(applied)));
    runtime->setPowerLayoutStable(true);
    ASSERT_TRUE(test::runUntil([&] { return external->hasFailedVrrLocalResume(); }));
    ASSERT_FALSE(external->isEnabled());
    ASSERT_FALSE(external->hasUnconfirmedPrivateScanout());

    // The local attempt can retire its rejected reanchor token and advance
    // the sequence epoch without changing the verified native Off. Prove
    // that it attempted a resume but accepted no external native write.
    const auto failedEpoch = external->nativeEpoch();
    const auto failedWrites = device.commits.size();
    ASSERT_GT(failedWrites, writes);
    bool sawRealAttempt = false;
    for (size_t i = writes; i < failedWrites; ++i) {
        const auto &commit = device.commits[i];
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            continue;
        sawRealAttempt = true;
        bool found = false;
        const auto active = propertyValue(commit.request, external->crtcId(), 21, &found);
        ASSERT_TRUE(found);
        EXPECT_EQ(active, 1u); // Rejected by the filter above; never another accepted Off.
    }
    EXPECT_TRUE(sawRealAttempt);

    // After the bounded local attempt actually failed, changing B back must
    // still neither retry A nor consume its failed state.
    original.base.appliedRevision = manager.applied()->revision;
    ASSERT_TRUE(runtime->configure(original, Mode::TestOnly).succeeded);
    ASSERT_TRUE(runtime->configure(original, Mode::Commit).succeeded);
    EXPECT_EQ(panel->mode().clock, 30u);
    EXPECT_EQ(device.commits.size(), failedWrites);
    EXPECT_EQ(external->nativeEpoch(), failedEpoch);
    EXPECT_TRUE(external->hasFailedVrrLocalResume());
    EXPECT_FALSE(external->isEnabled());
    EXPECT_FALSE(external->hasUnconfirmedPrivateScanout());
    applied = *manager.applied();
    ++applied.revision;
    physical(applied.physicalDisplays, panelId()).currentMode = original.displays.front().mode;
    ASSERT_TRUE(manager.installApplied(std::move(applied)));

    // A real mapping change on A still tests its native configuration,
    // rather than filtering it out just because it is dark.
    auto rotateExternal = original;
    rotateExternal.base.appliedRevision = manager.applied()->revision;
    rotateExternal.displays.back().rotation = display::DisplayRotation::Rotate180;
    EXPECT_FALSE(runtime->configure(rotateExternal, Mode::TestOnly).succeeded);
    EXPECT_GT(device.commits.size(), failedWrites);
    EXPECT_TRUE(external->hasFailedVrrLocalResume());

    // An explicit power On for A can recover it when the device works.
    accept = {};
    ASSERT_TRUE(runtime->setPower({externalId()}, Power::On).succeeded);
    EXPECT_TRUE(external->isEnabled());
    EXPECT_FALSE(external->hasFailedVrrLocalResume());
    EXPECT_EQ(external->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(RuntimeVrrRoutesTest, OmittedNativeRouteNeverProvidesFreshReservation)
{
    using Mode = display::NativeDisplayDelegate::ConfigureMode;
    auto incomplete = request(false, true);
    incomplete.displays.erase(incomplete.displays.begin());
    // Even an apparently disabled fresh native object may still be showing
    // an inherited CRTC; an omitted connector is not a native disable.
    ASSERT_TRUE(runtime->configure(incomplete, Mode::Commit).succeeded);
    EXPECT_TRUE(external->isEnabled());
    EXPECT_TRUE(external->permitsFifoRoute());
    EXPECT_FALSE(external->usesPrivateCursorPolicy());
    // A new complete layout cannot promote the now-used public allocation.
    ASSERT_TRUE(runtime->configure(request(false, true), Mode::Commit).succeeded);
    EXPECT_TRUE(external->permitsFifoRoute());
}

TEST_F(RuntimeVrrRoutesTest, PoweredOffMirrorDestinationDoesNotPermitPrivateRoute)
{
    using Power = display::NativeDisplayDelegate::PowerState;
    auto mirrored = *manager.applied();
    ++mirrored.revision;
    mirrored.logicalDisplays.front().destinations.push_back(externalId());
    mirrored.logicalDisplays.pop_back();
    mirrored.placements.clear();
    ASSERT_TRUE(manager.installApplied(std::move(mirrored)));
    ASSERT_TRUE(runtime->setPower({panelId()}, Power::Off).succeeded);
    EXPECT_FALSE(panel->isEnabled());
    EXPECT_TRUE(external->isEnabled());
    EXPECT_TRUE(external->permitsFifoRoute());
}

TEST_F(DrmVrrOutputTest, PrivateOptInWithoutExplicitAssignedCursorPlaneStaysOrdinary)
{
    drm->setExperimentalVrr(true);
    drm->setVrrRouteQuery([] { return true; }, true);
    EXPECT_NE(drm->statsLine().find("experimental-vrr-private false"), std::string::npos);
    EXPECT_FALSE(drm->waitingForPrivateNativeCursorClear());
    ASSERT_TRUE(drm->enable());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
}

class ExperimentalVrrForeignCursorTest : public ExperimentalVrrOutputTest
{
protected:
    void addTestPlanes(Output::Config &config) const override
    {
        ExperimentalVrrOutputTest::addTestPlanes(config);
        auto &cursor = config.planes.back();
        cursor.properties.insert("CRTC_ID", cursor.properties.id("CRTC_ID"), config.crtcId + 1);
    }
};

TEST_F(ExperimentalVrrForeignCursorTest, ForeignAttachedCursorPlaneNeverAdmitsPrivateDomain)
{
    const auto allocations = device.liveDumbBuffers;
    ASSERT_GT(allocations, 0);
    configureExperiment();
    EXPECT_NE(drm->statsLine().find("experimental-vrr-private false"), std::string::npos);
    EXPECT_EQ(device.liveDumbBuffers, allocations); // Ordinary path keeps its own cursor allocation.
    EXPECT_FALSE(drm->waitingForPrivateNativeCursorClear());
    ASSERT_TRUE(drm->enable());
    bool found = false;
    propertyValue(device.commits.back().request, kCursorPlane,
                  initialConfig.planes.back().properties.id("CRTC_ID"), &found);
    EXPECT_FALSE(found); // Never detach another CRTC's cursor in the ordinary fallback.
}

TEST_F(ExperimentalVrrOutputTest, PrivateSoftwareCursorStaysNonNativeAcrossSeatLossAndRecovery)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    const uint8_t pixel[] = {20, 40, 80, 255};
    EXPECT_TRUE(drm->privateSoftwareCursorReady());
    EXPECT_FALSE(drm->setCursorImage({pixel, {1, 1}, 4, {}}));
    active = false;
    drm->disable();
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    EXPECT_TRUE(drm->waitingForPrivateNativeCursorClear());
    EXPECT_FALSE(drm->privateSoftwareCursorReady());
    EXPECT_TRUE(drm->setCursorImage({pixel, {1, 1}, 4, {}})); // No scene duplicate under lost authority.
    drm->moveCursor({50, 60});
    drm->hideCursor();
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
    active = true;
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_FALSE(drm->waitingForPrivateNativeCursorClear());
    EXPECT_FALSE(drm->privateSoftwareCursorReady()); // Off, no scene shown.
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
}

TEST_F(ExperimentalVrrOutputTest, SeatLossDuringPrepareCancelsPrivateImageBeforeAnyNativeIoctl)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    const auto writes = device.realCommitCount();
    const auto pendingEvents = events.size();
    bool lost = false;
    drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t frame) {
        renderer.setOutputContext({output.name, base::Rect(drm->size()), drm->size(), 1, 0, frame});
        active = false;
        lost = true;
        drm->disable();
    });
    drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(test::runUntil([&] { return lost; }, std::chrono::milliseconds(1000)));
    EXPECT_EQ(device.realCommitCount(), writes);
    EXPECT_EQ(events.size(), pendingEvents);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(drm->hasUnconfirmedPrivateScanout());
    active = true;
    ASSERT_TRUE(drm->retireForReprobe(true, true));
}

TEST_F(ExperimentalVrrOutputTest, ReentrantTimeoutDefersRecoveryUntilAcceptedPrivateSubmissionReturns)
{
    configureExperiment();
    drm->setSecureScanout(true);
    drm->setFlipTimeout(std::chrono::milliseconds(10));
    int checked = 0, notified = 0;
    drm->setSecureContentCheck([&](double) {
        // Security is evaluated before the real ioctl. A nested event loop
        // cannot time out a native image that has not been submitted.
        ++checked;
        EXPECT_EQ(device.realCommitCount(), 0u);
        const int before = released;
        test::runFor(std::chrono::milliseconds(80));
        EXPECT_EQ(device.realCommitCount(), 0u);
        EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
        EXPECT_EQ(released, before);
        EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
        return true;
    });
    drm->presentationSubmitted = [&](const auto &) {
        // A real watchdog now belongs to the accepted, installed image.
        // Dispatch it without a fake page-flip receipt. Native recovery
        // must wait until this reentrant submission observer returns.
        ++notified;
        EXPECT_EQ(device.realCommitCount(), 1u);
        const int before = released;
        test::runFor(std::chrono::milliseconds(80));
        EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 1u);
        EXPECT_EQ(device.realCommitCount(), 1u); // No nested native Off.
        EXPECT_EQ(released, before); // Accepted owner still held.
        EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    };
    EXPECT_FALSE(drm->enable()); // Outer recovery retires only the accepted owner.
    EXPECT_EQ(checked, 1);
    EXPECT_EQ(notified, 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 0u);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 1u);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(released, 1); // Only the verified blocking Off released it.
    EXPECT_EQ(pacing, 0);
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // Actual dark proof, not a presented frame.
    expectFixed(device.commits.back().request);
    drm->presentationSubmitted = {};
}

TEST_F(ExperimentalVrrOutputTest, RejectedConfigurationDrainsPendingTimeoutAfterOuterReturn)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    drm->setFlipTimeout(std::chrono::milliseconds(8));
    auto content = std::make_shared<render::PresentationContent>();
    auto results = std::make_shared<std::vector<render::PresentationResult>>();
    content->add([results](const auto &result) { results->push_back(result); });
    drm->setRenderCallback([content](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        renderer.presentationSubmission->add(content, false);
    });
    drawNext(); // No kernel event for this outstanding owned frame.
    ASSERT_TRUE(results->empty());
    const auto before = device.realCommitCount();
    const auto oldPacing = pacing;
    const auto oldEvents = events.size();
    const auto oldReleased = released;
    bool insideTest = false;
    int offs = 0;
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            insideTest = true;
            test::runFor(std::chrono::milliseconds(60));
            EXPECT_EQ(device.realCommitCount(), before);
            EXPECT_EQ(released, oldReleased);
            insideTest = false;
            return false;
        }
        EXPECT_FALSE(insideTest);
        bool found = false;
        if (propertyValue(commit.request, 7, 21, &found) == 0 && found)
            ++offs;
        return true;
    };
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true}}, true));
    EXPECT_EQ(offs, 0);
    EXPECT_EQ(released, oldReleased + 1); // Only the unsubmitted configure target.
    ASSERT_TRUE(test::runUntil([&] { return offs != 0; }));
    test::processPendingEvents();
    EXPECT_EQ(offs, 1);
    EXPECT_EQ(device.realCommitCount(), before + 1);
    EXPECT_EQ(events.size(), oldEvents);
    EXPECT_EQ(pacing, oldPacing); // The lost flip was not synthesized.
    ASSERT_EQ(results->size(), 1u);
    EXPECT_FALSE(results->front().valid());
    actual(oldEvents - 1); // Late event after recovery cannot deliver the same feedback again.
    EXPECT_EQ(results->size(), 1u);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(released, oldReleased + 3); // Previous and pending native owners retired after real Off.
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_FALSE(drm->isEnabled());
}

TEST_F(ExperimentalVrrOutputTest, RejectedConfigurationRearmsOrdinaryPrivateFrameWakeup)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    const auto before = device.realCommitCount();
    const auto count = events.size();
    drm->scheduleFrame(Output::Reason::Surface);
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            return true;
        test::runFor(std::chrono::milliseconds(60)); // Consume the ordinary one-shot.
        EXPECT_EQ(device.realCommitCount(), before);
        return false;
    };
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true}}, true));
    accept = {};
    ASSERT_TRUE(waitEvents(count + 1)); // No subsequent input or request.
    EXPECT_FALSE(*lifetimeFault);
    actual(count);
}

TEST_F(ExperimentalVrrOutputTest, UncertainPrivateRetirementJoinsWorkerBeforeRevocation)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drawNext(); // both previous and pending private GBM/FB owners retained
    auto *route = drm.get();
    const auto liveRoute = route->weakPtr();
    const int oldReleased = released;
    std::atomic<bool> entered = false, workerReturned = false, contextDropped = false;
    std::promise<void> releaseWorker;
    const auto gate = releaseWorker.get_future().share();
    auto owner = std::shared_ptr<void>(nullptr, [&](void *) { contextDropped = true; });
    auto worker = std::make_unique<backend::AmdgpuBoost>(
            [&, gate, owner = std::move(owner)](bool peak) {
                if (peak) {
                    entered = true;
                    // Bounded fake stall; the subscription reset will release
                    // it before the destructor has to join this worker.
                    const bool signaled = gate.wait_for(std::chrono::seconds(2))
                            == std::future_status::ready;
                    workerReturned = true;
                    return signaled;
                }
                return true;
            });
    bool disconnectedBeforeWorker = false;
    auto forwarded = std::make_shared<base::Subscription>(
            worker->sleepReleaseChanged.connect([] {}));
    base::Subscription disconnect([&] {
        disconnectedBeforeWorker = !contextDropped.load();
        forwarded->reset();
        releaseWorker.set_value();
    });
    class Session final : public backend::Session {
    public:
        std::string seatName() const override { return "test"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int id) override { onClose(id); }
        void switchSession(int) override {}
        std::function<void(int)> onClose;
    } session;
    bool revoked = false;
    session.onClose = [&](int id) {
        EXPECT_EQ(id, 88);
        EXPECT_TRUE(disconnectedBeforeWorker);
        EXPECT_TRUE(workerReturned.load());
        EXPECT_TRUE(contextDropped.load()); // callable/context destroyed only after thread join
        EXPECT_TRUE(liveRoute);
        if (liveRoute)
            EXPECT_FALSE(liveRoute->compositorFrameDrawn); // no captured pointer into freed worker
        EXPECT_EQ(released, oldReleased); // uncertain native owners survive until revoke
        active = false; // the fake session no longer has native authority
        revoked = true;
    };
    auto backend = std::make_unique<backend::DrmBackend>(&session);
    backend::DrmBackendTestAccess::adopt(*backend, std::move(drm));
    backend::DrmBackendTestAccess::attachBoost(*backend, std::move(worker), std::move(disconnect), 88);
    backend->expectAnimation();
    ASSERT_TRUE(test::runUntil([&] { return entered.load(); }));
    accept = [&](const auto &commit) {
        bool found = false;
        const uint64_t state = propertyValue(commit.request, route->crtcId(), 21, &found);
        return !(found && state == 0); // Off rejected: no proof native owners retired.
    };
    backend.reset();
    EXPECT_TRUE(revoked);
    EXPECT_EQ(released, oldReleased + 2);
    EXPECT_TRUE(*lifetimeFault);
    accept = {};
    active = true;
    auto replacement = secondOutput();
    ASSERT_TRUE(replacement);
    replacement->setExperimentalVrr(true, lifetimeFault);
    replacement->setVrrRouteQuery([] { return true; }, true);
    EXPECT_FALSE(replacement->usesPrivateCursorPolicy()); // lifetime latch survives reprobe
    EXPECT_EQ(device.setCursorCalls, 0);
    EXPECT_EQ(device.moveCursorCalls, 0);
}

TEST_F(DrmOutputTest, ReprobePreflightDefersDuringOrdinaryBlockingOwnerInstallation)
{
    class Session final : public backend::Session {
    public:
        std::string seatName() const override { return "test"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } session;
    backend::DrmBackend nativeBackend(&session);
    auto *route = drm.get();
    backend::DrmBackendTestAccess::adopt(nativeBackend, std::move(drm));

    EXPECT_TRUE(nativeBackend.canReprobe());
    bool tested = false, committed = false;
    accept = [&](const auto &commit) {
        EXPECT_FALSE(nativeBackend.canReprobe());
        EXPECT_FALSE(nativeBackend.reprobe()); // no topology replacement inside either ioctl
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            tested = true;
        else
            committed = true;
        return true;
    };
    const bool configured = Output::configure({{route, route->mode(), true}}, false);
    accept = {};
    ASSERT_TRUE(configured);
    EXPECT_TRUE(tested);
    EXPECT_TRUE(committed);
    EXPECT_TRUE(nativeBackend.canReprobe());
}

TEST_F(DrmOutputTest, UncertainFixedRetirementRetainsClientAndCompositorUntilDeviceRevoked)
{
    update();
    ASSERT_TRUE(drm->enable());
    drm->setFlipTimeout(std::chrono::seconds(10));
    nativeFlip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    ASSERT_EQ(storage->references, 1); // accepted client image, no completion yet
    ASSERT_EQ(acquired - released, 1); // previous compositor image still read by KMS
    const int oldReleased = released;
    const auto client = storage;
    auto *route = drm.get();
    const auto liveRoute = route->weakPtr();
    accept = [route](const auto &commit) {
        bool found = false;
        const auto state = propertyValue(commit.request, route->crtcId(), 21, &found);
        return !(found && state == 0); // detach rejected by the native device
    };

    class Session final : public backend::Session {
    public:
        std::string seatName() const override { return "test"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int id) override { if (onClose) onClose(id); }
        void switchSession(int) override {}
        std::function<void(int)> onClose;
    } session;
    auto backend = std::make_unique<backend::DrmBackend>(&session);
    backend::DrmBackendTestAccess::adopt(*backend, std::move(drm));
    backend::DrmBackendTestAccess::attachDeviceIdentity(*backend, 88);
    bool revoked = false;
    session.onClose = [&](int id) {
        EXPECT_EQ(id, 88);
        EXPECT_TRUE(liveRoute);
        EXPECT_EQ(client->references, 1);
        EXPECT_EQ(released, oldReleased);
        active = false;
        revoked = true;
    };
    route->disable(); // a logical disable alone cannot release either buffer
    EXPECT_TRUE(route->hasUnconfirmedNativeScanout());
    EXPECT_EQ(client->references, 1);
    EXPECT_EQ(released, oldReleased);
    EXPECT_FALSE(backend->tryNextConfigurationResources()); // cannot replace held owners
    backend.reset();
    EXPECT_TRUE(revoked);
    EXPECT_FALSE(liveRoute);
    EXPECT_EQ(client->references, 0);
    EXPECT_EQ(client->releases, 1);
    EXPECT_EQ(released, oldReleased + 1);
    accept = {};
}

TEST(ExperimentalVrrRecovery, NativeInvalidationEvaluatesGuardOnItsOwnEventLoopTurn)
{
    class Session final : public backend::Session {
    public:
        std::string seatName() const override { return "test"; }
        bool isActive() const override { return true; }
        int openDevice(const std::string &, int *) override { return -1; }
        void closeDevice(int) override {}
        void switchSession(int) override {}
    } session;
    backend::DrmBackend backend(&session);
    std::vector<int> order;
    bool valid = true;
    const auto subscription = backend.outputsInvalidated.connect([&] { order.push_back(2); });
    backend.invalidateOutputsLater([&] { order.push_back(1); return valid; });
    core::mainLoop()->post([&] { valid = false; order.push_back(3); });
    ASSERT_TRUE(test::runUntil([&] { return order.size() >= 3; }, std::chrono::milliseconds(1000)));
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3})); // No second unguarded posted invalidation.
    backend.invalidateOutputsLater([&] { order.push_back(4); return valid; });
    ASSERT_TRUE(test::runUntil([&] { return order.size() >= 4; }, std::chrono::milliseconds(1000)));
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3, 4}));
}

TEST_F(DrmOutputTest, VrrRequiresTheCorrectObjectsAndAConnectorCapability)
{
    EXPECT_FALSE(drm->vrrKmsCapable());
    EXPECT_FALSE(drm->acceptedVrrHint());
    ASSERT_TRUE(drm->enable());
    bool written = false;
    propertyValue(device.commits.back().request, 7, 25, &written);
    EXPECT_FALSE(written);

    // Well-named properties on wrong objects do not authorize these writes.
    cutefish::testing::FakeDrmDevice wrong;
    initialConfig.crtcProperties.insert("vrr_capable", 25, 1);
    initialConfig.connectorProperties.insert("VRR_ENABLED", 26, 1);
    auto output = secondOutput(false, &wrong);
    ASSERT_TRUE(output);
    EXPECT_FALSE(output->vrrKmsCapable());
    ASSERT_TRUE(output->enable());
    for (const auto &property : wrong.commits.back().request.properties) {
        EXPECT_NE(property.propertyId, 25u);
        EXPECT_NE(property.propertyId, 26u);
    }
}

TEST_F(DrmOutputTest, EvenAnIncapableConnectorDisablesAnInheritedCrtcVrrHint)
{
    cutefish::testing::FakeDrmDevice other;
    initialConfig.crtcProperties.insert("VRR_ENABLED", 25, 1);
    initialConfig.connectorProperties.insert("vrr_capable", 26, 0);
    auto output = secondOutput(false, &other);
    ASSERT_TRUE(output);
    EXPECT_FALSE(output->vrrKmsCapable());
    EXPECT_FALSE(output->acceptedVrrHint());
    ASSERT_TRUE(output->enable());
    bool written = false;
    EXPECT_EQ(propertyValue(other.commits.back().request, 7, 25, &written), 0u);
    EXPECT_TRUE(written);
    EXPECT_EQ(output->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(DrmVrrOutputTest, TestOnlyAndFailedModesetDoNotPublishAnAcceptedHint)
{
    EXPECT_TRUE(drm->vrrKmsCapable());
    EXPECT_FALSE(drm->acceptedVrrHint());
    const std::vector<Output::Configuration> change = {{drm.get(), drm->mode(), true}};
    ASSERT_TRUE(Output::configure(change, true));
    ASSERT_EQ(device.commits.size(), 1u);
    expectFixed(device.commits.back().request);
    EXPECT_FALSE(drm->acceptedVrrHint());
    EXPECT_FALSE(drm->isEnabled());

    accept = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(Output::configure(change, false));
    expectFixed(device.commits.back().request);
    EXPECT_FALSE(drm->acceptedVrrHint());
    EXPECT_FALSE(drm->isEnabled());

    accept = {};
    ASSERT_TRUE(Output::configure(change, false));
    expectFixed(device.commits.back().request);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(DrmVrrOutputTest, OrdinaryFlipsDoNotReprogramVrrButDisableAndResumeDo)
{
    ASSERT_TRUE(drm->enable());
    expectFixed(device.commits.back().request);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    flip(0);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_FALSE(device.commits.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    bool written = false;
    propertyValue(device.commits.back().request, drm->crtcId(), kVrrHint, &written);
    EXPECT_FALSE(written);
    flip(1);

    drm->disable();
    expectFixed(device.commits.back().request);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    ASSERT_TRUE(drm->enable());
    expectFixed(device.commits.back().request);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    ASSERT_TRUE(drm->retireForReprobe(false));
    expectFixed(device.commits.back().request);
    for (const auto &property : device.commits.back().request.properties)
        EXPECT_NE(property.objectId, drm->connectorId());
}

TEST_F(DrmVrrOutputTest, JointModesetUsesOneHintPerCrtc)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true},
                                  {second.get(), second->mode(), true}}, false));
    for (const auto &commit : device.commits) {
        expectFixed(commit.request, drm->crtcId());
        expectFixed(commit.request, second->crtcId());
        for (const auto &property : commit.request.properties) {
            if (property.propertyId == kVrrHint)
                EXPECT_TRUE(property.objectId == drm->crtcId()
                            || property.objectId == second->crtcId());
        }
    }
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(second->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(DrmVrrOutputTest, CompensationRestoresTheAcceptedFixedHintRatherThanTheProbe)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    const auto oldBlob = propertyValue(device.commits.back().request, drm->crtcId(), 20);
    device.commits.clear();
    other.commits.clear();
    const auto mode = drm->mode();
    auto next = mode;
    next.clock += 5;
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), next, true},
                                   {second.get(), next, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    ASSERT_EQ(device.realCommitCount(), 2u);
    expectFixed(device.commits.back().request);
    EXPECT_EQ(propertyValue(device.commits.back().request, drm->crtcId(), 20), oldBlob);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(second->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(drm->mode().clock, mode.clock);
    EXPECT_EQ(second->mode().clock, mode.clock);
}

TEST_F(DrmVrrOutputTest, FailedCompensationInvalidatesHintKnowledge)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    int writes = 0;
    accept = [&](const auto &commit) {
        return (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) || ++writes == 1;
    };
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    auto mode = drm->mode();
    mode.clock += 5;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true},
                                   {second.get(), mode, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_FALSE(drm->acceptedVrrHint());
    EXPECT_EQ(second->acceptedVrrHint(), std::optional<bool>(false));

    // A second ordinary configuration cannot invent a prior hint while
    // native recovery is pending. It must fail before any atomic request.
    device.commits.clear();
    other.commits.clear();
    accept = {};
    other.commitFilter = {};
    std::string diagnostic;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true},
                                   {second.get(), mode, true}}, false, &status, &diagnostic));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_NE(diagnostic.find("reprobe required"), std::string::npos);
    EXPECT_TRUE(device.commits.empty());
    EXPECT_TRUE(other.commits.empty());
}

TEST_F(DrmOutputTest, ProbedCursorIsThePreviousMastersCursorPlane)
{
    auto config = initialConfig;
    backend::DrmPlane cursor;
    cursor.id = 12;
    cursor.type = DRM_PLANE_TYPE_CURSOR;
    cursor.possibleCrtcs = 1;
    uint32_t property = 40;
    for (const auto &name : Output::requiredPlaneProperties())
        cursor.properties.insert(name, property++, 0);
    cursor.properties.insert("CRTC_ID", 60, 7);
    cursor.properties.insert("FB_ID", 61, 99);
    cursor.properties.insert("CRTC_X", 62, uint64_t(int64_t(-3)));
    cursor.properties.insert("CRTC_Y", 63, 40);
    const auto probe = [&](const backend::DrmPlane &plane) {
        auto probed = config;
        probed.planes.push_back(plane);
        return Output(&device, probed, [] { return true; }, true).probedCursor();
    };
    EXPECT_EQ(probe(cursor), cutefish::base::Point(-3, 40));
    auto off = cursor;
    off.properties.insert("FB_ID", 61, 0);
    EXPECT_EQ(probe(off), std::nullopt);
    auto elsewhere = cursor;
    elsewhere.properties.insert("CRTC_ID", 60, 8);
    EXPECT_EQ(probe(elsewhere), std::nullopt);
}

TEST_F(DrmOutputTest, ConfigurationTestDoesNotChangeModeOrRetireScanout)
{
    ASSERT_TRUE(drm->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    const int previousReleased = released;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, true));
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 1);
}

TEST_F(DrmOutputTest, AModesetInvalidatesTheLastAcceptedCursorPosition)
{
    cutefish::testing::FakeDrmDevice other;
    auto output = secondOutput(false, &other);
    ASSERT_TRUE(output);
    ASSERT_TRUE(output->enable());
    const uint8_t pixel[] = {10, 20, 30, 255};
    render::CursorImage image;
    image.pixels = pixel;
    image.size = {1, 1};
    image.stride = 4;
    image.hotspot = {};
    ASSERT_TRUE(output->setCursorImage(image));
    output->moveCursor({5, 6});
    ASSERT_EQ(other.moveCursorCalls, 1);
    output->moveCursor({5, 6});
    EXPECT_EQ(other.moveCursorCalls, 1);

    auto mode = output->mode();
    mode.clock += 5;
    ASSERT_TRUE(Output::configure({{output.get(), mode, true}}, true)); // No native change.
    output->moveCursor({5, 6});
    EXPECT_EQ(other.moveCursorCalls, 1);
    ASSERT_TRUE(Output::configure({{output.get(), mode, true}}, false));
    output->moveCursor({5, 6});
    EXPECT_EQ(other.moveCursorCalls, 2);
    EXPECT_EQ(other.cursorPosition, base::Point(5, 6));
}

TEST_F(DrmOutputTest, ARefreshOnlyModesetKeepsTheOwnedImageAndRenderTarget)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    const auto old = drm->mode();
    auto mode = old;
    mode.clock += 5;
    const auto framebuffer = propertyValue(device.commits.back().request, 10, 1);
    ASSERT_NE(framebuffer, 0u);
    const int oldAcquired = acquired, oldReleased = released, oldTargets = targetsCreated;
    const int oldPacing = pacing;
    const size_t oldEvents = events.size();

    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, true));
    EXPECT_EQ(propertyValue(device.commits.back().request, 10, 1), framebuffer);
    EXPECT_EQ(drm->mode().clock, old.clock);
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(released, oldReleased);
    EXPECT_EQ(targetsCreated, oldTargets);

    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(propertyValue(device.commits.back().request, 10, 1), framebuffer);
    EXPECT_EQ(drm->mode().clock, mode.clock);
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(released, oldReleased);
    EXPECT_EQ(targetsCreated, oldTargets);
    // A blocking timing change of an existing image is not a new presentation.
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(events.size(), oldEvents);
    // There is still one forced real frame in the new timing epoch.
    ASSERT_TRUE(waitEvents(oldEvents + 1));
    EXPECT_EQ(acquired, oldAcquired + 1);
    nativeFlip(oldEvents);
    EXPECT_EQ(released, oldReleased + 1);
}

TEST_F(DrmVrrOutputTest, RetainedRefreshModesetKeepsConfirmedFixedHint)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    auto mode = drm->mode();
    mode.clock += 5;
    const auto framebuffer = propertyValue(device.commits.back().request, 10, 1);
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    device.commits.clear();
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, true));
    expectFixed(device.commits.back().request);
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    for (const auto &commit : device.commits) {
        expectFixed(commit.request);
        EXPECT_EQ(propertyValue(commit.request, 10, 1), framebuffer);
    }
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(targetsCreated, oldTargets);
}

TEST_F(DrmVrrOutputTest, FailedRetainedCompensationBlocksFurtherConfigurations)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
    auto mode = drm->mode();
    mode.clock += 5;
    const auto framebuffer = propertyValue(device.commits.back().request, 10, 1);
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    device.commits.clear();
    int writes = 0;
    accept = [&](const auto &commit) {
        return (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) || ++writes == 1;
    };
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false, &status));
    ASSERT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    ASSERT_EQ(device.realCommitCount(), 2u);
    for (const auto &commit : device.commits) {
        expectFixed(commit.request);
        EXPECT_EQ(propertyValue(commit.request, 10, 1), framebuffer);
    }
    EXPECT_FALSE(drm->acceptedVrrHint().has_value());
    device.commits.clear();
    other.commits.clear();
    accept = {};
    other.commitFilter = {};
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_TRUE(device.commits.empty());
    EXPECT_TRUE(other.commits.empty());
    ASSERT_TRUE(drm->retireForReprobe(true));
}

TEST_F(DrmOutputTest, RejectedRetainedImageTestRetriesOnceWithFreshAllocation)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const auto oldFramebuffer = propertyValue(device.commits.back().request, 10, 1);
    const int oldAcquired = acquired, oldReleased = released, oldTargets = targetsCreated;
    device.commits.clear();
    accept = [&](const auto &commit) {
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                || propertyValue(commit.request, 10, 1) != oldFramebuffer;
    };
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(device.testCommitCount(), 2u);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_NE(propertyValue(device.commits.back().request, 10, 1), oldFramebuffer);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(released, oldReleased + 1);
}

TEST_F(DrmOutputTest, ActualRefreshModesetFailureDoesNotAllocateOrRetry)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    const auto old = drm->mode();
    auto mode = old;
    mode.clock += 5;
    const auto framebuffer = propertyValue(device.commits.back().request, 10, 1);
    const int oldAcquired = acquired, oldReleased = released, oldTargets = targetsCreated;
    device.commits.clear();
    accept = [&](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_EQ(propertyValue(device.commits.back().request, 10, 1), framebuffer);
    EXPECT_EQ(drm->mode().clock, old.clock);
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(released, oldReleased);
    EXPECT_EQ(targetsCreated, oldTargets);
}

TEST_F(DrmOutputTest, FailedReuseTestAfterSessionLossDoesNotRetry)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldReleased = released, oldTargets = targetsCreated;
    device.commits.clear();
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        active = false;
        return false;
    };
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(released, oldReleased);
    EXPECT_EQ(targetsCreated, oldTargets);
}

TEST_F(DrmOutputTest, CaptureVetoPreventsRetainedImageReuse)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    drm->setModeReuseVeto([] { return true; });
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

class RetainedModePolicyTest : public DrmOutputTest, public ::testing::WithParamInterface<bool>
{
};

TEST_P(RetainedModePolicyTest, ChangedPolicyDuringTestInvalidatesReuse)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    device.commits.clear();
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        if (GetParam())
            drm->setSecureScanout(true);
        else
            drm->setLinearBuffers(true);
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(targetsCreated, oldTargets);
}

INSTANTIATE_TEST_SUITE_P(PolicyChange, RetainedModePolicyTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool> &info) {
                             return info.param ? "SecureScanout" : "LinearBuffers";
                         });

TEST_F(DrmOutputTest, SecureTransitionDuringAcceptedCommitDoesNotRestoreOldAuthority)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldReleased = released;
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            drm->setSecureScanout(true);
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 1u); // No old-authority compensation.
    EXPECT_EQ(acquired, oldAcquired);
    EXPECT_EQ(released, oldReleased);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(released, oldReleased + 1);
}

TEST_F(DrmOutputTest, OtherDeviceTestingCanInvalidateASelectedCaptureFreeRoute)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    bool capture = false;
    drm->setModeReuseVeto([&] { return capture; });
    auto mode = drm->mode();
    mode.clock += 5;
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    device.commits.clear();
    other.commitFilter = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        capture = true;
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(other.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(other.realCommitCount(), 0u);
    drm->setModeReuseVeto({});
}

TEST_F(DrmOutputTest, OtherDevicePreparationMustKeepTheOriginalReuseAuthority)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    bool capture = false;
    drm->setModeReuseVeto([&] { return capture; });
    auto mode = drm->mode();
    mode.clock += 5;
    cutefish::testing::FakeDrmDevice other;
    // A later output's fresh target preparation can run callbacks. Change
    // the first output's capture condition before either reaches TEST_ONLY.
    auto config = initialConfig;
    for (const auto &plane : config.planes)
        other.currentPlanes.try_emplace(plane.id, plane.properties);
    auto second = std::make_unique<Output>(&other, config, [&] { return active; }, true);
    auto target = createTarget({16, 16});
    ASSERT_TRUE(target);
    ASSERT_TRUE(second->init(egl.get(), std::move(target), [&] { return acquireBuffer(); },
                             [&](base::Size size) { capture = true; return createTarget(size); }));
    device.commits.clear();
    other.commits.clear();
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_TRUE(device.commits.empty());
    EXPECT_TRUE(other.commits.empty());
    drm->setModeReuseVeto({});
}

TEST_F(DrmOutputTest, ARealEventBeforeNativeSubmissionCannotConfirmTheRetainedImage)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse(42, -std::chrono::seconds(1)));
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, ModeChangeStartsANewNativeSequenceEpoch)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse(0)); // One zero in the old epoch.
    auto mode = drm->mode();
    mode.clock += 5;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    ASSERT_TRUE(waitEvents(3));
    nativeFlip(2, 0); // First zero in the new epoch is not a repeated zero.
    EXPECT_DOUBLE_EQ(drm->pacingRate(), drm->refreshRate());
    drm->warmUp();
    ASSERT_TRUE(waitEvents(4));
    nativeFlip(3, 0); // Two genuine zeros *in the same epoch* detect unsynced.
    EXPECT_DOUBLE_EQ(drm->pacingRate(), 60);
}

TEST_F(DrmOutputTest, PendingFlipPreventsModeReuse)
{
    ASSERT_TRUE(drm->enable()); // The blocking modeset still has an outstanding event.
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, AllocationPolicyChangePreventsModeReuse)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    drm->setLinearBuffers(true);
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, AScanTypeChangeIsNotARefreshOnlyReuse)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    mode.flags |= DRM_MODE_FLAG_INTERLACE;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, ABlockedOutputCannotReuseTheOldImage)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    drm->setSecureScanout(true);
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    checkPixel = 0;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, SyntheticFlipTimeoutCannotProveTheRetainedImage)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    drm->setFlipTimeout(std::chrono::milliseconds(20));
    drm->warmUp();
    ASSERT_TRUE(waitEvents(3));
    test::runFor(std::chrono::milliseconds(80)); // No actual kernel event for this frame.
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, CompensatedRefreshModesetKeepsOldImageAndBlob)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto old = drm->mode();
    auto mode = old;
    mode.clock += 5;
    const auto framebuffer = propertyValue(device.commits.back().request, 10, 1);
    // Obtain the currently owned mode blob from the initial modeset, not from
    // an ordinary flip (which does not program MODE_ID).
    uint64_t originalBlob = 0;
    for (const auto &commit : device.commits)
        if (const auto candidate = propertyValue(commit.request, 7, 20))
            originalBlob = candidate;
    ASSERT_NE(originalBlob, 0u);
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    device.commits.clear();
    const int oldReleased = released, oldAcquired = acquired, oldTargets = targetsCreated;
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    ASSERT_EQ(device.realCommitCount(), 2u);
    for (const auto &commit : device.commits)
        EXPECT_EQ(propertyValue(commit.request, 10, 1), framebuffer);
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 20), originalBlob);
    EXPECT_EQ(drm->mode().clock, old.clock);
    // Only the second output prepared and released a fresh target on failure.
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(released, oldReleased + 1);
    EXPECT_EQ(targetsCreated, oldTargets + 1);
}

TEST_F(DrmOutputTest, FailedCompensationRetainsReuseBufferUntilNativeRecovery)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const auto framebuffer = propertyValue(device.commits.back().request, 10, 1);
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    device.commits.clear();
    int writes = 0;
    accept = [&](const auto &commit) {
        return (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) || ++writes == 1;
    };
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    const int oldReleased = released, oldAcquired = acquired;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(drm->mode().clock, mode.clock);
    for (const auto &commit : device.commits)
        EXPECT_EQ(propertyValue(commit.request, 10, 1), framebuffer);
    EXPECT_EQ(acquired, oldAcquired + 1);
    EXPECT_EQ(released, oldReleased + 1); // Only the other candidate retired.
    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(released, oldReleased + 2); // Native disable now retired our retained FB.
}

TEST_F(DrmOutputTest, ConfigurationFailurePreservesModeAndOldScanout)
{
    ASSERT_TRUE(drm->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    accept = [](const auto &commit) {
        return commit.flags & DRM_MODE_ATOMIC_TEST_ONLY;
    };
    const int previousReleased = released;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 1);
}

TEST_F(DrmOutputTest, ConfigurationCommitChangesModeAndRetiresOldScanout)
{
    ASSERT_TRUE(drm->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    const int previousReleased = released;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(drm->size(), base::Size(12, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 1);
    ASSERT_TRUE(Output::configure({{drm.get(), mode, false}}, false));
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 2);
}

TEST_F(DrmOutputTest, ReconfigurationAcquiresFromTheRenderedTargetAfterCommitAndRollback)
{
    ASSERT_TRUE(drm->enable());
    flip(0);
    for (bool commit : {true, false}) {
        const base::Size previousSize = drm->size();
        auto mode = drm->mode();
        mode.hdisplay -= 4;
        accept = [commit](const auto &request) {
            return commit || (request.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        };
        EXPECT_EQ(Output::configure({{drm.get(), mode, true}}, false), commit);
        EXPECT_EQ(acquiredSize, base::Size(mode.hdisplay, mode.vdisplay));
        const base::Size appliedSize = commit ? acquiredSize : previousSize;
        EXPECT_EQ(drm->size(), appliedSize);
        accept = {};
        const auto next = events.size();
        const auto previousAcquired = acquired;
        drm->scheduleFrame(Output::Reason::Scene);
        ASSERT_TRUE(waitEvents(next + 1));
        EXPECT_EQ(acquired, previousAcquired + 1);
        EXPECT_EQ(acquiredSize, appliedSize);
        flip(next);
    }
    drm.reset();
    EXPECT_EQ(acquired, released);
}

TEST_F(DrmOutputTest, BlankedScanoutKeepsBlackFrameUntilUnblanked)
{
    ASSERT_TRUE(drm->enable());
    checkPixel = 0;
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, true}}, false));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(drm->isBlanked());
    const auto commits = device.commits.size();
    const auto buffers = acquired;
    drm->scheduleFrame(Output::Reason::Scene);
    test::processPendingEvents();
    EXPECT_EQ(device.commits.size(), commits);
    EXPECT_EQ(acquired, buffers);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_FALSE(drm->isBlanked());
    EXPECT_TRUE(drm->isEnabled());
}

TEST_F(DrmOutputTest, OrdinaryModesetCannotDetachAPlaneOfAnUnaffectedCrtc)
{
    auto peer = secondOutput();
    ASSERT_TRUE(peer);
    auto &plane = device.currentPlanes.at(11);
    plane.insert("CRTC_ID", plane.id("CRTC_ID"), peer->crtcId());
    plane.insert("FB_ID", plane.id("FB_ID"), 901);

    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), false}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_TRUE(device.commits.empty());

    // An inherited attachment may be removed if both CRTCs are in the
    // exact same blocking native transaction.
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true},
                                  {peer.get(), peer->mode(), true}}, false));
    EXPECT_EQ(device.currentPlanes.at(11).value("CRTC_ID"), 0u);
    EXPECT_EQ(device.currentPlanes.at(11).value("FB_ID"), 0u);
}

TEST_F(DrmOutputTest, OrdinaryModesetRechecksPlaneAuthorityAfterTestOnly)
{
    auto peer = secondOutput();
    ASSERT_TRUE(peer);
    accept = [&](const auto &request) {
        if (request.flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            auto &plane = device.currentPlanes.at(11);
            plane.insert("CRTC_ID", plane.id("CRTC_ID"), peer->crtcId());
            plane.insert("FB_ID", plane.id("FB_ID"), 902);
        }
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), false}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    accept = {};
}

TEST_F(DrmOutputTest, JointConfigurationTestsAndCommitsBothRoutesBeforeNotifying)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    const std::vector<Output::Configuration> changes = {{drm.get(), mode, true},
                                                        {second.get(), mode, true}};
    int notifications = 0;
    const auto discarded = drm->frameDiscarded.connect([&](uint64_t) {
        ++notifications;
        EXPECT_EQ(drm->size(), base::Size(12, 16));
        EXPECT_EQ(second->size(), base::Size(12, 16));
        backend::DrmCommitStatus status;
        EXPECT_FALSE(Output::configure(changes, false, &status));
        EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    });
    device.commits.clear();
    ASSERT_TRUE(Output::configure(changes, false));
    EXPECT_EQ(notifications, 1);
    ASSERT_EQ(device.commits.size(), 2u);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 1u);
    const auto &tested = device.commits.front().request.properties;
    const auto &committed = device.commits.back().request.properties;
    ASSERT_EQ(tested.size(), committed.size());
    std::set<uint32_t> objects;
    for (size_t i = 0; i < tested.size(); ++i) {
        objects.insert(tested[i].objectId);
        EXPECT_EQ(tested[i].objectId, committed[i].objectId);
        EXPECT_EQ(tested[i].propertyId, committed[i].propertyId);
        EXPECT_EQ(tested[i].value, committed[i].value);
    }
    for (uint32_t object : {3u, 4u, 7u, 8u, 10u, 12u})
        EXPECT_TRUE(objects.contains(object));
}

TEST_F(DrmOutputTest, AWaitingDriversCursorFollowsThePointerAfterEachFlip)
{
    device.maxCursor = {64, 64};
    device.cursorWaits = true;
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(second->enable());
    ASSERT_TRUE(waitEvents(1));
    const std::vector<uint8_t> pixels(24 * 24 * 4, 0xFF);
    ASSERT_TRUE(second->setCursorImage({pixels.data(), {24, 24}, 24 * 4, {0, 0}}));
    const int moves = device.moveCursorCalls;

    second->moveCursor({30, 30});
    second->moveCursor({40, 40});
    EXPECT_EQ(device.moveCursorCalls, moves);

    flip(events.size() - 1);
    EXPECT_EQ(device.moveCursorCalls, moves + 1);
    EXPECT_EQ(device.cursorPosition, base::Point(40, 40));
}

TEST_F(DrmOutputTest, JointTestFailureDoesNotCommitOrRetireEitherRoute)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    device.commits.clear();
    const int previousReleased = released;
    accept = [](const auto &commit) {
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::TestFailed);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(second->isEnabled());
    EXPECT_EQ(released, previousReleased + 2);
}

TEST_F(DrmOutputTest, JointRealCommitFailurePreservesBothRoutesAndCanRetry)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    accept = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    backend::DrmCommitStatus status;
    const auto changes = std::vector<Output::Configuration> {{drm.get(), mode, true},
                                                             {second.get(), mode, true}};
    EXPECT_FALSE(Output::configure(changes, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    accept = {};
    ASSERT_TRUE(Output::configure(changes, false, &status));
    EXPECT_EQ(drm->size(), base::Size(12, 16));
    EXPECT_EQ(second->size(), base::Size(12, 16));
}

TEST_F(DrmOutputTest, LaterTargetAllocationFailureReleasesPreparedResourcesWithoutIoctl)
{
    auto second = secondOutput(true);
    ASSERT_TRUE(second);
    const int previousReleased = released;
    device.commits.clear();
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::PreparationFailed);
    EXPECT_TRUE(device.commits.empty());
    EXPECT_EQ(released, previousReleased + 1);
}

TEST_F(DrmOutputTest, SessionLossDuringJointTestPreventsRealCommit)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            active = false;
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(second->isEnabled());
    active = true;
}

TEST_F(DrmOutputTest, MultiDeviceSuccessTestsEveryDeviceBeforeAnyWriteOrNotification)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    std::vector<std::string> journal;
    const int before = released;
    auto record = [&](const auto &commit, const std::string &name) {
        journal.push_back((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY ? "test-" : "commit-") + name);
        EXPECT_EQ(released, before);
        EXPECT_EQ(drm->size(), base::Size(16, 16));
        EXPECT_EQ(second->size(), base::Size(16, 16));
        return true;
    };
    accept = [&](const auto &commit) {
        return record(commit, "first");
    };
    other.commitFilter = [&](const auto &commit) {
        return record(commit, "second");
    };
    const auto discarded = drm->frameDiscarded.connect([&](uint64_t) {
        EXPECT_EQ(drm->size(), base::Size(12, 16));
        EXPECT_EQ(second->size(), base::Size(12, 16));
    });
    auto mode = drm->mode();
    mode.hdisplay = 12;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false));
    EXPECT_EQ(journal, std::vector<std::string>(
                               {"test-first", "test-second", "commit-first", "commit-second"}));
    EXPECT_EQ(released, before + 2);
    accept = {};
    other.commitFilter = {};
}

TEST_F(DrmOutputTest, LaterDeviceTestFailurePreventsEveryNativeCommit)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    other.commitFilter = [](const auto &) {
        return false;
    };
    backend::DrmCommitStatus status;
    backend::DrmDeviceApi *failed = nullptr;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false, &status,
            nullptr, &failed));
    EXPECT_EQ(status, backend::DrmCommitStatus::TestFailed);
    EXPECT_EQ(failed, &other);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(other.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(other.realCommitCount(), 0u);
    EXPECT_FALSE(drm->isEnabled());
}

TEST_F(DrmOutputTest, LaterDeviceCommitFailureRestoresEarlierNativeDevice)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    device.commits.clear();
    other.commits.clear();
    auto mode = drm->mode();
    mode.hdisplay = 12;
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    backend::DrmCommitStatus status;
    std::string diagnostic;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status, &diagnostic));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(other.realCommitCount(), 1u);
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    EXPECT_NE(diagnostic.find("restored"), std::string::npos);
}

TEST_F(DrmOutputTest, BlockingCompensationInstallsRestoredPendingOwnerWithoutOldReceipt)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    update();
    ASSERT_TRUE(drm->enable());
    drm->setFlipTimeout(std::chrono::seconds(10));
    nativeFlip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_EQ(storage->references, 1); // accepted pending direct image
    ASSERT_TRUE(second->enable());
    ASSERT_EQ(acquired - released, 2); // earlier primary and second device
    const auto oldPacing = pacing;

    device.commits.clear();
    other.commits.clear();
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_EQ(device.realCommitCount(), 2u); // actual restoration
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(acquired - released, 1); // old primary released by blocking proof

    // That original cookie is obsolete after the compensating modeset;
    // receiving it cannot complete or recover the restored image.
    nativeFlip(1, 43);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_GE(storage->references, 1);
    EXPECT_FALSE(std::ranges::any_of(device.commits, [&](const auto &commit) {
        bool found = false;
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                && propertyValue(commit.request, drm->crtcId(), 21, &found) == 0 && found;
    }));
    other.commitFilter = {};
}

TEST_F(DrmOutputTest, CompensationCannotRestoreAnUnsecureImageDuringLock)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    update();
    ASSERT_TRUE(drm->enable());
    nativeFlip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    nativeFlip(1, 43);
    ASSERT_EQ(storage->references, 1);
    ASSERT_TRUE(second->enable());

    drm->setSecureScanout(true); // the old live client has not yet been replaced
    device.commits.clear();
    other.commits.clear();
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.realCommitCount(), 1u); // no replay of the old client
    EXPECT_EQ(storage->references, 0); // replaced by accepted blocking primary
    other.commitFilter = {};
}

TEST_F(DrmOutputTest, FailedCompensationRetainsActuallyCommittedCandidate)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    device.commits.clear();
    other.commits.clear();
    int writes = 0;
    accept = [&](const auto &commit) {
        return (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) || ++writes == 1;
    };
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    backend::DrmCommitStatus status;
    const int before = released;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(drm->size(), base::Size(12, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    EXPECT_EQ(released, before + 2);
    accept = {};
    EXPECT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(released, before + 3);
}

TEST_F(DrmOutputTest, InvalidationInsideFinalDeviceCommitCannotPublishSuccess)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    other.commitFilter = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            active = false;
        return true;
    };
    const int beforeReleased = released;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    // Both candidates were accepted by the devices before the seat was lost.
    // The transaction cannot claim success or issue compensating ioctls with
    // revoked authority. Retain both actual native owners until verified Off.
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_EQ(other.realCommitCount(), 1u);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(second->isEnabled());
    EXPECT_TRUE(drm->hasUnconfirmedNativeScanout());
    EXPECT_TRUE(second->hasUnconfirmedNativeScanout());
    EXPECT_EQ(released, beforeReleased);
    drm->disable();
    second->disable();
    EXPECT_EQ(device.realCommitCount(), 1u);
    EXPECT_EQ(other.realCommitCount(), 1u);
    EXPECT_TRUE(drm->hasUnconfirmedNativeScanout());
    EXPECT_TRUE(second->hasUnconfirmedNativeScanout());
    EXPECT_EQ(released, beforeReleased);

    // Restore the seat and explicitly detach each route. Only these real Off
    // transactions can release the accepted framebuffer owners.
    other.commitFilter = {};
    active = true;
    drm->disable();
    second->disable();
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(other.realCommitCount(), 2u);
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21), 0u);
    EXPECT_EQ(propertyValue(other.commits.back().request, 7, 21), 0u);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(second->isEnabled());
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    EXPECT_FALSE(second->hasUnconfirmedNativeScanout());
    EXPECT_EQ(released, beforeReleased + 2);
}

TEST_F(DrmOutputTest, FallbackTestsCombinedBandwidthAndCommitsTheSelectedNativeModes)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    auto high = drm->mode();
    auto low = high;
    low.hdisplay = 12;
    low.clock = 20;
    accept = [](const auto &commit) {
        uint64_t width = 0;
        for (const auto &property : commit.request.properties)
            if ((property.objectId == 10 || property.objectId == 12) && property.propertyId == 9)
                width += property.value;
        return width <= 28;
    };
    ASSERT_TRUE(Output::configure({{drm.get(), high, true}}, true));
    ASSERT_TRUE(Output::configure({{second.get(), high, true}}, true));
    device.commits.clear();
    const std::vector<backend::DrmFallbackHead> heads = {
            {3, "eDP-1", "internal", true, {{"high", 16, 16, 60000, 30, true}}},
            {4,
             "DP-1-1",
             "DP-1",
             false,
             {{"high", 16, 16, 60000, 30, true}, {"low", 12, 16, 60000, 20, false}}}};
    std::vector<Output::Configuration> selected;
    const auto plan = backend::DrmModeFallbackPlanner::choose(
            heads,
            [&](const auto &modes) {
                selected = {{drm.get(), high, true},
                            {second.get(), modes[1].key == "high" ? high : low, true}};
                backend::DrmCommitStatus status;
                const bool accepted = Output::configure(selected, true, &status);
                EXPECT_EQ(drm->size(), base::Size(16, 16));
                EXPECT_EQ(second->size(), base::Size(16, 16));
                EXPECT_EQ(device.realCommitCount(), 0u);
                return backend::DrmFallbackTestResult {
                        accepted,
                        {"DP-1"},
                        backend::drmCommitMessage(status),
                        status == backend::DrmCommitStatus::TestFailed};
            },
            8);
    ASSERT_TRUE(plan);
    EXPECT_EQ(plan->attempts, 2);
    EXPECT_EQ(plan->downgradedConnectors, std::vector<std::string>({"DP-1-1"}));
    ASSERT_TRUE(Output::configure(selected, false));
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(12, 16));
    EXPECT_EQ(device.testCommitCount(), 3u);
    EXPECT_EQ(device.realCommitCount(), 1u);
}

TEST_F(DrmOutputTest, DuplicateRoutesAreRejectedBeforeAllocation)
{
    const int previousAcquired = acquired;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true}, {drm.get(), drm->mode(), true}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    EXPECT_EQ(acquired, previousAcquired);
    EXPECT_TRUE(device.commits.empty());
}

TEST_F(DrmOutputTest, InitialModesetHasMeasuredWireCompletionAndSchedulesAgain)
{
    auto *binding = bindOutput();
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(clockId, uint32_t(CLOCK_MONOTONIC));
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 1u);
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_PAGE_FLIP_EVENT);
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(a.events.empty());
    EXPECT_EQ(released, 0);
    flip(0);
    EXPECT_EQ(a.events, std::vector<char>({'o', 'p'}));
    EXPECT_EQ(a.outputs, std::vector<wl_output *> {binding});
    EXPECT_EQ(a.secondsHi, 0u);
    EXPECT_EQ(a.secondsLo, 123u);
    EXPECT_EQ(a.ns, 456789000u);
    EXPECT_EQ(a.seqLo, 42u);
    EXPECT_EQ(a.refresh, 13333333u);
    EXPECT_EQ(a.flags, 7u);
    EXPECT_EQ(pacing, 1);
    EXPECT_EQ(released, 0);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_TRUE(b.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char>({'o', 'p'}));
    EXPECT_EQ(released, 1);
    flip(0);
    flip(1);
    EXPECT_EQ(pacing, 2);
    EXPECT_EQ(b.events.size(), 2u);
}

std::string statField(const Output &output, const std::string &label)
{
    const std::vector<std::string> fields = base::strings::split(output.statsLine(), ' ');
    const auto field = std::find(fields.begin(), fields.end(), label);
    if (field != fields.end() && field + 1 != fields.end())
        return *(field + 1);
    ADD_FAILURE() << "Missing statistics field " << label;
    return {};
}

uint64_t statCounter(const Output &output, const std::string &label)
{
    const auto value = base::strings::toNumber<uint64_t>(statField(output, label));
    if (!value)
        ADD_FAILURE() << "Invalid counter " << label;
    return value.value_or(0);
}

double slowestDrawMs(const Output &output)
{
    return base::strings::toDouble(statField(output, "slowest-draw-ms")).value_or(-1);
}

TEST_F(DrmOutputTest, EachLandedFrameTellsTheSchedulerWhenItWasDrawn)
{
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(slowestDrawMs(*drm), 0);
    EXPECT_EQ(statCounter(*drm, "draw-completion-samples"), 0u);
    EXPECT_EQ(statField(*drm, "draw-completion-p50-ms"), "unavailable");
    EXPECT_EQ(statField(*drm, "draw-completion-p95-ms"), "unavailable");
    for (unsigned frame = 1; frame <= 3; ++frame) {
        update();
        drm->scheduleFrame();
        ASSERT_TRUE(waitEvents(frame + 1));
        // Flips land at once here, so this waits for the GPU as a real flip would.
        glFinish();
        flip(frame, 42 + frame);
    }
    if (!egl->marksDrawn() && !gbmDevice)
        GTEST_SKIP() << "Neither timestamp queries nor native fences";
    EXPECT_GT(slowestDrawMs(*drm), 0);
    EXPECT_GT(statCounter(*drm, "draw-completion-samples"), 0u);
    const auto p50 = base::strings::toDouble(statField(*drm, "draw-completion-p50-ms"));
    const auto p95 = base::strings::toDouble(statField(*drm, "draw-completion-p95-ms"));
    ASSERT_TRUE(p50 && p95);
    EXPECT_LE(*p50, *p95);
    EXPECT_LE(*p95, slowestDrawMs(*drm));
}

TEST_F(DrmOutputTest, WithoutColourPropertiesTheTintIsBlendedOverEachFrame)
{
    auto config = initialConfig;
    config.crtcProperties = {};
    config.crtcProperties.insert("MODE_ID", 20, 0);
    config.crtcProperties.insert("ACTIVE", 21, 0);
    config.crtcProperties.insert("OUT_FENCE_PTR", 23, 0);
    drm.reset();
    drm = std::make_unique<Output>(
            &device, config,
            [&] {
                return active;
            },
            true);
    ASSERT_TRUE(drm->init(
            egl.get(), createTarget({16, 16}),
            [&] {
                return acquireBuffer();
            },
            [&](base::Size size) {
                return createTarget(size);
            }));
    drm->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.8f, 0.8f, 0.8f, 1});
    });
    recordPixel = true;
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_FALSE(drm->supportsColorTransform());
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 204, 204}));

    drm->setColorTransform({1.0f, 0.5f, 0.25f});
    EXPECT_TRUE(drm->blendsColorTransform());
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 102, 51}));
    EXPECT_FALSE(propertyValue(device.commits.back().request, 7, 24));
    flip(1);

    drm->setColorTransform({});
    EXPECT_FALSE(drm->blendsColorTransform());
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 204, 204}));
    flip(2);
}

// virtio-gpu has no vblank: every flip carries sequence 0.
TEST_F(DrmOutputTest, AnOutputWithoutVblankIsPacedAtSixtyHertz)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0, 0);
    EXPECT_EQ(a.refresh, 13333333u);
    EXPECT_NEAR(drm->pacingRate(), drm->refreshRate(), 0.01);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);
    EXPECT_EQ(b.refresh, 16666667u);
    EXPECT_EQ(drm->pacingRate(), 60.0);
    EXPECT_NEAR(drm->refreshRate(), 75.0, 0.01);
}

// nvidia-drm counts no vblanks but stamps each flip with the time the display took it.
TEST_F(DrmOutputTest, AnOutputWithoutVblankKeepsItsModeRateWhenFlipTimesMarkTheRefresh)
{
    device.flipTimesMark = true;
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0, 0);
    EXPECT_EQ(a.refresh, 13333333u);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);
    EXPECT_EQ(b.refresh, 13333333u);
    EXPECT_NEAR(drm->pacingRate(), 75.0, 0.01);
    EXPECT_NEAR(drm->refreshRate(), 75.0, 0.01);
}

TEST_F(DrmOutputTest, NoFrameIsDrawnBehindALateFlip)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    auto &c = update();
    drm->scheduleFrame();
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(prepared, 2);
    EXPECT_TRUE(c.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
    EXPECT_EQ(b.seqLo, 43u);
    EXPECT_EQ(released, 1);
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, 3);
    EXPECT_TRUE(c.events.empty());
    flip(2, 44);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
    EXPECT_EQ(c.seqLo, 44u);
    EXPECT_EQ(released, 2);
    EXPECT_EQ(pacing, 3);
}

TEST_F(DrmOutputTest, FrameCallbacksCompleteWhenTheFrameIsDrawnNotWhenItLands)
{
    const auto requestFrame = [&](int &done) {
        compositor.surfaces().front()->requestFrameCallback(
                [&done](std::optional<uint32_t> time) {
                    if (time)
                        ++done;
                });
    };
    ASSERT_TRUE(drm->enable());
    flip(0);
    int first = 0;
    requestFrame(first);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(first, 1);
    int second = 0;
    requestFrame(second);
    update();
    drm->scheduleFrame();
    flip(1, 43);
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, 3);
    EXPECT_EQ(second, 1);
    flip(2, 44);
    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 1);
}

TEST_F(DrmOutputTest, ALostFlipEventRecoversThroughVerifiedOffBeforeAnotherImage)
{
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    const auto initial = statCounter(*drm, "unique-completions");
    const auto initialTimeouts = statCounter(*drm, "flip-timeouts");
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    auto &c = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_TRUE(c.events.empty());
    // The next native image is a fresh blocking modeset, preceded by
    // a verified blocking Off. The timeout itself never asserts a frame.
    EXPECT_EQ(pacing, 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), initial);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), initialTimeouts + 1);
    ASSERT_TRUE(std::any_of(device.commits.begin(), device.commits.end(), [](const auto &commit) {
        bool found = false;
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                && (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
                && !commit.userData
                && propertyValue(commit.request, 7, 21, &found) == 0 && found;
    }));
    flip(1, 43); // old arriving cookie cannot affect the replacement
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_EQ(pacing, 1);
    flip(2, 44);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
    EXPECT_EQ(c.seqLo, 44u);
    EXPECT_EQ(pacing, 2);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), initial + 1);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), initialTimeouts + 1);
}

TEST_F(DrmOutputTest, UnusableEglTargetDuringCaptureRetiresOnceThroughNativeRecovery)
{
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) { scheduled->push_back(std::move(valid)); });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    const auto writes = device.realCommitCount();
    const auto formerReleased = released;
    bool off = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            off = true;
            EXPECT_EQ(released, formerReleased); // No guessed release before Off.
        }
        return true;
    };
    render::EglRenderTargetTestAccess::poison(*initialTarget);
    EXPECT_FALSE(drm->renderOffscreen({output.name, base::Rect(drm->size()), drm->size(), 1, 0, 0},
                                     [](auto &) { FAIL() << "Unusable target was painted"; }));
    EXPECT_EQ(device.realCommitCount(), writes); // No recovery nested in capture.
    ASSERT_TRUE(test::runUntil([&] { return !scheduled->empty(); }));
    accept = {};
    EXPECT_TRUE(off);
    EXPECT_EQ(released, formerReleased + 1);
    EXPECT_EQ(device.realCommitCount(), writes + 1); // Only actual native Off.
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    ASSERT_EQ(scheduled->size(), 1u);
    EXPECT_TRUE(scheduled->front()());
    drm->warmUp();
    test::runFor(std::chrono::milliseconds(80));
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_EQ(scheduled->size(), 1u);
    drm->disable();
    EXPECT_FALSE(scheduled->front()()); // Explicit Off supersedes the handoff.
}

TEST_F(DrmOutputTest, UnusableEglTargetCannotReleaseOldNativeLeaseOnRejectedOff)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    const auto formerReleased = released;
    bool offAttempt = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            offAttempt = true;
            return false;
        }
        return true;
    };
    render::EglRenderTargetTestAccess::poison(*initialTarget);
    drm->warmUp();
    ASSERT_TRUE(test::runUntil([&] { return offAttempt; }));
    EXPECT_EQ(released, formerReleased);
    EXPECT_TRUE(drm->hasUnconfirmedNativeScanout());
    accept = {};
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(released, formerReleased + 1);
}

class FreshModesetFailureTest : public DrmOutputTest, public ::testing::WithParamInterface<bool>
{
};

TEST_P(FreshModesetFailureTest, FailedEnableLeavesVerifiedDarkRouteAndHandsOffOnce)
{
    const bool blobFailure = GetParam();
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) {
        scheduled->push_back(std::move(valid));
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    const auto beforePacing = pacing;
    auto &pending = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    const auto beforeEpoch = drm->nativeEpoch();
    int rejected = 0;
    if (blobFailure) {
        // Off needs no new blob: the fresh enable fails before posting an image.
        device.blobFails = true;
    } else {
        accept = [&](const auto &commit) {
            bool found = false;
            if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                && (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
                && propertyValue(commit.request, 7, 21, &found) == 1 && found) {
                ++rejected;
                return false;
            }
            return true;
        };
    }
    ASSERT_TRUE(test::runUntil([&] { return !scheduled->empty(); }));
    accept = {};
    if (!blobFailure) {
        EXPECT_GT(rejected, 0);
        EXPECT_EQ(events.size(), 2u); // Every fresh On was rejected.
        EXPECT_EQ(drm->nativeEpoch(), beforeEpoch + 1); // Only verified Off.
        EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    }
    ASSERT_EQ(scheduled->size(), 1u);
    EXPECT_TRUE(scheduled->front()());
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(pending.events, std::vector<char>{'d'});
    if (blobFailure)
        flip(1, 43); // Lost cookie after verified Off is not a receipt.
    EXPECT_EQ(pacing, beforePacing);

    if (blobFailure) {
        const auto writes = device.realCommitCount();
        drm->scheduleFrame();
        test::runFor(std::chrono::milliseconds(60));
        EXPECT_EQ(device.realCommitCount(), writes);
        EXPECT_EQ(scheduled->size(), 1u);
        active = false;
        EXPECT_FALSE(scheduled->front()());
        active = true;
        drm->disable(); // Supersede the posted request even when already dark.
        EXPECT_FALSE(scheduled->front()());
        device.blobFails = false;
    }
}

INSTANTIATE_TEST_SUITE_P(FailedEnable, FreshModesetFailureTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool> &info) {
                             return info.param ? "CreateBlob" : "NativeCommit";
                         });

TEST_F(DrmOutputTest, ExplicitDisableDuringOrdinaryRecoverySettlesWithoutResume)
{
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) {
        scheduled->push_back(std::move(valid));
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    const auto beforeEpoch = drm->nativeEpoch();
    bool disabled = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!disabled && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            disabled = true;
            drm->disable(); // Defer while native Off's owner is still uninstalled.
        }
        return true;
    };
    // The NativeBusyGuard must settle that nested request when it unwinds.
    ASSERT_TRUE(test::runUntil([&] { return drm->nativeEpoch() >= beforeEpoch + 2; }));
    accept = {};
    EXPECT_TRUE(disabled);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), 2u);
    EXPECT_TRUE(scheduled->empty());
}

TEST_F(DrmOutputTest, LockChangeDuringVerifiedOffDefersFreshModesetToCurrentLayout)
{
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    auto scheduled = std::make_shared<std::vector<std::function<bool()>>>();
    drm->setRecoveryReprobeSchedule([scheduled](auto valid) {
        scheduled->push_back(std::move(valid));
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    bool locked = false;
    accept = [&](const auto &commit) {
        bool found = false;
        if (!locked && (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
            && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            && propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            locked = true;
            drm->setSecureScanout(true);
        }
        return true;
    };
    ASSERT_TRUE(test::runUntil([&] { return !scheduled->empty(); }));
    accept = {};
    ASSERT_TRUE(locked);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure()); // Verified Off, not a fresh frame.
    EXPECT_EQ(events.size(), 2u);
    ASSERT_EQ(scheduled->size(), 1u);
    EXPECT_TRUE(scheduled->front()()); // Re-evaluate policy, never replay an old On request.
    drm->invalidateNativeAuthority();
    EXPECT_FALSE(scheduled->front()());
}

TEST_F(DrmOutputTest, LostOrdinaryFlipWithRejectedOffKeepsClientAndPendingOwners)
{
    drm->setFlipTimeout(std::chrono::milliseconds(40));
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(storage->references, 1);

    // Submit a replacement and lose its event. Refuse blocking Off so
    // neither the old client buffer nor the new GBM owner can retire.
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    const int releasedBefore = released;
    const auto writes = events.size();
    accept = [&](const auto &commit) {
        bool found = false;
        return !((commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
                 && propertyValue(commit.request, 7, 21, &found) == 0 && found);
    };
    ASSERT_TRUE(test::runUntil([&] { return !drm->isEnabled(); }));
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(released, releasedBefore);
    EXPECT_TRUE(drm->hasUnconfirmedNativeScanout());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(events.size(), writes);

    flip(2, 44); // a late retired cookie cannot prove the new route
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(released, releasedBefore);
    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    accept = {};
    drm->disable(); // explicit retry now proves actual darkness
    EXPECT_EQ(storage->references, 0);
    EXPECT_GT(released, releasedBefore);
    EXPECT_FALSE(drm->hasUnconfirmedNativeScanout());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, ReentrantTestCannotReleaseOrSubmitAnObsoleteClientAttachment)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    const auto image = storage;
    bool invalidated = false;
    accept = [&](const auto &commit) {
        if ((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && !invalidated) {
            invalidated = true;
            EXPECT_EQ(image->references, 1);
            // This does not necessarily change a scene geometry/damage
            // revision. The exact buffer identity is the witness.
            compositor.surfaces().front()->node()->setScanoutBuffer(nullptr);
            EXPECT_EQ(image->references, 1); // TEST_ONLY still owns the lease.
        }
        return true;
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2)); // a fresh prepared GPU image, not old direct
    EXPECT_TRUE(invalidated);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_EQ(image->references, 0);
    EXPECT_EQ(image->releases, 1);
    flip(1, 43);
    accept = {};
}

TEST_F(DrmOutputTest, ClientLeaseIsHeldBeforeTheIoctlAndSubmissionObserver)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    bool submittedDirect = false, notified = false;
    accept = [&](const auto &commit) {
        if (commit.userData && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
            submittedDirect = true;
            EXPECT_EQ(storage->references, 1);
        }
        return true;
    };
    const auto original = drm->presentationSubmitted;
    drm->presentationSubmitted = [&](const auto &submission) {
        notified = true;
        EXPECT_TRUE(submittedDirect);
        EXPECT_EQ(storage->references, 1);
        original(submission);
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_TRUE(submittedDirect);
    EXPECT_TRUE(notified);
    EXPECT_EQ(storage->references, 1);
    flip(1, 43);
    EXPECT_EQ(storage->references, 1);
    drm->presentationSubmitted = original;
    accept = {};
}

TEST_F(DrmOutputTest, AFrameWithNothingToDrawBeginsButIsNeitherDrawnNorFlipped)
{
    std::vector<double> begun;
    bool needed = false;
    drm->setBeginFrameCallback([&](double frameTime) {
        begun.push_back(frameTime);
        return needed ? render::FrameDemand::Draw : render::FrameDemand::None;
    });
    const auto settle = [] {
        test::runFor(std::chrono::milliseconds(60));
    };
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    const int drawn = prepared;
    const size_t began = begun.size();
    const auto beforeSkips = statCounter(*drm, "skipped");
    const auto beforeCallbackSkips = statCounter(*drm, "callbacks-only-skips");
    drm->scheduleFrame();
    settle();
    EXPECT_EQ(begun.size(), began + 1);
    EXPECT_EQ(prepared, drawn);
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(statCounter(*drm, "skipped"), beforeSkips + 1);
    EXPECT_EQ(statCounter(*drm, "callbacks-only-skips"), beforeCallbackSkips);
    needed = true;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_GT(begun.back(), begun.front());
    flip(2);
    needed = false;
    drm->setSecureScanout(true);
    ASSERT_TRUE(waitEvents(4));
}

TEST_F(DrmOutputTest, AFrameOwedOnlyForFrameCallbacksIsNeitherDrawnNorFlipped)
{
    int begun = 0, answered = 0;
    render::FrameDemand demand = render::FrameDemand::CallbacksOnly;
    drm->setBeginFrameCallback([&](double) {
        ++begun;
        return demand;
    });
    auto connection = drm->frameCallbacksDue.connect([&] {
        ++answered;
    });
    const auto settle = [] {
        test::runFor(std::chrono::milliseconds(60));
    };
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    const int drawn = prepared;
    const int begunBefore = begun;
    const int answeredBefore = answered;
    const auto beforeSkips = statCounter(*drm, "skipped");
    const auto beforeCallbackSkips = statCounter(*drm, "callbacks-only-skips");
    const auto beforeEvents = statCounter(*drm, "unique-completions");
    drm->scheduleFrame();
    settle();
    // The clients waiting on a frame are answered; nothing is prepared, and no
    // flip is asked of the display.
    EXPECT_EQ(begun, begunBefore + 1);
    EXPECT_EQ(answered, answeredBefore + 1);
    EXPECT_EQ(prepared, drawn);
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(statCounter(*drm, "skipped"), beforeSkips + 1);
    EXPECT_EQ(statCounter(*drm, "callbacks-only-skips"), beforeCallbackSkips + 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), beforeEvents);
    demand = render::FrameDemand::Draw;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, drawn + 1);
    flip(2);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), beforeEvents + 1);
    EXPECT_EQ(statCounter(*drm, "callbacks-only-skips"), beforeCallbackSkips + 1);
    connection.reset();
}

TEST_F(DrmOutputTest, RejectedImageRetriesEvenWhenOnlyItsFrameCallbackRemains)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    auto *model = compositor.surfaces().front();
    const auto image = colorBuffer(117);
    ASSERT_TRUE(image);
    const auto done = std::make_shared<unsigned>(0);
    model->attach(image, {});
    model->damage(base::Rect(drm->size()));
    model->requestFrameCallback([done](std::optional<uint32_t> time) {
        if (time)
            ++*done;
    });
    int rejected = 0;
    accept = [&](const auto &commit) {
        if (commit.userData && !rejected) {
            ++rejected;
            return false;
        }
        return true;
    };
    unsigned callbacksOnly = 0;
    auto only = drm->frameCallbacksDue.connect([&] { ++callbacksOnly; });
    const int before = prepared;
    checkPixel = 117;
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return rejected == 1; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(prepared, before + 1);
    EXPECT_EQ(*done, 0u);
    // The failed composited render really consumed damage and restored the
    // callback. This was the condition in which the retry became idle.
    EXPECT_EQ(sceneDemand(), render::FrameDemand::CallbacksOnly);
    ASSERT_TRUE(waitEvents(3)); // no second commit, callback or damage request
    EXPECT_EQ(observed->back(), render::FrameDemand::CallbacksOnly);
    EXPECT_EQ(prepared, before + 2);
    EXPECT_EQ(callbacksOnly, 0u);
    EXPECT_EQ(*done, 1u);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {117, 117, 117}));
    flip(2, 0);
    EXPECT_EQ(sceneDemand(), render::FrameDemand::None);
    checkPixel.reset();
    accept = {};
}

TEST_F(DrmOutputTest, RejectedQueuedImageRetriesEvenAfterItsDemandAndDamageWereConsumed)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    auto *model = compositor.surfaces().front();
    auto first = colorBuffer(62), next = colorBuffer(173);
    ASSERT_TRUE(first);
    ASSERT_TRUE(next);
    model->attach(first, {});
    model->damage(base::Rect(drm->size()));
    checkPixel = 62;
    model->commit();
    ASSERT_TRUE(waitEvents(3)); // older actual nonblocking image remains pending

    model->attach(next, {});
    model->damage(base::Rect(drm->size()));
    checkPixel = 173;
    const int before = prepared;
    const auto beforeCommits = statCounter(*drm, "KMS-commits");
    const auto beforePaints = statCounter(*drm, "gpu-render-passes");
    const auto beforeSwaps = statCounter(*drm, "gpu-swaps");
    const auto beforeImages = statCounter(*drm, "accepted-composited-frames");
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 3u); // drawn into a queued userspace snapshot
    EXPECT_EQ(statCounter(*drm, "gpu-render-passes"), beforePaints + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), beforeSwaps + 1);
    EXPECT_EQ(statCounter(*drm, "KMS-commits"), beforeCommits);
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), beforeImages);
    ASSERT_EQ(prepared, before + 1);
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    int rejected = 0;
    accept = [&](const auto &commit) {
        if (commit.userData && !rejected) {
            ++rejected;
            return false;
        }
        return true;
    };
    unsigned callbacksOnly = 0;
    auto only = drm->frameCallbacksDue.connect([&] { ++callbacksOnly; });
    flip(2, 0); // attempts the queued image's real ioctl and rejects it
    ASSERT_EQ(rejected, 1);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), beforeImages);
    EXPECT_EQ(statCounter(*drm, "KMS-commits"), beforeCommits);
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    ASSERT_TRUE(waitEvents(4)); // no new request from the client or scene
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), beforeImages + 1);
    EXPECT_EQ(statCounter(*drm, "KMS-commits"), beforeCommits + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), beforeSwaps + 2);
    EXPECT_EQ(observed->back(), render::FrameDemand::None);
    EXPECT_EQ(prepared, before + 2);
    EXPECT_EQ(callbacksOnly, 0u);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {173, 173, 173}));
    flip(3, 0);
    EXPECT_EQ(sceneDemand(), render::FrameDemand::None);
    checkPixel.reset();
    accept = {};
}

TEST_F(DrmOutputTest, QueuedImageRetiringInsideRejectedLayoutTestStillReachesTheScreen)
{
    const auto demands = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(demands));
    auto *model = compositor.surfaces().front();
    auto previous = colorBuffer(61), latest = colorBuffer(179);
    ASSERT_TRUE(previous);
    ASSERT_TRUE(latest);
    model->attach(previous, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(waitEvents(3)); // the pending image
    const auto beforeQueue = prepared;
    checkPixel = 179;
    model->attach(latest, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > beforeQueue; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 3u); // latest is painted but not submitted
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    const auto beforeTest = prepared;
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {179, 179, 179}));
    // Preparing a proposed mode legitimately acquires a black target. It is
    // not a submitted application image and must not be compared to one.
    checkPixel.reset();
    bool nested = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            return true;
        if (!std::exchange(nested, true)) {
            flip(2, 0); // older real ioctl retires while configure() owns this output
            EXPECT_EQ(events.size(), 3u); // no nested KMS submission
            EXPECT_EQ(prepared, beforeTest);
        }
        return false; // same live native epoch remains authoritative
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, true));
    ASSERT_TRUE(nested);
    ASSERT_EQ(drm->size(), base::Size(16, 16));
    accept = {};
    checkPixel = 179;
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    ASSERT_TRUE(waitEvents(4)); // no further damage, frame callback or client request
    EXPECT_EQ(prepared, beforeTest);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {179, 179, 179}));
    flip(3, 0);
    checkPixel.reset();
}

TEST_F(ExperimentalVrrOutputTest, PrivateTelemetryClassifiesActualImagesBeforeObserversAndInvalidAsUnclassified)
{
    configureExperiment();
    ASSERT_TRUE(drm->enable());
    actual(0);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), 1u); // initial modeset
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), 0u);
    int observed = 0;
    const auto observer = drm->framePresented.connect([&](uint32_t, uint64_t) {
        ++observed;
        EXPECT_EQ(statCounter(*drm, "unique-completions"), 2u);
        EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), 1u);
    });
    drawNext();
    actual(events.size() - 1);
    EXPECT_EQ(observed, 1);
    drawNext();
    actual(events.size() - 1, std::chrono::seconds(5)); // invalid future native stamp
    EXPECT_EQ(observed, 1); // not a presented frame or another compositor event
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 3u);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), 1u);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), 2u);
    EXPECT_EQ(statCounter(*drm, "kernel-direct-events"), 0u);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_TRUE(*timingFault);
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    cutefish::testing::FakeDrmDevice other;
    auto replacement = secondOutput(false, &other);
    ASSERT_TRUE(replacement);
    replacement->setExperimentalVrr(true, lifetimeFault, timingFault);
    replacement->setVrrRouteQuery([] { return true; }, true);
    EXPECT_NE(replacement->statsLine().find("experimental-vrr-private false"), std::string::npos);
    ASSERT_TRUE(replacement->enable());
    EXPECT_EQ(replacement->acceptedVrrHint(), std::optional<bool>(false));
}

TEST_F(ExperimentalVrrOutputTest, AcceptedModesetObserverCannotReplaceInstalledPrivateOwnerOrAcknowledgeItAfterLock)
{
    configureExperiment();
    auto participant = std::make_shared<render::PresentationContent>();
    auto results = std::make_shared<std::vector<render::PresentationResult>>();
    participant->add([results](const auto &result) { results->push_back(result); });
    drm->setRenderCallback([participant](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
        renderer.presentationSubmission->add(participant, false);
    });
    int notified = 0, drawn = 0;
    auto observe = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawn; });
    drm->presentationSubmitted = [&](const auto &submission) {
        ++notified;
        ASSERT_TRUE(submission.contains(participant));
        ASSERT_EQ(device.realCommitCount(), 1u); // native initial mode already accepted
        auto mode = drm->mode();
        mode.clock += 5;
        backend::DrmCommitStatus status;
        EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false, &status));
        EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
        EXPECT_FALSE(drm->retireForReprobe(true, true)); // no nested owner replacement
        drm->setSecureScanout(true); // must not darken until notification storage unwinds
        EXPECT_TRUE(submission.contains(participant));
        EXPECT_EQ(device.realCommitCount(), 1u);
        EXPECT_EQ(released, 0);
        EXPECT_TRUE(results->empty());
    };
    EXPECT_FALSE(drm->enable()); // no old-policy frameDrawn or false enable success
    EXPECT_EQ(notified, 1);
    EXPECT_EQ(drawn, 0);
    EXPECT_EQ(pacing, 0);
    EXPECT_EQ(device.realCommitCount(), 2u); // owned mode, then actual Off
    EXPECT_EQ(released, 1);
    ASSERT_EQ(results->size(), 1u);
    EXPECT_FALSE(results->front().valid());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(*lifetimeFault); // intentional lock, verified Off, not a timing fault
    drm->presentationSubmitted = {};
}

TEST_F(ExperimentalVrrOutputTest, AcceptedPrivateFrameObserverRejectsBenignReentrantConfigWithoutFalseFault)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    auto participant = std::make_shared<render::PresentationContent>();
    drm->setRenderCallback([participant](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.4f, 0.3f, 0.2f, 1});
        renderer.presentationSubmission->add(participant, false);
    });
    const auto writes = device.realCommitCount();
    const int oldReleased = released;
    int notified = 0, drawn = 0;
    auto observe = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawn; });
    drm->presentationSubmitted = [&](const auto &submission) {
        ++notified;
        EXPECT_TRUE(submission.contains(participant));
        auto mode = drm->mode();
        mode.clock += 5;
        backend::DrmCommitStatus status;
        EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false, &status));
        EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
        EXPECT_FALSE(drm->retireForReprobe(true, true));
        EXPECT_TRUE(submission.contains(participant));
        EXPECT_EQ(device.realCommitCount(), writes + 1);
        EXPECT_EQ(released, oldReleased);
    };
    drawNext();
    EXPECT_EQ(notified, 1);
    EXPECT_EQ(drawn, 1); // same valid installed owner after the observer
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    actual(events.size() - 1);
    EXPECT_TRUE(drm->isEnabled());
    drm->presentationSubmitted = {};
}

TEST_F(ExperimentalVrrOutputTest, AcceptedObserverReceivesRealCallbackBeforeLockAndRetiresItOnce)
{
    configureExperiment();
    std::vector<std::unique_ptr<Output::FlipEvent>> retired;
    drm->setEventRetirementHandler([&](auto event) {
        retired.push_back(std::move(event));
    });
    int drawn = 0, notified = 0;
    auto observer = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawn; });
    drm->presentationSubmitted = [&](const auto &) {
        ++notified;
        ASSERT_EQ(events.size(), 1u);
        auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
        ASSERT_NE(raw, nullptr);
        EXPECT_FALSE(raw->delivered);
        actual(0);
        actual(0); // duplicate while the original continuation is deferred
        EXPECT_TRUE(raw->delivered);
        EXPECT_EQ(statCounter(*drm, "unique-completions"), 0u);
        EXPECT_EQ(pacing, 0);
        EXPECT_EQ(released, 0);
        drm->setSecureScanout(true); // intentional lock AFTER actual receipt
        EXPECT_EQ(device.realCommitCount(), 1u);
        EXPECT_EQ(released, 0); // nothing releases the native owner inside the observer
        EXPECT_TRUE(retired.empty());
    };
    EXPECT_FALSE(drm->enable());
    EXPECT_EQ(notified, 1);
    EXPECT_EQ(drawn, 0);
    EXPECT_EQ(pacing, 0);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), 1u);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), 0u);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(released, 1);
    EXPECT_TRUE(retired.empty()); // actual delivery leaves no kernel cookie outstanding
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_FALSE(*lifetimeFault);
    actual(0);
    test::processPendingEvents(); // abandoned continuation cannot present/count again
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    EXPECT_EQ(pacing, 0);
    EXPECT_EQ(device.realCommitCount(), 2u);
    drm->presentationSubmitted = {};
    drm->setEventRetirementHandler({});
}

TEST_F(ExperimentalVrrOutputTest, AcceptedObserverDefersUniqueRealCallbackWithItsOriginalStampAndNoFalseTimeout)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setFlipTimeout(std::chrono::milliseconds(10));
    const auto writes = device.realCommitCount();
    const auto completions = statCounter(*drm, "unique-completions");
    const auto unclassified = statCounter(*drm, "kernel-unclassified-events");
    const auto composed = statCounter(*drm, "kernel-composited-events");
    const int oldPacing = pacing, oldReleased = released;
    uint32_t firstSequence = 0;
    int drawn = 0, notified = 0;
    auto observer = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawn; });
    drm->presentationSubmitted = [&](const auto &) {
        ++notified;
        auto *raw = static_cast<Output::FlipEvent *>(device.commits.back().userData);
        ASSERT_NE(raw, nullptr);
        EXPECT_FALSE(raw->delivered);
        const size_t cookie = events.size() - 1;
        actual(cookie);
        firstSequence = sequence;
        actual(cookie, std::chrono::seconds(3)); // duplicate is NOT its replacement stamp
        EXPECT_TRUE(raw->delivered);
        test::runFor(std::chrono::milliseconds(30)); // longer than the event's timeout
        EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
        EXPECT_EQ(statCounter(*drm, "unique-completions"), completions);
        EXPECT_EQ(pacing, oldPacing);
        EXPECT_EQ(released, oldReleased);
        EXPECT_EQ(device.realCommitCount(), writes + 1);
    };
    drawNext();
    ASSERT_TRUE(test::runUntil([&] { return pacing == oldPacing + 1; }));
    EXPECT_EQ(notified, 1);
    EXPECT_EQ(drawn, 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), unclassified);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), composed + 1);
    EXPECT_EQ(statCounter(*drm, "last-kernel-sequence"), firstSequence);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
    EXPECT_EQ(released, oldReleased + 1);
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    EXPECT_FALSE(*lifetimeFault);
    actual(events.size() - 1);
    test::processPendingEvents();
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
    EXPECT_EQ(pacing, oldPacing + 1);
    drm->presentationSubmitted = {};
}

TEST_F(ExperimentalVrrOutputTest, DeferredOriginalFutureStampNeverBecomesValidAsReceiptAges)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    const auto writes = device.realCommitCount();
    const auto completions = statCounter(*drm, "unique-completions");
    const auto unclassified = statCounter(*drm, "kernel-unclassified-events");
    const auto composed = statCounter(*drm, "kernel-composited-events");
    const int oldPacing = pacing, oldReleased = released;
    int notified = 0;
    drm->presentationSubmitted = [&](const auto &) {
        ++notified;
        const size_t cookie = events.size() - 1;
        // An invalid future stamp is the ORIGINAL actual receipt. The
        // observer delays continuation until even this stamp is in the past.
        actual(cookie, std::chrono::milliseconds(50));
        clockOffset += std::chrono::milliseconds(100);
        actual(cookie); // a later duplicate cannot replace its stamp or receipt time
        EXPECT_EQ(statCounter(*drm, "unique-completions"), completions);
        EXPECT_EQ(pacing, oldPacing);
        EXPECT_EQ(released, oldReleased);
        EXPECT_EQ(device.realCommitCount(), writes + 1);
    };
    drawNext();
    ASSERT_TRUE(test::runUntil([&] { return *timingFault; }));
    EXPECT_FALSE(*lifetimeFault);
    EXPECT_EQ(notified, 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), unclassified + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), composed);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(device.realCommitCount(), writes + 2); // accepted image then actual recovery Off
    EXPECT_EQ(released, oldReleased + 2);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    actual(events.size() - 1);
    test::processPendingEvents();
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
    EXPECT_EQ(pacing, oldPacing);
    drm->presentationSubmitted = {};
}

TEST_F(ExperimentalVrrOutputTest, AcceptedSubmissionObserverCountsLateRealCallbackAfterNestedTimeoutOnce)
{
    configureExperiment();
    drm->setFlipTimeout(std::chrono::milliseconds(10));
    drm->presentationSubmitted = [&](const auto &) {
        // The single-shot expires inside accepted native submission observer.
        test::runFor(std::chrono::milliseconds(60));
        EXPECT_EQ(device.realCommitCount(), 1u);
        EXPECT_EQ(released, 0);
        actual(0); // real callback before native owner transaction is allowed to unwind
        actual(0); // duplicate real cookie dispatch
        EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
        EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), 1u);
        EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), 0u);
        EXPECT_EQ(device.realCommitCount(), 1u);
        EXPECT_EQ(released, 0);
        EXPECT_EQ(pacing, 0);
    };
    EXPECT_FALSE(drm->enable());
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 1u);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(released, 1);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(*lifetimeFault);
    EXPECT_EQ(pacing, 0);
    actual(0); // retired token is not another kernel completion
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    drm->presentationSubmitted = {};
}

TEST_F(ExperimentalVrrOutputTest, TrackedLateCallbackAfterRejectedTestCountsBeforeRecoveryAndRetiredCookieDoesNot)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    drm->setFlipTimeout(std::chrono::milliseconds(10));
    drawNext();
    const auto writes = device.realCommitCount();
    const auto completions = statCounter(*drm, "unique-completions");
    const auto unclassified = statCounter(*drm, "kernel-unclassified-events");
    const auto composed = statCounter(*drm, "kernel-composited-events");
    const auto cookie = events.size() - 1;
    const int oldPacing = pacing, oldReleased = released;
    int offs = 0;
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            test::runFor(std::chrono::milliseconds(60));
            EXPECT_EQ(device.realCommitCount(), writes);
            return false;
        }
        bool found = false;
        if (propertyValue(commit.request, 7, 21, &found) == 0 && found) {
            ++offs;
            EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
            EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), unclassified + 1);
            EXPECT_EQ(released, oldReleased + 1); // only rejected configuration's unused target
        }
        return true;
    };
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true}}, true));
    ASSERT_EQ(offs, 0); // recovery requested, actual token still tracked
    actual(cookie); // before posted recovery runs; no synthetic finishFlip
    EXPECT_EQ(offs, 1);
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), unclassified + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), composed);
    EXPECT_EQ(released, oldReleased + 3);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(*lifetimeFault);
    actual(cookie);
    test::processPendingEvents(); // old recovery post cannot redo the native transaction
    EXPECT_EQ(offs, 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions + 1);
    EXPECT_EQ(pacing, oldPacing);
    accept = {};
}

class PostPaintAcquireFailureTest : public ExperimentalVrrOutputTest, public ::testing::WithParamInterface<bool>
{
};

TEST_P(PostPaintAcquireFailureTest, RecoversWithoutNewDemand)
{
    ASSERT_NO_FATAL_FAILURE(activate());
    ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(true));
    const auto count = events.size();
    if (GetParam()) {
        // A blocking fixed mode replaces the adaptive owner without a
        // presentation event. The next selection is FixedReanchor.
        auto mode = drm->mode();
        mode.clock += 5;
        ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
        ASSERT_EQ(drm->acceptedVrrHint(), std::optional<bool>(false));
        ASSERT_EQ(events.size(), count);
    }
    const auto writes = device.realCommitCount();
    const auto completions = statCounter(*drm, "unique-completions");
    const int oldPacing = pacing, oldReleased = released;
    int painted = 0, discarded = 0, idleSelections = 0;
    bool dirty = true;
    drm->setBeginFrameCallback([&](double) {
        if (dirty)
            return render::FrameDemand::Draw;
        ++idleSelections;
        return render::FrameDemand::None;
    });
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        ++painted;
        dirty = false; // the scene history advanced, though acquisition failed
        renderer.clear({0.2f, 0.3f, 0.4f, 1});
    });
    auto observer = drm->frameDiscarded.connect([&](uint64_t) { ++discarded; });
    acquireFails = true; // after paint and endFrame, before any native image ioctl
    accept = [&](const auto &commit) {
        bool found = false;
        const auto value = propertyValue(commit.request, 7, 21, &found);
        EXPECT_TRUE(found);
        EXPECT_EQ(value, 0u); // recovery Off, never another submitted image
        EXPECT_EQ(released, oldReleased); // old real scanout stays owned until Off
        return true;
    };
    // Fixed reanchor already owes a frame from the blocking modeset.
    if (!GetParam())
        drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(test::runUntil([&] { return !drm->isEnabled(); }));
    EXPECT_EQ(painted, 1);
    EXPECT_EQ(idleSelections, 0);
    EXPECT_EQ(discarded, 1);
    EXPECT_EQ(device.realCommitCount(), writes + 1);
    EXPECT_EQ(events.size(), count);
    EXPECT_EQ(pacing, oldPacing);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), completions);
    EXPECT_EQ(released, oldReleased + 1);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(*lifetimeFault);
    expectFixed(device.commits.back().request);
    accept = {};
}

INSTANTIATE_TEST_SUITE_P(Pacing, PostPaintAcquireFailureTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool> &info) {
                             return info.param ? "FixedReanchor" : "Adaptive";
                         });

TEST_F(ExperimentalVrrOutputTest, SharedRejectedConfigurationPreservesOrdinaryQueueAndDrainsPrivateTimeout)
{
    // The ordinary output can preserve an exact queued image when a rejected
    // TEST_ONLY changes no native state. The second device stands in for an
    // admitted private route whose timeout must wait for the same guards.
    cutefish::testing::FakeDrmDevice other;
    for (const auto &plane : initialConfig.planes)
        other.currentPlanes.emplace(plane.id, plane.properties);
    std::vector<Output::FlipEvent> privateEvents;
    other.commitFilter = [&](const auto &commit) {
        if (commit.userData)
            privateEvents.push_back(*static_cast<Output::FlipEvent *>(commit.userData));
        return true;
    };
    auto privateRoute = secondOutput(false, &other);
    ASSERT_TRUE(privateRoute);
    privateRoute->setExperimentalVrr(true, lifetimeFault);
    privateRoute->setVrrRouteQuery([] { return false; }, true);
    ASSERT_TRUE(privateRoute->usesPrivateCursorPolicy());
    privateRoute->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.1f, 0.2f, 0.3f, 1});
    });
    ASSERT_TRUE(privateRoute->enable());
    ASSERT_EQ(privateEvents.size(), 1u);
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
    const auto sec = std::chrono::duration_cast<std::chrono::seconds>(stamp);
    Output::dispatchPageFlip(privateEvents.front(), uint32_t(sec.count()),
                             uint32_t((stamp - sec).count()), 100);
    ASSERT_TRUE(privateRoute->isEnabled());
    const auto privateCompletions = statCounter(*privateRoute, "unique-completions");
    ASSERT_EQ(privateCompletions, 1u);
    const auto demands = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(demands));
    auto *model = compositor.surfaces().front();
    auto previous = colorBuffer(61), latest = colorBuffer(179);
    ASSERT_TRUE(previous && latest);
    model->attach(previous, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(waitEvents(3)); // ordinary pending native image
    const auto beforeQueue = prepared;
    std::vector<uint64_t> queuedDraws;
    auto draw = drm->frameDrawn.connect([&](uint64_t frame, uint64_t) { queuedDraws.push_back(frame); });
    checkPixel = 179;
    model->attach(latest, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > beforeQueue; }));
    ASSERT_EQ(events.size(), 3u);
    ASSERT_EQ(queuedDraws.size(), 1u);
    const uint64_t queuedFrame = queuedDraws.front();
    const uint32_t queuedFramebuffer = 1000 + acquired;
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    checkPixel.reset(); // private/proposed target acquisition is not the application image

    privateRoute->setFlipTimeout(std::chrono::milliseconds(100));
    privateRoute->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(test::runUntil([&] { return privateEvents.size() == 2; }));
    const auto oldNativePrivate = other.realCommitCount();
    const auto oldNativeOrdinary = device.realCommitCount();
    const auto beforeTest = prepared;
    bool nested = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            return true;
        if (!std::exchange(nested, true)) {
            flip(2, 0); // receipt is deferred; do not commit the ordinary queue inside TEST
            test::runFor(std::chrono::milliseconds(180)); // private old-pending timeout
            EXPECT_EQ(device.realCommitCount(), oldNativeOrdinary);
            EXPECT_EQ(other.realCommitCount(), oldNativePrivate); // no nested private Off
            EXPECT_EQ(events.size(), 3u);
            EXPECT_EQ(privateEvents.size(), 2u);
        }
        return false;
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true},
                                    {privateRoute.get(), mode, true}}, true));
    ASSERT_TRUE(nested);
    ASSERT_EQ(drm->size(), base::Size(16, 16));
    ASSERT_EQ(prepared, beforeTest);
    EXPECT_EQ(other.realCommitCount(), oldNativePrivate); // not before outer guard unwinds
    accept = {};
    checkPixel = 179;
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    ASSERT_TRUE(test::runUntil([&] {
        return events.size() == 4 && !privateRoute->isEnabled();
    }));
    // The rejected TEST never changed the ordinary route's epochs, so the
    // exact previously painted owner can commit after the guard. No repaint.
    EXPECT_EQ(prepared, beforeTest);
    EXPECT_EQ(events.back().frame, queuedFrame);
    EXPECT_EQ(propertyValue(device.commits.back().request, 10, 1), queuedFramebuffer);
    EXPECT_EQ(queuedDraws.size(), 1u);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3>{179, 179, 179}));
    EXPECT_EQ(device.realCommitCount(), oldNativeOrdinary + 1);
    EXPECT_EQ(other.realCommitCount(), oldNativePrivate + 1);
    EXPECT_EQ(privateEvents.size(), 2u);
    EXPECT_EQ(statCounter(*privateRoute, "unique-completions"), privateCompletions);
    EXPECT_EQ(statCounter(*privateRoute, "flip-timeouts"), 1u);
    EXPECT_TRUE(privateRoute->lastPresentedFrameWasSecure());
    EXPECT_TRUE(*lifetimeFault);
    flip(3, 0);
    checkPixel.reset();
}

TEST_F(DrmOutputTest, InactiveSeatDiscardsPreparedQueueWithoutAnotherNativeCommit)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    auto *model = compositor.surfaces().front();
    auto first = colorBuffer(65), next = colorBuffer(198);
    ASSERT_TRUE(first);
    ASSERT_TRUE(next);
    model->attach(first, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(waitEvents(3));
    const int before = prepared;
    model->attach(next, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 3u);
    unsigned nativeAttempts = 0;
    accept = [&](const auto &commit) {
        if (commit.userData)
            ++nativeAttempts;
        return true;
    };
    std::vector<uint64_t> discarded;
    auto discard = drm->frameDiscarded.connect([&](uint64_t frame) { discarded.push_back(frame); });
    active = false; // seat callback has not called disable yet
    flip(2, 0);
    EXPECT_EQ(nativeAttempts, 0u);
    ASSERT_EQ(discarded.size(), 1u);
    test::runFor(std::chrono::milliseconds(100));
    EXPECT_EQ(nativeAttempts, 0u);
    EXPECT_EQ(events.size(), 3u);
    drm->disable();
    accept = {};
}

TEST_F(DrmOutputTest, BeginFrameObserverDefersReplacementWithoutSubmittingOldSelection)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    const uint64_t oldSelection = events.back().frame + 1;
    const auto failures = statCounter(*drm, "failures");
    bool replaced = false;
    std::vector<uint64_t> drawn, discarded;
    auto draw = drm->frameDrawn.connect([&](uint64_t frame, uint64_t) { drawn.push_back(frame); });
    auto discard = drm->frameDiscarded.connect([&](uint64_t frame) { discarded.push_back(frame); });
    drm->setBeginFrameCallback([&](double) {
        if (!replaced) {
            replaced = true;
            active = false;
            drm->disable(); // invalidate native authority without tearing the active selection
            active = true;
            EXPECT_FALSE(drm->enable()); // cannot replace an owner inside the selection stack
        }
        return render::FrameDemand::Draw;
    });
    drm->scheduleFrame();
    ASSERT_TRUE(test::runUntil([&] { return replaced && !drm->isEnabled(); }, std::chrono::seconds(2)));
    ASSERT_TRUE(drm->enable());
    ASSERT_GE(events.size(), 3u);
    EXPECT_NE(events[2].frame, oldSelection);
    EXPECT_EQ(std::count(drawn.begin(), drawn.end(), oldSelection), 0);
    EXPECT_EQ(std::count(discarded.begin(), discarded.end(), oldSelection), 0);
    EXPECT_EQ(statCounter(*drm, "failures"), failures);
    EXPECT_TRUE(std::none_of(events.begin(), events.end(), [&](const auto &event) {
        return event.frame == oldSelection;
    }));
    drm->setBeginFrameCallback({});
}

TEST_F(DrmOutputTest, NestedRejectedModeTestRetainsPendingSceneDemandUntilItCanDraw)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    auto *model = compositor.surfaces().front();
    auto image = colorBuffer(141);
    ASSERT_TRUE(image);
    const int before = prepared;
    const auto failures = statCounter(*drm, "failures");
    model->attach(image, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    bool nested = false;
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            if (!nested) {
                nested = true;
                // Deliberately admit a due timer during the native test.
                EXPECT_TRUE(test::runUntil([&] {
                    return statCounter(*drm, "failures") > failures;
                }, std::chrono::milliseconds(150)));
                EXPECT_EQ(prepared, before);
                EXPECT_EQ(events.size(), 2u);
            }
            return false;
        }
        return true;
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, true, &status));
    ASSERT_TRUE(nested);
    EXPECT_EQ(drm->size(), base::Size(16, 16)); // no native change accepted
    EXPECT_EQ(prepared, before);
    accept = {};
    checkPixel = 141;
    ASSERT_TRUE(waitEvents(3)); // same demand, no new scene request
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {141, 141, 141}));
    flip(2, 0);
    checkPixel.reset();
}

TEST_F(DrmOutputTest, FreshCompensationRepaintsAfterDiscardingOldEpochQueuedImage)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(second->enable());
    auto *model = compositor.surfaces().front();
    auto first = colorBuffer(71), next = colorBuffer(169);
    ASSERT_TRUE(first);
    ASSERT_TRUE(next);
    model->attach(first, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(waitEvents(3));
    const int before = prepared;
    std::vector<uint64_t> drawn;
    auto draw = drm->frameDrawn.connect([&](uint64_t frame, uint64_t) { drawn.push_back(frame); });
    model->attach(next, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 3u);
    ASSERT_EQ(drawn.size(), 1u);
    const uint64_t oldPending = events[2].frame;
    const uint64_t oldQueued = drawn.front();
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    std::vector<uint64_t> discarded, presented;
    auto discard = drm->frameDiscarded.connect([&](uint64_t frame) { discarded.push_back(frame); });
    auto presentation = drm->framePresented.connect([&](uint32_t, uint64_t frame) { presented.push_back(frame); });
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    auto mode = drm->mode();
    mode.hdisplay = 12; // fresh allocation, not retained refresh-only reuse
    backend::DrmCommitStatus status;
    std::string diagnostic;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status, &diagnostic));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_NE(diagnostic.find("restored"), std::string::npos);
    ASSERT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(events.size(), 3u);
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    // The accepted blocking compensation establishes a new timing epoch.
    // Both abandoned content tokens are retired before configure returns;
    // the old receipt must not publish anything or install the old queue.
    ASSERT_EQ(discarded.size(), 2u);
    EXPECT_TRUE(std::ranges::find(discarded, oldPending) != discarded.end());
    EXPECT_TRUE(std::ranges::find(discarded, oldQueued) != discarded.end());
    EXPECT_TRUE(presented.empty());
    checkPixel = 169;
    flip(2, 0);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(discarded.size(), 2u);
    EXPECT_TRUE(presented.empty());
    ASSERT_TRUE(waitEvents(4)); // restored route draws the newest actual scene
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {169, 169, 169}));
    EXPECT_NE(events.back().frame, oldPending);
    EXPECT_NE(events.back().frame, oldQueued);
    flip(3, 0);
    checkPixel.reset();
    other.commitFilter = {};
}

TEST_F(DrmOutputTest, FailedImageDoesNotRetryAfterDiscardObserverDisablesRoute)
{
    const auto observed = std::make_shared<std::vector<render::FrameDemand>>();
    ASSERT_NO_FATAL_FAILURE(settleRecoveryScene(observed));
    auto *model = compositor.surfaces().front();
    auto image = colorBuffer(134);
    ASSERT_TRUE(image);
    int attempts = 0;
    accept = [&](const auto &commit) {
        if (commit.userData) {
            ++attempts;
            return false;
        }
        return true;
    };
    auto discard = drm->frameDiscarded.connect([&](uint64_t) {
        active = false;
        drm->disable();
    });
    model->attach(image, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return !drm->isEnabled(); }, std::chrono::seconds(2)));
    ASSERT_EQ(attempts, 1);
    test::runFor(std::chrono::milliseconds(150));
    EXPECT_EQ(attempts, 1);
    EXPECT_EQ(events.size(), 2u);
    accept = {};
}

TEST_F(DrmOutputTest, FifoImageAcceptanceIgnoresUserspaceQueueUntilRealCommit)
{
    render::OutputScheduler::Time aimed;
    ASSERT_NO_FATAL_FAILURE(establishFifoClockWithAnEarlierPendingImage(aimed));
    captureFifoImage = true;
    std::vector<uint64_t> accepted, drawn;
    auto acceptance = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    auto draw = drm->frameDrawn.connect([&](uint64_t frame, uint64_t) { drawn.push_back(frame); });
    auto &feedback = update();
    drm->requestFifoOpportunity();
    ASSERT_TRUE(test::runUntil([&] { return !drawn.empty(); }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 2u);
    ASSERT_EQ(drawn.size(), 1u);
    EXPECT_TRUE(accepted.empty());
    EXPECT_TRUE(feedback.events.empty());
    *frozenClock = aimed + std::chrono::milliseconds(1);
    flipAt(1, aimed, 43);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(accepted, std::vector<uint64_t> {drawn.front()});
    EXPECT_EQ(events[2].frame, drawn.front());
    EXPECT_TRUE(feedback.events.empty());
    *frozenClock = aimed + nativePeriod();
    flipAt(2, *frozenClock, 44);
    EXPECT_EQ(accepted.size(), 1u);
    EXPECT_EQ(feedback.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, FifoIdleSlotDefersBehindAnImageAndDoesNotCreatePresentation)
{
    render::OutputScheduler::Time aimed;
    ASSERT_NO_FATAL_FAILURE(establishFifoClockWithAnEarlierPendingImage(aimed));
    std::vector<uint64_t> idle, accepted;
    int callbacks = 0;
    auto idleSignal = drm->fifoIdleOpportunity.connect([&](uint64_t frame) { idle.push_back(frame); });
    auto image = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    auto callback = drm->frameCallbacksDue.connect([&] { ++callbacks; });
    drm->setBeginFrameCallback([](double) { return render::FrameDemand::CallbacksOnly; });
    const auto drawn = prepared;
    drm->requestFifoOpportunity();
    ASSERT_TRUE(test::runUntil([&] { return callbacks > 0; }, std::chrono::seconds(2)));
    EXPECT_TRUE(idle.empty());
    EXPECT_TRUE(accepted.empty());
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(prepared, drawn);
    const auto pacingBefore = pacing;
    *frozenClock = aimed + std::chrono::milliseconds(1);
    flipAt(1, aimed, 43);
    *frozenClock += nativePeriod() * 2;
    ASSERT_TRUE(test::runUntil([&] { return !idle.empty(); }, std::chrono::seconds(2)));
    EXPECT_EQ(idle.size(), 1u);
    EXPECT_EQ(pacing, pacingBefore + 1); // only the actual earlier image
    EXPECT_EQ(events.size(), 2u);
    EXPECT_TRUE(accepted.empty());
    EXPECT_EQ(prepared, drawn);
}

TEST_F(DrmOutputTest, FifoIdleSignalCannotCaptureAReentrantReplacementRoute)
{
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    *frozenClock += nativePeriod() * 2;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    drm->setFifoRouteSerial(1);
    drm->setBeginFrameCallback([](double) { return render::FrameDemand::None; });
    const auto rendered = prepared;
    std::vector<bool> valid;
    // A preceding observer can publish a new logical incarnation, without
    // changing the still valid underlying native clock.
    auto changeRoute = drm->fifoIdleOpportunity.connect([&](uint64_t generation) {
        if (valid.empty()) {
            EXPECT_TRUE(drm->fifoSelectionAvailable(generation));
            drm->setFifoRouteSerial(2);
            EXPECT_TRUE(drm->fifoPacingAvailable());
        }
    });
    auto bind = drm->fifoIdleOpportunity.connect([&](uint64_t generation) {
        valid.push_back(drm->fifoSelectionAvailable(generation));
    });
    *frozenClock += nativePeriod() * 2;
    drm->requestFifoOpportunity();
    ASSERT_TRUE(test::runUntil([&] { return !valid.empty(); }, std::chrono::seconds(2)));
    EXPECT_EQ(valid, std::vector<bool> {false});
    *frozenClock += nativePeriod() * 2;
    drm->requestFifoOpportunity();
    ASSERT_TRUE(test::runUntil([&] { return valid.size() == 2; }, std::chrono::seconds(2)));
    EXPECT_EQ(valid, (std::vector<bool> {false, true}));
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(prepared, rendered);
}

TEST_F(DrmOutputTest, FifoOrdinaryImageWithoutCapturedTicketEmitsNoAcceptance)
{
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    std::vector<uint64_t> accepted;
    auto signal = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_TRUE(accepted.empty());
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    EXPECT_TRUE(accepted.empty());
    captureFifoImage = true;
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(accepted, std::vector<uint64_t> {events[2].frame});
    *frozenClock += nativePeriod();
    flipAt(2, *frozenClock, 44);
    captureFifoImage = false;
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(4));
    EXPECT_EQ(accepted.size(), 1u);
    *frozenClock += nativePeriod();
    flipAt(3, *frozenClock, 45);
}

TEST_F(DrmOutputTest, FifoLostClockAndOldNativeEventCannotCertifyNewIncarnation)
{
    captureFifoImage = true;
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    ASSERT_FALSE(drm->fifoPacingAvailable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    std::vector<uint64_t> accepted, idle;
    std::vector<bool> availability;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    auto idleSignal = drm->fifoIdleOpportunity.connect([&](uint64_t frame) { idle.push_back(frame); });
    auto clock = drm->fifoPacingAvailabilityChanged.connect([&] {
        availability.push_back(drm->fifoPacingAvailable());
    });
    drm->setFlipTimeout(std::chrono::milliseconds(120));
    *frozenClock += nativePeriod() * 2;
    update();
    drm->requestFifoOpportunity();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_EQ(accepted, std::vector<uint64_t> {events[1].frame});
    ASSERT_TRUE(test::runUntil([&] { return !drm->fifoPacingAvailable(); },
                               std::chrono::seconds(2)));
    EXPECT_EQ(availability, std::vector<bool> {false});
    flipAt(1, *frozenClock, 43); // timed-out kernel cookie is stale
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_TRUE(idle.empty());
    EXPECT_EQ(accepted.size(), 1u);

    // Actual new flip, not the timeout or stale completion, reestablishes it.
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    *frozenClock += nativePeriod();
    flipAt(2, *frozenClock, 44);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    EXPECT_EQ(availability, (std::vector<bool> {false, true}));

    active = false;
    drm->disable();
    EXPECT_FALSE(drm->fifoPacingAvailable());
    active = true;
    // Timeout recovery can have scheduled a normal image after its fresh
    // modeset. That image is another retired cookie when the seat is lost;
    // don't mistake its position in the fixture log for the resume event.
    const auto resumeEvent = events.size();
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), resumeEvent + 1);
    ASSERT_FALSE(drm->fifoPacingAvailable());
    for (size_t old = 2; old < resumeEvent; ++old) {
        flipAt(old, *frozenClock, uint32_t(44 + old - 2));
        EXPECT_FALSE(drm->fifoPacingAvailable());
    }
    EXPECT_EQ(availability, (std::vector<bool> {false, true, false}));
    *frozenClock += nativePeriod();
    flipAt(resumeEvent, *frozenClock, 100);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    EXPECT_EQ(availability, (std::vector<bool> {false, true, false, true}));
}

TEST_F(DrmOutputTest, FutureOrdinaryReceiptsPreserveRawPhaseAndSubmissionOrder)
{
    frozenClock = render::OutputScheduler::Clock::now();
    auto &first = update();
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 1u);
    *frozenClock += nativePeriod();
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));

    std::vector<uint64_t> frames, phases;
    auto presented = drm->imagePresented.connect([&](uint64_t frame, uint64_t time) {
        frames.push_back(frame);
        phases.push_back(time);
    });
    const auto firstPhase = std::chrono::floor<std::chrono::microseconds>(
            *frozenClock + std::chrono::milliseconds(1));
    const auto nextPhase = std::chrono::floor<std::chrono::microseconds>(
            *frozenClock + std::chrono::milliseconds(2));
    // A second real native callback cannot overtake the mode's first token.
    // Keep dispatch synchronous so a real timerfd does not expire against
    // a deliberately frozen mock clock before the test advances it.
    dispatchFlipAt(1, nextPhase, 43);
    EXPECT_TRUE(frames.empty());
    dispatchFlipAt(0, firstPhase, 42);
    dispatchFlipAt(0, *frozenClock, 100);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_TRUE(frames.empty());
    EXPECT_TRUE(first.events.empty());
    EXPECT_EQ(pacing, 0);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 2u);

    // Both phases have now reached the injected clock. Drain both in
    // submission order regardless of which receipt arrived first.
    *frozenClock = nextPhase;
    ASSERT_TRUE(test::runUntil([&] { return frames.size() == 2; }));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(first.events.empty());
    EXPECT_EQ(frames.front(), events[0].frame);
    EXPECT_EQ(phases.front(), uint64_t(std::chrono::nanoseconds(firstPhase.time_since_epoch()).count()));
    EXPECT_EQ(frames.back(), events[1].frame);
    EXPECT_EQ(phases.back(), uint64_t(std::chrono::nanoseconds(nextPhase.time_since_epoch()).count()));
    EXPECT_EQ(pacing, 2);
    EXPECT_EQ(statCounter(*drm, "last-kernel-sequence"), 43u);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    flipAt(1, *frozenClock, 44);
    EXPECT_EQ(frames.size(), 2u);
}

TEST_F(DrmOutputTest, EqualFuturePhaseCannotPublishSecondHardwarePresentation)
{
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 1u);
    *frozenClock += nativePeriod();
    auto &second = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    const auto phase = std::chrono::floor<std::chrono::microseconds>(
            *frozenClock + std::chrono::milliseconds(1));

    std::vector<uint64_t> frames, phases;
    auto presented = drm->imagePresented.connect([&](uint64_t frame, uint64_t time) {
        frames.push_back(frame);
        phases.push_back(time);
    });
    // Both receipts independently look plausible against the old clock,
    // but the ordered second token cannot repeat the first native phase.
    dispatchFlipAt(1, phase, 43);
    dispatchFlipAt(0, phase, 42);
    EXPECT_TRUE(frames.empty());
    EXPECT_EQ(pacing, 0);
    *frozenClock = phase;
    ASSERT_TRUE(test::runUntil([&] { return frames.size() == 2; }));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(frames, (std::vector<uint64_t> {events[0].frame, events[1].frame}));
    EXPECT_EQ(phases, (std::vector<uint64_t> {
            uint64_t(std::chrono::nanoseconds(phase.time_since_epoch()).count()), 0}));
    EXPECT_EQ(second.events, std::vector<char> {'d'});
    EXPECT_EQ(pacing, 1); // Only the first native phase can be reported.
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 2u); // Both native receipts arrived.
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), 0u);
}

TEST_F(DrmOutputTest, SynchronousFutureReceiptWaitsForAcceptedOwnerAndSchedulerToken)
{
    frozenClock = render::OutputScheduler::Clock::now();
    const auto phase = std::chrono::floor<std::chrono::microseconds>(
            *frozenClock + std::chrono::milliseconds(1));
    int called = 0;
    const auto original = drm->presentationSubmitted;
    drm->presentationSubmitted = [&](const auto &submission) {
        original(submission);
        if (++called != 1)
            return;
        ASSERT_EQ(events.size(), 1u);
        flipAt(0, phase, 42);
        flipAt(0, *frozenClock, 100);
        EXPECT_EQ(pacing, 0);
        EXPECT_FALSE(drm->fifoPacingAvailable());
    };
    update();
    ASSERT_TRUE(drm->enable());
    EXPECT_EQ(called, 1);
    EXPECT_EQ(pacing, 0);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    *frozenClock = phase;
    ASSERT_TRUE(test::runUntil([&] { return pacing == 1; }));
    EXPECT_EQ(statCounter(*drm, "last-kernel-sequence"), 42u);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), 1u);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    drm->presentationSubmitted = original;
}

TEST_F(DrmOutputTest, FifoProofNeedsActualSubmitTimestampAndAdvancingNativeCounter)
{
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock - std::chrono::milliseconds(1), 42);
    EXPECT_FALSE(drm->fifoPacingAvailable()); // before the actual ioctl

    size_t frame = 0;
    const auto next = [&](uint32_t sequence) {
        *frozenClock += nativePeriod() * 2;
        update();
        drm->scheduleFrame();
        ASSERT_TRUE(waitEvents(++frame + 1));
        *frozenClock += nativePeriod();
        flipAt(frame, *frozenClock, sequence);
    };
    ASSERT_NO_FATAL_FAILURE(next(42));
    EXPECT_TRUE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(42)); // increasing time but duplicate count
    EXPECT_FALSE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(43));
    EXPECT_TRUE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(42)); // backwards count in this epoch
    EXPECT_FALSE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(UINT32_MAX - 1));
    EXPECT_TRUE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(UINT32_MAX));
    EXPECT_TRUE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(0)); // genuine wrap
    EXPECT_TRUE(drm->fifoPacingAvailable());
    ASSERT_NO_FATAL_FAILURE(next(1));
    EXPECT_TRUE(drm->fifoPacingAvailable());
}

TEST_F(DrmOutputTest, FifoOldPresentationCallbackCannotReestablishReenteredClock)
{
    frozenClock = render::OutputScheduler::Clock::now();
    auto *model = compositor.surfaces().front();
    ASSERT_TRUE(model->node()->parent());
    auto callbackRan = std::make_shared<bool>(false);
    model->requestPresentationCallback([callbackRan, output = drm->weakPtr()](const auto &result) {
        if (!result.valid() || !output)
            return;
        *callbackRan = true;
        output->setSecureScanout(true);
        output->setSecureScanout(false);
    });
    ASSERT_TRUE(model->commit());
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(*callbackRan);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    *frozenClock += nativePeriod() * 2;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    EXPECT_TRUE(drm->fifoPacingAvailable());
}

TEST_F(DrmOutputTest, FifoAvailabilityCallbackMayWithdrawNewlyMeasuredProof)
{
    frozenClock = render::OutputScheduler::Clock::now();
    bool toggled = false;
    auto availability = drm->fifoPacingAvailabilityChanged.connect([&] {
        if (drm->fifoPacingAvailable() && !std::exchange(toggled, true)) {
            drm->setSecureScanout(true);
            drm->setSecureScanout(false);
        }
    });
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(toggled);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    EXPECT_TRUE(drm->fifoPacingAvailable());
}

TEST_F(DrmOutputTest, FifoZeroSequenceDriverHintAloneDoesNotCertifyClock)
{
    device.flipTimesMark = true;
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 0);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 0);
    EXPECT_FALSE(drm->fifoPacingAvailable());
}

TEST_F(DrmOutputTest, FifoPresentationSubmissionReentryInvalidatesTheAcceptedSelection)
{
    captureFifoImage = true;
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    std::vector<uint64_t> accepted;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    const auto original = drm->presentationSubmitted;
    bool toggled = false;
    drm->presentationSubmitted = [&, original](const auto &submission) {
        original(submission);
        if (!std::exchange(toggled, true)) {
            drm->setSecureScanout(true);
            drm->setSecureScanout(false);
        }
    };
    *frozenClock += nativePeriod() * 2;
    update();
    drm->requestFifoOpportunity();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_TRUE(toggled);
    EXPECT_TRUE(accepted.empty());
    EXPECT_FALSE(drm->fifoPacingAvailable());
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    EXPECT_FALSE(drm->fifoPacingAvailable()); // selected/submitted before both changes
    *frozenClock += nativePeriod() * 2;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    *frozenClock += nativePeriod();
    flipAt(2, *frozenClock, 44);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    EXPECT_TRUE(accepted.empty());
    drm->presentationSubmitted = original;
}

TEST_F(DrmOutputTest, FifoQueuedCommitReentryCannotLatchIntoNewClockEpoch)
{
    render::OutputScheduler::Time aimed;
    ASSERT_NO_FATAL_FAILURE(establishFifoClockWithAnEarlierPendingImage(aimed));
    captureFifoImage = true;
    std::vector<uint64_t> accepted;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    const int before = prepared;
    update();
    drm->requestFifoOpportunity();
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 2u);
    bool toggled = false;
    accept = [&](const auto &commit) {
        if (commit.userData && !std::exchange(toggled, true)) {
            drm->setSecureScanout(true);
            drm->setSecureScanout(false);
        }
        return true;
    };
    *frozenClock = aimed + std::chrono::milliseconds(1);
    flipAt(1, aimed, 43);
    ASSERT_TRUE(toggled);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_TRUE(accepted.empty());
    accept = {};
    *frozenClock += nativePeriod();
    flipAt(2, *frozenClock, 44);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    EXPECT_TRUE(accepted.empty());
}

TEST_F(DrmOutputTest, FifoRejectedRealCommitAndTestOnlyDoNotAcceptAnImage)
{
    captureFifoImage = true;
    frozenClock = render::OutputScheduler::Clock::now();
    update();
    ASSERT_TRUE(drm->enable());
    flipAt(0, *frozenClock, 42);
    ASSERT_TRUE(drm->fifoPacingAvailable());
    std::vector<uint64_t> accepted;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t frame) { accepted.push_back(frame); });
    unsigned rejected = 0;
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            return true;
        ++rejected;
        return false;
    };
    *frozenClock += nativePeriod() * 2;
    update();
    promote();
    drm->requestFifoOpportunity();
    ASSERT_TRUE(test::runUntil([&] { return rejected > 0; }, std::chrono::seconds(2)));
    EXPECT_TRUE(accepted.empty());
    EXPECT_EQ(events.size(), 1u);
    EXPECT_GT(device.testCommitCount(), 0u);
    accept = {};
    *frozenClock += std::chrono::seconds(2); // move past the scheduler's normal backoff
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(accepted, std::vector<uint64_t> {events[1].frame});
    *frozenClock += nativePeriod();
    flipAt(1, *frozenClock, 43);
    EXPECT_EQ(accepted.size(), 1u);
}

TEST_F(DrmOutputTest, OnlyDrawnFramesAfterACompositorChangeAreCounted)
{
    int counted = 0;
    drm->compositorFrameDrawn = [&] {
        ++counted;
    };
    bool needed = true;
    drm->setBeginFrameCallback([&](double) {
        return needed ? render::FrameDemand::Draw : render::FrameDemand::None;
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    EXPECT_EQ(counted, 0);
    drm->noteCompositorChange();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    flip(2);
    EXPECT_EQ(counted, 1);
    needed = false;
    drm->noteCompositorChange();
    drm->scheduleFrame();
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), 3u);
    needed = true;
    drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(4));
    EXPECT_EQ(counted, 1);
}

TEST_F(DrmOutputTest, ATintFlipsWithNothingNewToDrawAndSurvivesAWake)
{
    drm->setBeginFrameCallback([](double) {
        return render::FrameDemand::None;
    });
    const auto settle = [] {
        test::runFor(std::chrono::milliseconds(60));
    };
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    ASSERT_TRUE(drm->supportsColorTransform());

    drm->setColorTransform({1.0f, 0.75f, 0.5f});
    ASSERT_TRUE(waitEvents(2));
    const auto &tinted = device.commits.back();
    EXPECT_FALSE(tinted.flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    const uint64_t blob = propertyValue(tinted.request, 7, 24);
    EXPECT_NE(blob, 0u);
    flip(1);

    const size_t commits = device.commits.size();
    drm->setColorTransform({1.0f, 0.75f, 0.5f});
    settle();
    EXPECT_EQ(device.commits.size(), commits);

    drm->disable();
    ASSERT_TRUE(drm->enable());
    const auto modeset = std::find_if(device.commits.rbegin(), device.commits.rend(),
                                      [](const auto &commit) {
                                          return (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
                                                  && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                                                  && propertyValue(commit.request, 7, 21) == 1;
                                      });
    ASSERT_NE(modeset, device.commits.rend());
    EXPECT_EQ(propertyValue(modeset->request, 7, 24), blob);
}

TEST_F(DrmOutputTest, DisablingDiscardsTheQueuedFrameAndReleasesItsBuffer)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0, 0);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    auto &c = update();
    drm->scheduleFrame();
    test::runFor(std::chrono::milliseconds(60));
    ASSERT_EQ(acquired, 4);
    std::vector<uint64_t> discarded;
    auto connection = drm->frameDiscarded.connect([&](uint64_t frame) {
        discarded.push_back(frame);
    });
    active = false;
    drm->disable();
    EXPECT_EQ(discarded, (std::vector<uint64_t> {events[2].frame, events[2].frame + 1}));
    drm->disable();
    EXPECT_EQ(discarded.size(), 2u);
    connection.reset();
    EXPECT_EQ(events.size(), 3u);
    EXPECT_EQ(released, 2);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(c.events.empty());
}

TEST_F(DrmOutputTest, SubmittedContentSurvivesNewerAppliedContent)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    auto &b = update();
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    EXPECT_TRUE(b.events.empty());
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    EXPECT_EQ(b.seqLo, 43u);
}

TEST_F(DrmOutputTest, RetainedResumeAndOldTokensAreIndependent)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    active = false;
    drm->disable();
    auto &b = update();
    drm->scheduleFrame();
    EXPECT_EQ(released, 0);
    active = true;
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 2u);
    EXPECT_NE(events[0].frame, events[1].frame);
    EXPECT_EQ(a.events, std::vector<char> {'d'});
    flip(1);
    EXPECT_EQ(a.events, std::vector<char> {'d'});
    flip(0);
    EXPECT_EQ(a.events.size(), 1u);
    ASSERT_TRUE(waitEvents(3));
    flip(2, 43);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, FailedCommitsKeepRetryableFeedbackAndReleaseAcquiredTargets)
{
    auto &a = update();
    accept = [](const auto &) {
        return false;
    };
    EXPECT_FALSE(drm->enable());
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(acquired, released);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(a.events.empty());
    accept = {};
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, OutputDestructionInvalidatesQueuedCompletion)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    drm.reset();
    EXPECT_EQ(acquired, released);
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'d'});
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(a.events, std::vector<char> {'d'});
}

TEST_F(DrmOutputTest, PromotionFailureFallsBackToComposedFeedback)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    promote();
    accept = [](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            return true;
        for (const auto &p : commit.request.properties)
            if (p.objectId == 10 && p.propertyId == 1 && p.value < 1000)
                return false;
        return true;
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_GT(device.testCommitCount(), 0u);
    EXPECT_EQ(prepared, 2);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_TRUE(b.events.empty());
    EXPECT_EQ(storage->references, 0);
    flip(1, 43);
    EXPECT_EQ(b.flags, 7u);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, ScaleFallbackAndScanoutRetirementRemainSeparate)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    promote();
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    EXPECT_EQ(b.flags, 7u);
    EXPECT_EQ(storage->references, 0);
    auto &c = update();
    promote();
    scale = 1;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(storage->references, 1);
    flip(2, 44);
    EXPECT_EQ(c.flags, 15u);
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(storage->releases, 0);
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(4));
    EXPECT_EQ(storage->references, 1);
    flip(3, 45);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(storage->releases, 1);
}

TEST_F(DrmOutputTest, MixedCompositionAndOverlayHaveDifferentWireFlags)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    const auto beforeEvents = statCounter(*drm, "unique-completions");
    const auto beforeOverlay = statCounter(*drm, "kernel-overlay-events");
    const auto beforeComposited = statCounter(*drm, "kernel-composited-events");
    const auto acceptedCompositedBefore = statCounter(*drm, "accepted-composited-frames");
    const auto acceptedOverlayBefore = statCounter(*drm, "accepted-overlay-frames");
    const auto swapsBefore = statCounter(*drm, "gpu-swaps");
    auto &background = update();
    auto *backgroundSurface = surface;
    surface = wl_compositor_create_surface(factory);
    int fd = testsupport::makeMemfd(256);
    ASSERT_GE(fd, 0);
    auto *pool = wl_shm_create_pool(shm, fd, 256);
    close(fd);
    auto *overlayBuffer = wl_shm_pool_create_buffer(pool, 0, 8, 8, 32, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    wl_surface_attach(surface, overlayBuffer, 0, 0);
    auto &overlay = update();
    compositor.updateTextures(*egl);
    compositor.surfaces().back()->reparentNode(compositor.surfaceContainer());
    compositor.surfaces().back()->setPosition({0, 0});
    auto *top = compositor.surfaces().back()->node();
    storage = std::make_shared<ScanoutStorage>(base::Size(8, 8));
    top->setScanoutBuffer(storage);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(drm->overlayFrames(), 1u);
    EXPECT_EQ(statCounter(*drm, "accepted-overlay-frames"), acceptedOverlayBefore + 1);
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), acceptedCompositedBefore);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), swapsBefore + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-overlay-events"), beforeOverlay);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), beforeEvents);
    EXPECT_TRUE(background.events.empty());
    EXPECT_TRUE(overlay.events.empty());
    flip(1, 43);
    EXPECT_EQ(statCounter(*drm, "kernel-overlay-events"), beforeOverlay + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), beforeComposited + 1);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), beforeEvents + 1);
    EXPECT_EQ(background.flags, 7u);
    EXPECT_EQ(overlay.flags, 15u);
    EXPECT_EQ(storage->references, 1);

    const std::array<uint8_t, 4> blue {30, 90, 180, 255};
    const std::vector<uint8_t> color = solidRgba(base::Size(8, 8), blue);
    top->setTexture(egl->createTexture(base::Size(8, 8), color.data()));
    std::vector<std::array<uint8_t, 4>> samples;
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        scene.render(renderer);
        uint8_t pixel[4] = {};
        glReadPixels(2, 13, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        samples.push_back({pixel[0], pixel[1], pixel[2], pixel[3]});
    });
    accept = [](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            return true;
        for (const auto &property : commit.request.properties)
            if (property.objectId == 11 && property.propertyId == 1 && property.value)
                return false;
        return true;
    };
    auto &fallback = update();
    const int previousPrepares = prepared;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, previousPrepares + 1);
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_NE(samples.front(), blue);
    EXPECT_EQ(samples.back(), blue);
    EXPECT_EQ(storage->references, 1);
    flip(2);
    EXPECT_EQ(fallback.flags, 7u);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(drm->overlayFrames(), 1u);
    EXPECT_EQ(statCounter(*drm, "accepted-overlay-frames"), acceptedOverlayBefore + 1);
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), acceptedCompositedBefore + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), swapsBefore + 3); // Repaint after rejection.
    drm->setRenderCallback({});
    wl_surface_destroy(surface);
    wl_buffer_destroy(overlayBuffer);
    surface = backgroundSurface;
    ASSERT_GE(roundtrip(), 0);
}

TEST_F(DrmOutputTest, RetirementPassesTheReplacementFenceAndKeepsItOwned)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    EXPECT_EQ(storage->references, 1);
    outFence.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    ASSERT_TRUE(outFence.isValid());
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(storage->references, 1);
    EXPECT_FALSE(storage->retiredFence.isValid());
    flip(2);
    EXPECT_EQ(storage->references, 0);
    EXPECT_TRUE(storage->retiredFence.isValid());
    EXPECT_FALSE(storage->retiredFence.isSignaled());
    const uint64_t value = 1;
    ASSERT_EQ(write(outFence.get(), &value, sizeof(value)), sizeof(value));
    EXPECT_TRUE(storage->retiredFence.isSignaled());
}

TEST_F(DrmOutputTest, DisconnectedClientDoesNotInvalidateAcceptedToken)
{
    update();
    ASSERT_TRUE(drm->enable());
    for (auto &f : feedbacks) {
        if (f->proxy)
            wp_presentation_feedback_destroy(f->proxy);
        f->proxy = nullptr;
    }
    wl_surface_destroy(surface);
    surface = nullptr;
    wl_buffer_destroy(buffer);
    buffer = nullptr;
    wp_presentation_destroy(manager);
    manager = nullptr;
    wl_shm_destroy(shm);
    shm = nullptr;
    wl_compositor_destroy(factory);
    factory = nullptr;
    wl_registry_destroy(registry);
    registry = nullptr;
    wl_display_disconnect(client);
    client = nullptr;
    wl_display_destroy_clients(server);
    Output::dispatchPageFlip(events.front(), 123, 456789, 42);
    EXPECT_EQ(pacing, 1);
    EXPECT_EQ(released, 0);
}

TEST_F(DrmOutputTest, MissingModeBlobAndUninitializedOutputAreSafe)
{
    auto &a = update();
    device.blobFails = true;
    EXPECT_FALSE(drm->enable());
    EXPECT_TRUE(events.empty());
    EXPECT_TRUE(a.events.empty());
    Output uninitialized(
            &device, {},
            [] {
                return false;
            },
            true);
    EXPECT_FALSE(uninitialized.enable());
}

TEST_F(DrmOutputTest, ElapsedTimeAndStaleEventsCannotPresentOrRetirePendingContent)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    clockOffset += std::chrono::minutes(5);
    drm->scheduleFrame();
    test::processPendingEvents();
    Output::dispatchPageFlip({drm->weakPtr(), events.front().frame + 100}, 123, 456789, 42);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(a.events.empty());
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(released, 0);
    EXPECT_EQ(pacing, 0);
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    flip(1);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, OnDemandRetryAfterBothAttemptsFailUsesTheSameContent)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    int failures = 0;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && failures < 2) {
            ++failures;
            return false;
        }
        return true;
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(failures, 2);
    EXPECT_TRUE(b.events.empty());
    EXPECT_EQ(acquired - released, 2);
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
    EXPECT_EQ(b.flags, 7u);
}

TEST_F(DrmOutputTest, FailedTargetAcquisitionCanBeRetriedOrAbandoned)
{
    auto &a = update();
    acquireFails = true;
    EXPECT_FALSE(drm->enable());
    EXPECT_EQ(acquired, 0);
    EXPECT_TRUE(events.empty());
    EXPECT_TRUE(a.events.empty());
    acquireFails = false;
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    auto &b = update();
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
}

TEST_F(DrmOutputTest, ResumeRetainsPendingBufferButDiscardsOldAuthorityFeedback)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    ASSERT_TRUE(waitEvents(2));
    active = false;
    drm->disable();
    // The old native epoch has no valid presentation receipt. Both possible
    // framebuffer owners remain leased, but the old submission's feedback
    // is terminally discarded rather than transferred across mastership.
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    auto &c = update();
    EXPECT_EQ(acquired - released, 2);
    active = true;
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 3u);
    EXPECT_NE(events[1].frame, events[2].frame);
    EXPECT_EQ(acquired - released, 1);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    flip(2, 44);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_TRUE(c.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_TRUE(c.events.empty());
    ASSERT_TRUE(waitEvents(4));
    flip(3, 45);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, NonparticipatingContentIsDiscardedAtSuccessfulSubmission)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    compositor.surfaces().front()->setPosition({100, 100});
    auto &hidden = update();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(hidden.events, std::vector<char> {'d'});
    flip(1);
    EXPECT_EQ(hidden.events.size(), 1u);
}

} // namespace

TEST_F(DrmOutputTest, HotplugRetirementKeepsRawFlipCookieAliveAfterOutputDestruction)
{
    // Up to two frames are in flight, and on a slow run the flip timeout
    // may retire the older one before the output goes.
    std::vector<std::unique_ptr<Output::FlipEvent>> retired;
    drm->setEventRetirementHandler([&](auto event) {
        retired.push_back(std::move(event));
    });
    ASSERT_TRUE(drm->enable());
    update();
    ASSERT_TRUE(waitEvents(1));
    ASSERT_TRUE(drm->retireForReprobe(false));
    EXPECT_FALSE(drm->isEnabled());
    const int before = released;
    drm.reset();
    std::vector<Output::FlipEvent *> raw;
    for (const auto &commit : device.commits)
        if (commit.userData)
            raw.push_back(static_cast<Output::FlipEvent *>(commit.userData));
    ASSERT_FALSE(raw.empty());
    ASSERT_EQ(retired.size(), raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        EXPECT_EQ(retired[i].get(), raw[i]);
        EXPECT_FALSE(raw[i]->output);
    }
    for (auto *event : raw)
        Output::dispatchPageFlip(*event, 123, 456, 1);
    EXPECT_EQ(released, before);
}

TEST_F(DrmOutputTest, FailedRetirementRetainsScanoutAndRetryOmitsVanishedConnector)
{
    ASSERT_TRUE(drm->enable());
    const int before = released;
    accept = [](const auto &) {
        return false;
    };
    EXPECT_FALSE(drm->retireForReprobe(false));
    EXPECT_EQ(released, before);
    accept = [](const auto &commit) {
        for (const auto &property : commit.request.properties)
            EXPECT_NE(property.objectId, 3u);
        return true;
    };
    EXPECT_TRUE(drm->retireForReprobe(false));
    EXPECT_GT(released, before);
    accept = {};
}

TEST_F(DrmOutputTest, RetirementThatKeepsItsRouteDetachesOwnedCompositorFrame)
{
    ASSERT_TRUE(drm->enable());
    const auto commits = device.commits.size();
    const int before = released;
    EXPECT_TRUE(drm->retireForReprobe(true, true));
    ASSERT_EQ(device.commits.size(), commits + 1);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_GT(released, before);
    EXPECT_FALSE(drm->isEnabled());
}

TEST_F(DrmOutputTest, RetirementThatKeepsItsRouteStillTurnsOffAClientBuffer)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    const auto commits = device.realCommitCount();
    EXPECT_TRUE(drm->retireForReprobe(true, true));
    ASSERT_EQ(device.realCommitCount(), commits + 1);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &found), 0u);
    EXPECT_TRUE(found) << "the CRTC was not turned off";
}

TEST_F(DrmOutputTest, ModesetBufferCarriesOverTheFrameTheCrtcShows)
{
    const ScopedFd node(open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC));
    if (!node.isValid())
        GTEST_SKIP() << "No render node for the previous DRM master's buffer";
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> gbm(gbm_create_device(node.get()),
                                                                   gbm_device_destroy);
    std::unique_ptr<gbm_bo, decltype(&gbm_bo_destroy)> bo(
            gbm ? gbm_bo_create(gbm.get(), 16, 16, GBM_FORMAT_XRGB8888,
                                GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING)
                : nullptr,
            gbm_bo_destroy);
    if (!bo)
        GTEST_SKIP() << "No linear buffer on the render node";
    uint32_t stride = 0;
    void *mapping = nullptr;
    auto *pixels = static_cast<uint8_t *>(
            gbm_bo_map(bo.get(), 0, 0, 16, 16, GBM_BO_TRANSFER_WRITE, &stride, &mapping));
    ASSERT_NE(pixels, nullptr);
    for (int row = 0; row < 16; ++row)
        std::fill_n(pixels + row * stride, 16 * 4, uint8_t(0x80));
    gbm_bo_unmap(bo.get(), mapping);
    const auto shown = [&](base::Size size, render::DmaBufAttributes *attributes) {
        attributes->size = size;
        attributes->format = DRM_FORMAT_XRGB8888;
        attributes->modifier = DRM_FORMAT_MOD_LINEAR;
        attributes->planes.push_back({ScopedFd(gbm_bo_get_fd(bo.get())), 0, stride});
        return true;
    };
    ASSERT_TRUE(drm->enable());
    render::DmaBufAttributes probe;
    shown({16, 16}, &probe);
    if (!egl->importDmaBuf(probe))
        GTEST_SKIP() << "This renderer cannot sample the render node's buffers";

    device.crtcFramebuffer = [&](uint32_t, render::DmaBufAttributes *attributes) {
        return shown({16, 16}, attributes);
    };
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, true));
    EXPECT_TRUE(device.exportedCrtcs.empty());
    checkPixel = 0x80;
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_EQ(device.exportedCrtcs, std::vector<uint32_t> {7});
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(drm->takeCarriedFrame());

    drm->setKeepCarriedFrame(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    const auto carried = drm->takeCarriedFrame();
    ASSERT_TRUE(carried);
    EXPECT_EQ(carried->size(), base::Size(16, 16));
    EXPECT_FALSE(drm->takeCarriedFrame());
    drm->setKeepCarriedFrame(false);

    drm->setSecureScanout(true);
    drm->setCarryOverWhileSecure(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_EQ(device.exportedCrtcs.size(), 3u);
    drm->setSecureScanout(false);
    drm->setCarryOverWhileSecure(false);
    device.exportedCrtcs.clear();

    device.crtcFramebuffer = [&](uint32_t, render::DmaBufAttributes *attributes) {
        return shown({8, 8}, attributes);
    };
    checkPixel = 0;
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, true}}, false));
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_EQ(device.exportedCrtcs.size(), 1u);
}

TEST_F(DrmOutputTest, ModesetOfABlockedOrBlankedOutputStaysBlack)
{
    device.crtcFramebuffer = [](uint32_t, render::DmaBufAttributes *) {
        ADD_FAILURE() << "the CRTC's frame was read";
        return false;
    };
    checkPixel = 0;
    drm->setSecureScanout(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    drm->setSecureScanout(false);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, true}}, false));
    EXPECT_TRUE(drm->isBlanked());
    EXPECT_TRUE(device.exportedCrtcs.empty());
}

TEST_F(DrmOutputTest, PopupDemotionAndReturnRetireOnlyOnReplacementFlip)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    const auto before = statCounter(*drm, "unique-completions");
    const auto directBefore = statCounter(*drm, "kernel-direct-events");
    const auto composedBefore = statCounter(*drm, "kernel-composited-events");
    const auto unknownBefore = statCounter(*drm, "kernel-unclassified-events");
    const auto attempts = statCounter(*drm, "render-attempts");
    const auto paints = statCounter(*drm, "gpu-render-passes");
    const auto swaps = statCounter(*drm, "gpu-swaps");
    const auto acceptedComposited = statCounter(*drm, "accepted-composited-frames");
    const auto acceptedDirect = statCounter(*drm, "accepted-direct-frames");
    EXPECT_EQ(before, directBefore + composedBefore + unknownBefore);
    flip(0); // Duplicate or retired cookie.
    EXPECT_EQ(statCounter(*drm, "unique-completions"), before);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(drm->directScanoutFrames(), 1u);
    EXPECT_EQ(statCounter(*drm, "accepted-direct-frames"), acceptedDirect + 1);
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), acceptedComposited);
    EXPECT_EQ(statCounter(*drm, "render-attempts"), attempts + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-render-passes"), paints);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), swaps);
    EXPECT_EQ(statCounter(*drm, "kernel-direct-events"), directBefore);
    flip(1);
    EXPECT_EQ(statCounter(*drm, "kernel-direct-events"), directBefore + 1);
    ASSERT_EQ(storage->references, 1);
    auto *popup =
            scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color {0, 1, 0, 1}));
    popup->setGeometry({0, 0, 8, 8});
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(storage->references, 1);
    flip(2);
    EXPECT_EQ(storage->references, 0);
    popup->setVisible(false);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(4));
    flip(3);
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(drm->directScanoutFrames(), 2u);
    EXPECT_EQ(statCounter(*drm, "accepted-direct-frames"), acceptedDirect + 2);
    EXPECT_EQ(statCounter(*drm, "accepted-composited-frames"), acceptedComposited + 1);
    EXPECT_EQ(statCounter(*drm, "render-attempts"), attempts + 3);
    EXPECT_EQ(statCounter(*drm, "gpu-render-passes"), paints + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), swaps + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-direct-events"), directBefore + 2);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), composedBefore + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), unknownBefore);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), before + 3);
}

TEST_F(DrmOutputTest, QueuedDirectImageIsCountedOnlyWhenAcceptedByKms)
{
    render::OutputScheduler::Time aimed;
    ASSERT_NO_FATAL_FAILURE(establishFifoClockWithAnEarlierPendingImage(aimed));
    const auto attempts = statCounter(*drm, "render-attempts");
    const auto paints = statCounter(*drm, "gpu-render-passes");
    const auto swaps = statCounter(*drm, "gpu-swaps");
    const auto commits = statCounter(*drm, "KMS-commits");
    const auto direct = statCounter(*drm, "accepted-direct-frames");
    const auto legacyDirect = drm->directScanoutFrames();
    update();
    promote();
    int drawn = 0;
    auto draw = drm->frameDrawn.connect([&](uint64_t, uint64_t) { ++drawn; });
    drm->scheduleFrame();
    ASSERT_TRUE(test::runUntil([&] { return drawn != 0; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 2u); // Direct image selected but only queued in userspace.
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(statCounter(*drm, "render-attempts"), attempts + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-render-passes"), paints);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), swaps);
    EXPECT_EQ(statCounter(*drm, "KMS-commits"), commits);
    EXPECT_EQ(statCounter(*drm, "accepted-direct-frames"), direct);
    EXPECT_EQ(drm->directScanoutFrames(), legacyDirect);

    *frozenClock = aimed + std::chrono::milliseconds(1);
    flipAt(1, aimed, 43);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(statCounter(*drm, "KMS-commits"), commits + 1);
    EXPECT_EQ(statCounter(*drm, "accepted-direct-frames"), direct + 1);
    EXPECT_EQ(drm->directScanoutFrames(), legacyDirect + 1);
    EXPECT_EQ(statCounter(*drm, "gpu-swaps"), swaps);
}

TEST_F(DrmOutputTest, TestOnlyRejectionComposesTheSameFrameAndCanPromoteAgain)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &feedback = update();
    promote();
    accept = [](const auto &commit) {
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    EXPECT_EQ(feedback.flags, 7u);
    EXPECT_EQ(storage->references, 0);
    accept = {};
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    flip(2);
    EXPECT_EQ(storage->references, 1);
}

TEST_F(DrmOutputTest, ScreenshotForcesCompositionUntilPresentedThenResumesStaticScanout)
{
    wayland::ImageCaptureManager capture(
            server,
            [](const wl_client *) {
                return true;
            },
            [&] {
                drm->scheduleFrame();
            });
    auto *captureGlobal = wayland::createOutputGlobal(server, &output);

    struct Client {
        ext_output_image_capture_source_manager_v1 *sources = nullptr;
        ext_image_copy_capture_manager_v1 *copies = nullptr;
        wl_output *output = nullptr;
        bool ready = false;
        bool failed = false;
    } clientState;

    auto *captureRegistry = wl_display_get_registry(client);
    const wl_registry_listener globals = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
                auto &state = *static_cast<Client *>(data);
                if (!strcmp(interface, "ext_output_image_capture_source_manager_v1"))
                    state.sources = static_cast<ext_output_image_capture_source_manager_v1 *>(
                            wl_registry_bind(registry, name,
                                             &ext_output_image_capture_source_manager_v1_interface,
                                             1));
                else if (!strcmp(interface, "ext_image_copy_capture_manager_v1"))
                    state.copies = static_cast<ext_image_copy_capture_manager_v1 *>(
                            wl_registry_bind(registry, name,
                                             &ext_image_copy_capture_manager_v1_interface, 1));
                else if (!strcmp(interface, "wl_output")) {
                    if (state.output)
                        wl_output_destroy(state.output);
                    state.output = static_cast<wl_output *>(
                            wl_registry_bind(registry, name, &wl_output_interface, 2));
                }
            },
            [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(captureRegistry, &globals, &clientState);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(clientState.sources);
    ASSERT_TRUE(clientState.copies);
    drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t frame) {
        renderer.setOutputContext(
                {output.name, {0, 0, 16, 16}, {16, 16}, 1, 0, frame});
        compositor.updateTextures(renderer);
        compositor.frameSubmitted(frame);
    });
    drm->setScanoutPlanner([&](const base::Size &size, size_t count) {
        return capture.hasPending(output.name) ? scene::OverlayPlan()
                                               : scene::proposeOverlays(*scene.root(), size, count);
    });
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        scene.render(renderer);
        capture.renderPending(renderer, [&](bool) {
            scene.render(renderer);
        });
    });
    auto presented = drm->imagePresented.connect([&](uint64_t frame, uint64_t time) {
        capture.presented(frame, time);
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    compositor.surfaces().front()->node()->setPrefersMediaOverlay(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    ASSERT_EQ(storage->references, 1);
    const auto directFrames = drm->directScanoutFrames();
    std::printf("Capture transition renderer: %s\n", glGetString(GL_RENDERER));
    std::vector<uint8_t> pattern = solidRgba(base::Size(16, 16), {25, 80, 190, 255});
    const std::array<uint8_t, 4> red {200, 40, 70, 255};
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 8; ++x)
            std::copy(red.begin(), red.end(), pattern.begin() + (y * 16 + x) * 4);
    compositor.surfaces().front()->node()->setTexture(
            egl->createTexture(base::Size(16, 16), pattern.data()));

    auto *source = ext_output_image_capture_source_manager_v1_create_source(clientState.sources,
                                                                            clientState.output);
    auto *session = ext_image_copy_capture_manager_v1_create_session(clientState.copies, source, 0);
    static const ext_image_copy_capture_session_v1_listener sessionListener = {
            [](void *, auto *, uint32_t, uint32_t) { },
            [](void *, auto *, uint32_t) { },
            [](void *, auto *, wl_array *) { },
            [](void *, auto *, uint32_t, wl_array *) { },
            [](void *, auto *) { },
            [](void *, auto *) { }};
    ext_image_copy_capture_session_v1_add_listener(session, &sessionListener, nullptr);
    auto *frame = ext_image_copy_capture_session_v1_create_frame(session);
    static const ext_image_copy_capture_frame_v1_listener frameListener = {
            [](void *, auto *, uint32_t) {},
            [](void *, auto *, int32_t, int32_t, int32_t, int32_t) {},
            [](void *, auto *, uint32_t, uint32_t, uint32_t) {},
            [](void *data, auto *) {
                static_cast<Client *>(data)->ready = true;
            },
            [](void *data, auto *, uint32_t) {
                static_cast<Client *>(data)->failed = true;
            }};
    ext_image_copy_capture_frame_v1_add_listener(frame, &frameListener, &clientState);
    ScopedFd fd(testsupport::makeMemfd(1024));
    auto *pixels = static_cast<uint32_t *>(
            mmap(nullptr, 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0));
    ASSERT_NE(pixels, MAP_FAILED);
    std::fill_n(pixels, 256, 0xdeadbeef);
    auto *pool = wl_shm_create_pool(shm, fd.get(), 1024);
    auto *destination = wl_shm_pool_create_buffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, destination);
    ext_image_copy_capture_frame_v1_capture(frame);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(capture.hasPending(output.name));
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(drm->directScanoutFrames(), directFrames);
    EXPECT_EQ(storage->references, 1);
    EXPECT_FALSE(clientState.ready);
    flip(2);
    EXPECT_TRUE(clientState.ready);
    EXPECT_FALSE(clientState.failed);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            {
                const uint8_t *rgba = pattern.data() + (y * 16 + x) * 4;
                EXPECT_EQ(pixels[y * 16 + x], uint32_t(rgba[3]) << 24 | uint32_t(rgba[0]) << 16
                                                      | uint32_t(rgba[1]) << 8 | rgba[2]);
            }
    EXPECT_FALSE(capture.hasPending(output.name));
    EXPECT_EQ(storage->references, 0);
    ASSERT_TRUE(waitEvents(4));
    flip(3);
    EXPECT_EQ(drm->directScanoutFrames(), directFrames + 1);
    EXPECT_EQ(storage->references, 1);

    presented.reset();
    drm->setScanoutPlanner({});
    drm->setRenderCallback({});
    ext_image_copy_capture_frame_v1_destroy(frame);
    ext_image_copy_capture_session_v1_destroy(session);
    ext_image_capture_source_v1_destroy(source);
    wl_buffer_destroy(destination);
    ext_image_copy_capture_manager_v1_destroy(clientState.copies);
    ext_output_image_capture_source_manager_v1_destroy(clientState.sources);
    wl_output_destroy(clientState.output);
    wl_registry_destroy(captureRegistry);
    ASSERT_GE(roundtrip(), 0);
    wayland::removeOutputGlobal(captureGlobal);
    munmap(pixels, 1024);
}

TEST_F(DrmOutputTest, SecureScanoutStopsPromotionAndDisablesTheApplicationPlane)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    compositor.surfaces().front()->node()->setPrefersMediaOverlay(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure() == false);

    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));

    EXPECT_EQ(drm->directScanoutFrames(), 1u);
    const auto &request = device.commits.back().request;
    bool found = false;
    EXPECT_EQ(propertyValue(request, 11, 1, &found), 0u);
    EXPECT_TRUE(found) << "the overlay plane was not programmed off";

    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    nativeFlip(2, 44);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, AFrameDrawnMidLockTransitionIsNotSecure)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    bool settled = false;
    std::vector<double> checked;
    drm->setSecureContentCheck([&](double frameTime) {
        checked.push_back(frameTime);
        return settled;
    });

    drm->setSecureScanout(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    ASSERT_FALSE(checked.empty());
    EXPECT_GE(checked.back(), 0) << "the check needs the frame's own draw time";

    settled = true;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    nativeFlip(2, 44);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, ActualReceiptWithoutValidPhaseDoesNotAcknowledgeSecureImage)
{
    update();
    ASSERT_TRUE(drm->enable());
    nativeFlip(0, 42);
    drm->setSecureScanout(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    bool incorrectlySecure = false;
    auto observed = drm->framePresented.connect([&](uint32_t, uint64_t frame) {
        if (frame == events[1].frame)
            incorrectlySecure |= drm->lastPresentedFrameWasSecure();
    });
    // Real matching receipt, but a timestamp preceding the ioctl. The
    // native image can retire its predecessor; it cannot certify a phase.
    flip(1, 43);
    EXPECT_FALSE(incorrectlySecure);
    // A blocking Off or secure replacement, rather than an invented flip,
    // now establishes the secure barrier.
    ASSERT_TRUE(test::runUntil([&] { return drm->lastPresentedFrameWasSecure(); }));
    EXPECT_FALSE(incorrectlySecure);
}

TEST_F(DrmOutputTest, AFrameInFlightWhenATransitionStartsDoesNotCompleteIt)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->setSecureScanout(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    nativeFlip(1, 43);
    ASSERT_TRUE(drm->lastPresentedFrameWasSecure());

    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    drm->withdrawSecurePresentation();
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    flip(2, 44);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, SecurePresentationIsWithdrawnUntilTheNextFrameLands)
{
    update();
    drm->setSecureScanout(true);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(drm->lastPresentedFrameWasSecure());

    drm->setSecureScanout(false);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, ADarkOutputNeverHoldsTheSecureBarrierOpen)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->setSecureScanout(true);

    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, DpmsWakeWhileLockedComesBackSecureFromItsFirstFrame)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->directScanoutFrames(), 1u);

    drm->setSecureScanout(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_FALSE(drm->isEnabled());

    const size_t before = device.commits.size();
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    ASSERT_TRUE(drm->isEnabled());
    ASSERT_GT(device.commits.size(), before);

    EXPECT_EQ(drm->directScanoutFrames(), 1u);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 11, 1, &found), 0u);
    EXPECT_TRUE(found) << "the overlay plane survived the wake";
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, StartupAuthorityRevokedInsideCommitTestCannotPerformRealModeset)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    const auto original = drm->mode();
    auto lower = original;
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    bool authorized = true;
    const auto authority = [&] { return authorized; };
    const std::vector<Output::Configuration> change {{drm.get(), lower, true}};

    device.commits.clear();
    backend::DrmCommitStatus status;
    ASSERT_TRUE(Output::configure(change, true, &status, nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Success);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->mode().clock, original.clock);

    // The separately tested selection's actual transaction has its own
    // TEST_ONLY. A profile/preference change during this native call must
    // prevent the real ioctl, even though the CRTC's route is still valid.
    device.commits.clear();
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        authorized = false;
        return true;
    };
    EXPECT_FALSE(Output::configure(change, false, &status, nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->mode().clock, original.clock);
    accept = {};
}

TEST_F(DrmOutputTest, StartupAuthorityLostDuringAcceptedModesetRestoresThePriorImage)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    const auto original = drm->mode();
    auto lower = original;
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    bool authorized = true;
    const auto authority = [&] { return authorized; };
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            authorized = false;
        return true; // The first actual modeset and its compensation succeed.
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), lower, true}}, false, &status,
                                   nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 2u); // Accepted lower, then real restoration only.
    EXPECT_EQ(drm->mode().clock, original.clock);
    accept = {};
}

TEST_F(DrmOutputTest, StartupAcceptedFreshImageCannotCompensateAfterSeatLoss)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    drm->setModeReuseVeto([] { return true; }); // Candidate has fresh ownership.
    const auto original = drm->mode();
    auto lower = original;
    ASSERT_GT(lower.clock, 5u);
    lower.clock -= 5;
    const auto authority = [&] { return active; };
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            active = false;
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), lower, true}}, false, &status,
                                   nullptr, nullptr, authority));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 1u); // No compensation without native authority.
    // The accepted candidate still owns the native buffer; it is not proof
    // the previous high-rate image was restored. Recovery must reprobe.
    EXPECT_EQ(drm->mode().clock, lower.clock);
    accept = {};
    active = true;
}

TEST_F(ExperimentalVrrOutputTest, PersistentFaultFlagsGateOnlyTheirNativeRouteOrUnsafeDevice)
{
    backend::DrmVrrFaultRegistry registry;
    const auto failed = registry.route("gpu0", "eDP-1");
    // Models a previous accepted and retired route with a bad timing clock.
    *failed.timing = true;
    drm->setExperimentalVrr(true, failed.lifetime, failed.timing, failed.deviceAuthority);
    drm->setVrrRouteQuery([] { return true; }, true);
    EXPECT_FALSE(drm->usesPrivateCursorPolicy());

    // Separate injected KMS owners isolate their plane fixtures; the shared
    // registry identity models native connector routes on the same GPU.
    const auto candidate = [&](cutefish::testing::FakeDrmDevice &native,
                                const backend::DrmVrrFaultRegistry::Faults &faults) {
        for (const auto &plane : initialConfig.planes)
            native.currentPlanes.emplace(plane.id, plane.properties);
        configureTestCursor(native);
        auto output = secondOutput(false, &native);
        if (output) {
            output->setExperimentalVrr(true, faults.lifetime, faults.timing, faults.deviceAuthority);
            output->setVrrRouteQuery([] { return true; }, true);
        }
        return output;
    };
    cutefish::testing::FakeDrmDevice recreatedDevice, peerDevice, blockedDevice, independentDevice;
    auto replacement = candidate(recreatedDevice, registry.route("gpu0", "eDP-1"));
    auto peer = candidate(peerDevice, registry.route("gpu0", "DP-1"));
    ASSERT_TRUE(replacement && peer);
    EXPECT_FALSE(replacement->usesPrivateCursorPolicy());
    EXPECT_TRUE(peer->usesPrivateCursorPolicy());
    EXPECT_FALSE(*failed.deviceAuthority);

    // Unverified native device authority is intentionally a broader flag,
    // but it cannot inhibit a connector on another physical KMS device.
    *failed.deviceAuthority = true;
    auto blocked = candidate(blockedDevice, registry.route("gpu0", "HDMI-A-1"));
    auto independent = candidate(independentDevice, registry.route("gpu1", "eDP-1"));
    ASSERT_TRUE(blocked && independent);
    EXPECT_FALSE(blocked->usesPrivateCursorPolicy());
    EXPECT_TRUE(independent->usesPrivateCursorPolicy());
}
