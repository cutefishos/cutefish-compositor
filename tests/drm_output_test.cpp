// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_backend.h"
#include "backend/drm/drm_mode_fallback_planner.h"
#include "backend/session/session.h"
#include "backend/drm/drm_output.h"
#include "base/strings.h"
#include "display/fifo_pacing_bridge.h"
#include "display/display_runtime.h"
#include "display/display_manager.h"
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
#include "wayland/server_util.h"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <drm_fourcc.h>
#include <ext-image-capture-source-v1-client-protocol.h>
#include <ext-image-copy-capture-v1-client-protocol.h>
#include <fcntl.h>
#include <fifo-v1-client-protocol.h>
#include <gbm.h>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <sys/eventfd.h>
#include <sys/mman.h>

namespace cutefish::testing {
struct NativeOutputFixture {
    static void adopt(backend::DrmBackend &backend, std::unique_ptr<backend::DrmOutput> output)
    {
        backend.m_outputs.push_back(std::move(output));
    }
};
} // namespace cutefish::testing

namespace {
using Output = backend::DrmOutput;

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
    std::vector<base::Subscription> outputSubscriptions;
    Output::Config initialConfig;
    std::vector<Output::FlipEvent> events;
    std::function<bool(const cutefish::testing::FakeDrmDevice::Commit &)> accept;
    bool active = true;
    ScopedFd outFence;
    std::chrono::steady_clock::duration clockOffset {};
    std::optional<std::chrono::steady_clock::time_point> frozenClock;
    bool acquireFails = false;
    bool captureFifoImage = false; // mock a nonempty adapter ticket at prepare
    // The first pixel every acquired buffer must have; a grey, so the byte order does not matter.
    std::optional<uint8_t> checkPixel;
    // The first pixel of the last acquired buffer, red, green and blue, while asked for.
    bool recordPixel = false;
    std::array<uint8_t, 3> lastPixel {};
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
        initialConfig = config;
        device.maxCursor = {};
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
                    return active;
                },
                true,
                [&] {
                    return frozenClock.value_or(std::chrono::steady_clock::now() + clockOffset);
                });
        auto target = createTarget({16, 16});
        ASSERT_TRUE(target);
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
        auto result = std::make_unique<Output>(
                otherDevice ? otherDevice : &device, config,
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

    void flipAt(size_t index, render::OutputScheduler::Time when, uint32_t sequence)
    {
        ASSERT_LT(index, events.size());
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                when.time_since_epoch()).count();
        Output::dispatchPageFlip(events[index], uint32_t(micros / 1000000),
                                 uint32_t(micros % 1000000), sequence);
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

TEST_F(DrmFifoBridgeTest, FuturePendingStampCannotAcquireQueuedFifoLatchAfterObserverAdvancesClock)
{
    bool attached = false, callbackRan = false;
    auto participant = std::make_shared<render::PresentationContent>();
    participant->add([&](const auto &result) {
        if (!result.valid())
            return;
        callbackRan = true;
        // The original kernel stamp was in the future at receipt. Advancing
        // the test clock in ordinary presentation feedback cannot repair it.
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
    unsigned accepted = 0, idle = 0;
    auto image = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    auto slot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    *frozenClock = aimed + std::chrono::milliseconds(1);
    const auto future = *frozenClock + nativePeriod();
    flipAt(1, future, 43);
    ASSERT_TRUE(callbackRan);
    ASSERT_GT(*frozenClock, future);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(pacing, oldPacing + 1); // ordinary presentation/ownership is unchanged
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

TEST_F(DrmFifoBridgeTest, QueuedShmImageDroppedInsideRejectedModeTestOwesRealImageNotIdle)
{
    ASSERT_NO_FATAL_FAILURE(queueBarrierImage());
    unsigned idle = 0, accepted = 0;
    auto idleSlot = drm->fifoIdleOpportunity.connect([&](uint64_t) { ++idle; });
    auto actual = drm->fifoImageAccepted.connect([&](uint64_t) { ++accepted; });
    const auto painted = prepared;
    bool nested = false;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            return true;
        if (!std::exchange(nested, true)) {
            retirePriorImage(); // refuses to submit the painted A until native configuration settles
            EXPECT_EQ(events.size(), 2u);
            EXPECT_EQ(model->heldCommitCount(), 1u);
            EXPECT_EQ(accepted, 0u);
        }
        return false;
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, true));
    ASSERT_TRUE(nested);
    ASSERT_EQ(model->buffer(), a);
    ASSERT_TRUE(compositor.hasFifoBarriers());
    accept = {};
    *frozenClock += nativePeriod() * 6;
    ASSERT_TRUE(waitEvents(3)); // no further client input, damage or feedback
    EXPECT_EQ(prepared, painted + 1);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {71, 71, 71}));
    EXPECT_EQ(accepted, 1u);
    EXPECT_EQ(idle, 0u);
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
        if (!result.valid())
            return;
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
    EXPECT_EQ(pacing, 1); // existing ordinary presentation delivery is unchanged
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

TEST_F(DrmOutputTest, AChangedRetainedImagePolicyDuringTestPreventsAnyRealCommit)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    device.commits.clear();
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        drm->setSecureScanout(true);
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

TEST_F(DrmOutputTest, ChangedAllocationPolicyDuringTestInvalidatesTheReuseTransaction)
{
    ASSERT_NO_FATAL_FAILURE(settleForModeReuse());
    auto mode = drm->mode();
    mode.clock += 5;
    const int oldAcquired = acquired, oldTargets = targetsCreated;
    device.commits.clear();
    accept = [&](const auto &commit) {
        EXPECT_TRUE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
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
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(other.realCommitCount(), 2u);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(second->isEnabled());
    active = true;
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

TEST_F(DrmOutputTest, ALostFlipEventStopsHoldingLaterFrames)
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
    EXPECT_EQ(pacing, 2);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), initial);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), initialTimeouts + 1);
    flip(2, 44);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
    EXPECT_EQ(c.seqLo, 44u);
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_EQ(pacing, 3);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), initial + 1);
    EXPECT_EQ(statCounter(*drm, "flip-timeouts"), initialTimeouts + 1);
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
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 3u); // drawn into a queued userspace snapshot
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
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
    ASSERT_TRUE(waitEvents(4)); // no new request from the client or scene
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
    EXPECT_EQ(prepared, beforeTest + 1);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {179, 179, 179}));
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

TEST_F(DrmOutputTest, BeginFrameObserverCanReplaceRouteWithoutSubmittingOldSelection)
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
            drm->disable(); // retains old scanout, resets scheduler/epoch
            active = true;
            EXPECT_TRUE(drm->enable()); // new synchronous modeset, new token
        }
        return render::FrameDemand::Draw;
    });
    drm->scheduleFrame();
    ASSERT_TRUE(test::runUntil([&] { return replaced; }, std::chrono::seconds(2)));
    ASSERT_TRUE(drm->isEnabled());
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
    model->attach(next, {});
    model->damage(base::Rect(drm->size()));
    model->commit();
    ASSERT_TRUE(test::runUntil([&] { return prepared > before; }, std::chrono::seconds(2)));
    ASSERT_EQ(events.size(), 3u);
    ASSERT_EQ(sceneDemand(), render::FrameDemand::None);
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
    std::vector<uint64_t> discarded;
    auto discard = drm->frameDiscarded.connect([&](uint64_t frame) { discarded.push_back(frame); });
    checkPixel = 169;
    flip(2, 0); // old pending event retires; stale userspace queue cannot commit
    ASSERT_EQ(events.size(), 3u);
    ASSERT_EQ(discarded.size(), 1u);
    ASSERT_TRUE(waitEvents(4)); // restored route draws the newest actual scene
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {169, 169, 169}));
    EXPECT_NE(events.back().frame, discarded.front());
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
    ASSERT_TRUE(drm->enable());
    ASSERT_FALSE(drm->fifoPacingAvailable());
    flipAt(2, *frozenClock, 44);
    EXPECT_FALSE(drm->fifoPacingAvailable());
    *frozenClock += nativePeriod();
    flipAt(3, *frozenClock, 45);
    EXPECT_TRUE(drm->fifoPacingAvailable());
    EXPECT_EQ(availability, (std::vector<bool> {false, true, false, true}));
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
    EXPECT_TRUE(a.events.empty());
    flip(1);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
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

TEST_F(DrmOutputTest, ResumeRetainsPendingBufferUntilMeasuredCompletion)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    ASSERT_TRUE(waitEvents(2));
    active = false;
    drm->disable();
    auto &c = update();
    EXPECT_EQ(acquired - released, 2);
    active = true;
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 3u);
    EXPECT_NE(events[1].frame, events[2].frame);
    EXPECT_EQ(acquired - released, 1);
    EXPECT_TRUE(b.events.empty());
    flip(2, 44);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
    EXPECT_TRUE(c.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events.size(), 1u);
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

TEST_F(DrmOutputTest, RetirementThatKeepsItsRouteLeavesTheFrameOnScreen)
{
    ASSERT_TRUE(drm->enable());
    const auto commits = device.commits.size();
    const int before = released;
    EXPECT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(device.commits.size(), commits);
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
    EXPECT_EQ(before, directBefore + composedBefore + unknownBefore);
    flip(0); // Duplicate or retired cookie.
    EXPECT_EQ(statCounter(*drm, "unique-completions"), before);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(drm->directScanoutFrames(), 1u);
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
    EXPECT_EQ(statCounter(*drm, "kernel-direct-events"), directBefore + 2);
    EXPECT_EQ(statCounter(*drm, "kernel-composited-events"), composedBefore + 1);
    EXPECT_EQ(statCounter(*drm, "kernel-unclassified-events"), unknownBefore);
    EXPECT_EQ(statCounter(*drm, "unique-completions"), before + 3);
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
    flip(2, 44);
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
    flip(2, 44);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, AFrameInFlightWhenATransitionStartsDoesNotCompleteIt)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->setSecureScanout(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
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
