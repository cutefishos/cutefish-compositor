// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_DRM_OUTPUT_H_
#define CUTEFISH_BACKEND_DRM_DRM_OUTPUT_H_

#include <chrono>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <xf86drmMode.h>

#include "backend/drm/drm_commit_coordinator.h"
#include "base/geometry.h"
#include "base/signal.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "compositor/output.h"
#include "core/main_loop.h"
#include "core/scoped_fd.h"
#include "cursor/output_cursor_router.h"
#include "backend/drm/drm_plane.h"
#include "backend/drm/drm_properties.h"
#include "backend/drm/presentation_tracker.h"
#include "backend/drm/scanout_controller.h"
#include "render/cursor_sink.h"
#include "render/frame_demand.h"
#include "render/gpu_timer.h"
#include "render/output_render_context.h"
#include "render/output_scheduler.h"
#include "render/texture.h"
#include "scene/overlay_candidate.h"

struct gbm_bo;
struct gbm_surface;

namespace cutefish::render {

class EglRenderer;
class EglRenderTarget;
class Renderer;
} // namespace cutefish::render

namespace cutefish::backend {

class DrmBackend;
class DrmCursor;
class AtomicDrmCursor;
class DrmDeviceApi;

class DrmOutput : public render::CursorSink
{
public:
    struct Config {
        uint32_t connectorId = 0;
        uint32_t crtcId = 0;
        // Index into drmModeRes, which is what possible_crtcs refers to.
        int crtcIndex = -1;
        uint32_t planeId = 0;
        drmModeModeInfo mode = {};
        std::vector<drmModeModeInfo> modes;
        std::string name;
        std::string edid;
        std::string portPath;
        // A transient/unresolved connector path cannot own a persistent
        // VRR fault identity. Injected fixtures supply explicit identities.
        bool stableVrrFaultRoute = true;
        base::Size physicalSizeMm;
        int subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
        DrmPropertyMap connectorProperties;
        DrmPropertyMap crtcProperties;
        DrmPropertyMap planeProperties;
        std::vector<DrmPlane> planes;
    };

    static std::vector<std::string> requiredConnectorProperties();
    static std::vector<std::string> requiredCrtcProperties();
    static std::vector<std::string> requiredPlaneProperties();

    DrmOutput(DrmBackend *backend, Config config);
    DrmOutput(DrmDeviceApi *device, Config config, std::function<bool()> sessionActive,
              bool monotonicClock,
              std::function<render::OutputScheduler::Time()> now =
                      render::OutputScheduler::Clock::now);
    ~DrmOutput() override;

    struct CompositedBuffer {
        CompositedBuffer() = default;
        CompositedBuffer(const CompositedBuffer &) = delete;
        CompositedBuffer &operator=(const CompositedBuffer &) = delete;
        PlaneContent primary;
        std::function<void()> release;

        ~CompositedBuffer()
        {
            if (release)
                release();
        }
    };

    using AcquireBuffer = std::function<std::unique_ptr<CompositedBuffer>()>;
    using CreateTarget = std::function<std::unique_ptr<render::EglRenderTarget>(base::Size)>;
    bool init(render::EglRenderer *renderer, std::unique_ptr<render::EglRenderTarget> target,
              AcquireBuffer acquire, CreateTarget createTarget = {});

    uint32_t connectorId() const { return m_config.connectorId; }

    uint32_t crtcId() const { return m_config.crtcId; }

    // In CRTC pixels: the cursor the previous DRM master left at startup.
    std::optional<base::Point> probedCursor() const;

    const std::string &edid() const { return m_config.edid; }

    const std::string &portPath() const
    {
        return m_config.portPath.empty() ? m_config.name : m_config.portPath;
    }
    bool hasStableVrrFaultRoute() const { return m_config.stableVrrFaultRoute; }

    // `keepRoute`: the replacement drives the same connector from the same
    // CRTC, so the route stays lit until its first commit.
    bool retireForReprobe(bool connectorExists, bool keepRoute = false);

    const std::string &name() const { return m_config.name; }

    std::string publicName() const;

    DrmBackend *backend() const { return m_backend; }

    base::Size size() const;

    // An empty list means the plane only has a legacy format list.
    std::map<uint32_t, std::vector<uint64_t>> primaryPlaneFormats() const;

    base::Size physicalSizeMm() const { return m_config.physicalSizeMm; }

    compositor::Output::Subpixel subpixel() const;

    double refreshRate() const;

    // The mode's refresh, or 60 Hz once flips show the device has no vblank.
    double pacingRate() const;

    const drmModeModeInfo &mode() const { return m_config.mode; }
    uint64_t nativeEpoch() const { return m_nativeEpoch; }
    bool hasTiledTopology() const { return m_config.connectorProperties.value("TILE") != 0; }

    const std::vector<drmModeModeInfo> &modes() const { return m_config.modes; }

    bool init(render::EglRenderer *renderer);

    bool enable();

    // Keeps potentially scanned-out BOs until KMS retires them.
    void disable();

    bool isEnabled() const { return m_enabled; }

    bool isBlanked() const { return m_blanked; }

    bool requiresSoftwareBlanking() const;

    void setLinearBuffers(bool linear) { m_linearBuffers = linear; }
    gbm_surface *createSurface(const base::Size &size) const;

    struct Configuration {
        DrmOutput *output;
        drmModeModeInfo mode;
        bool enabled;
        bool blanked = false;
        // Validated prospective route. A pristine allocation may reserve the
        // private path only when its first enabled native modeset is accepted.
        bool reservePrivateVrr = false;
        // Every enabled peer of a lifetime private owner must first prove
        // its own native cursor is detached before global software is used.
        bool requireSoftwareCursor = false;
    };

    // Optional extra authority applies to a private startup trial, not to
    // restoration of a previous actually committed layout.
    static bool configure(const std::vector<Configuration> &configuration, bool testOnly,
                          DrmCommitStatus *status = nullptr, std::string *diagnostic = nullptr,
                          DrmDeviceApi **failedDevice = nullptr,
                          const std::function<bool()> &authority = {});

    void setRenderCallback(std::function<void(render::Renderer &, uint64_t)> callback);

    // Runs with the GL context current, before the scene is painted, whether or
    // not it is composited.
    void setPrepareCallback(std::function<void(render::Renderer &, uint64_t)> callback);
    // For an established direct primary: prepare applied attachment metadata
    // and frame ownership without opening an output render target. Returning
    // null opts out and leaves the ordinary GL preparation responsible.
    void setScanoutMetadataCallback(std::function<std::optional<render::OutputRenderContext>(uint64_t)> callback)
    {
        m_scanoutMetadataCallback = std::move(callback);
    }

    // Frame time in milliseconds; forced changes still require a real draw.
    void setBeginFrameCallback(std::function<render::FrameDemand(double)> callback);

    // Absent, or returning an empty plan, means everything is composited.
    void setScanoutPlanner(std::function<scene::OverlayPlan(const base::Size &, size_t)> planner);
    // The exact system cursor node may be excluded only when its plane is
    // part of this same framebuffer submission, never on a software retry.
    void setScanoutPlannerWithCursor(
            std::function<scene::OverlayPlan(const base::Size &, size_t, uint64_t)> planner);
    struct CursorSelection {
        cursor::OutputCursorPlan plan;
        uint64_t nodeId = 0;
        // Immutable output mapping sampled with this selection. Cursor-only
        // never needs to make a shared EGL renderer current.
        render::OutputRenderContext context;
    };
    using CursorPlanQuery = std::function<CursorSelection(const render::OutputRenderContext &)>;
    void setCursorPlanQuery(CursorPlanQuery query) { m_cursorPlanQuery = std::move(query); }

    // Scope begin-frame damage to the accepted cursor representation. A
    // changed or withdrawn hardware cursor is separate image demand even
    // when the rest of the scene has no damage.
    bool cursorFrameDemand(render::OutputRenderContext &context, bool *cursorOnly = nullptr);

    using SceneAcceptanceFactory = std::function<std::function<void()>(
            const render::OutputRenderContext &, bool direct)>;
    void setAcceptedSceneFactory(SceneAcceptanceFactory factory)
    {
        m_acceptedSceneFactory = std::move(factory);
    }

    // The display runtime vetoes retained-mode reuse during capture; absent
    // on a native route is not permission to assume there is no capture.
    void setModeReuseVeto(std::function<bool()> veto) { m_modeReuseVeto = std::move(veto); }

    // Nothing is presented; the next frame repaints in full.
    std::unique_ptr<render::Texture>
    renderOffscreen(const render::OutputRenderContext &context,
                    const std::function<void(render::Renderer &)> &paint);

    void setDirectScanoutEnabled(bool enabled);

    void setKeepCarriedFrame(bool keep) { m_keepCarriedFrame = keep; }

    std::unique_ptr<render::Texture> takeCarriedFrame() { return std::move(m_carriedFrame); }

    void setCarryOverWhileSecure(bool carry) { m_carryOverWhileSecure = carry; }

    // Set before the transition's first frame: every commit then turns off
    // every plane but the composited primary.
    void setSecureScanout(bool secure);

    // Frames drawn before a session transition began must not complete it.
    void withdrawSecurePresentation();

    // A frame drawn mid-fade is not secure, whatever its planes.
    void setSecureContentCheck(std::function<bool(double)> check)
    {
        m_secureContentCheck = std::move(check);
    }

    // The session's presentation barrier waits for this; a dark output counts
    // as secure.
    bool lastPresentedFrameWasSecure() const;

    static bool isSecureConfiguration(const std::vector<PlaneContent> &planes);

    bool supportsColorTransform() const;
    // Diagnostics only. A KMS hint is not a measured adaptive refresh rate.
    bool vrrKmsCapable() const { return m_scanout && m_scanout->vrrKmsCapable(); }
    std::optional<bool> acceptedVrrHint() const
    {
        return m_scanout ? m_scanout->acceptedVrrHint() : std::nullopt;
    }

    bool blendsColorTransform() const
    {
        return !m_colorTransform.isIdentity() && !supportsColorTransform();
    }

    // Applied through KMS from the next frame on; a CRTC with neither CTM nor
    // gamma LUT gets it blended instead.
    void setColorTransform(const render::ColorTransform &transform);

    bool setCursorImage(const render::CursorImage &image) override;
    void hideCursor() override;
    void moveCursor(const base::PointF &position) override;

    uint64_t directScanoutFrames() const { return m_directScanoutFrames; }

    uint64_t overlayFrames() const { return m_overlayFrames; }

    using Reason = render::OutputScheduler::Reason;
    // Cap only explicitly identified decorative work; unknown callers may need
    // the next refresh for input, a lock, or the first frame of new content.
    void scheduleFrame(Reason reason = Reason::Scene, bool critical = true);
    void setFrameRateCap(double hz, std::optional<double> interactiveHz = std::nullopt);
    // Domain eligibility only, not a native timing proof. A private VRR
    // output never supplies a public FIFO route, even internally Fixed.
    bool permitsFifoRoute() const { return !m_vrrPrivatePath; }
    // A local fixed, non-tearing clock established by a matching actual
    // monotonic page-flip. A mode hint alone is not a clock.
    bool fifoPacingAvailable() const;
    bool fifoSelectionAvailable(uint64_t generation) const;
    // Opaque published logical-route incarnation, independent of the native
    // display clock. Route changes invalidate any selection in progress.
    void setFifoRouteSerial(uint64_t serial);
    // Called only when the prepare callback actually captured a nonempty
    // participant ticket for this exact image selection.
    bool noteFifoSelection(uint64_t generation);
    void requestFifoOpportunity();
    void setExperimentalVrr(bool requested, std::shared_ptr<bool> lifetimeFault = {},
                            std::shared_ptr<bool> timingFault = {},
                            std::shared_ptr<bool> deviceAuthorityFault = {});
    // The startup-only fixed-mode policy never shares a requested or admitted
    // private adaptive domain. Ordinary native configuration needs no such grant.
    bool permitsStartupLowRefresh() const { return !m_vrrRequested && !m_vrrPrivatePath; }
    bool hasUnconfirmedPrivateScanout() const { return m_vrrPrivatePath && !verifiedPrivateDark(); }
    // An accepted blocking mode must first detach the inherited cursor
    // planes in this authority epoch. Subsequently only this route's exact
    // atomic frame owner may attach a cursor; the global scene remains
    // available for output-local software composition and fallback.
    bool usesPrivateCursorPolicy() const { return m_vrrPrivatePath; }
    // Pure allocation-lifetime check for a complete prospective layout. An
    // accepted Off advances the timing epoch but does not use the public path.
    bool hasPristinePrivateVrrAllocation() const;
    bool privateSoftwareCursorReady() const;
    bool ordinarySoftwareCursorReady() const;
    void restoreOrdinaryHardwareCursor();
    bool waitingForPrivateNativeCursorClear() const { return m_vrrPrivatePath && !privateCursorClearKnown(); }
    bool privateFrameTransactionActive() const
    {
        return (m_vrrPrivatePath || m_vrrAdmissionPending || m_peerCursorPending)
                && (m_nativeFrameBusy || m_vrrFrameBusy || m_configuring || drawingFrame());
    }
    // Native ownership is guarded even when the timing policy is Fixed.
    bool nativeFrameTransactionActive() const
    {
        return m_nativeFrameBusy || m_vrrFrameBusy || m_configuring || drawingFrame();
    }
    bool hasUnconfirmedNativeScanout() const;
    void invalidateNativeAuthority();
    void invalidateVrrNativeAuthority();
    // Test adapter can observe the exact predicate consumed on the native
    // invalidation turn. The real backend owns this callback.
    using RecoveryReprobeSchedule = std::function<void(std::function<bool()>)>;
    void setRecoveryReprobeSchedule(RecoveryReprobeSchedule schedule)
    {
        if (!m_backend)
            m_scheduleRecoveryReprobe = std::move(schedule);
    }
    // Optional authoritative desired-route query. It is independent of
    // isEnabled(): a verified dark local recovery is still logically On
    // until an explicit layout/power/authority transaction says otherwise.
    struct VrrLocalResumeAuthority {
        uint64_t generation;
        bool ready; // false: same desired route, transient transaction; do not poll.
    };
    using VrrLocalResumeQuery = std::function<std::optional<VrrLocalResumeAuthority>()>;
    void setVrrLocalResumeQuery(VrrLocalResumeQuery query);
    void reevaluateVrrLocalResume(); // Runtime calls after authority/transaction settles.
    // A newly confirmed geometry-only publication may replace the runtime
    // desired token without changing this proved dark native allocation.
    // The caller proves same physical destination, topology and native mode.
    void retargetVrrLocalResume(uint64_t previousGeneration, uint64_t confirmedGeneration);
    bool hasPendingVrrLocalResume() const
    {
        return m_vrrLocalResume.has_value() && !*m_vrrDeviceAuthorityFault;
    }
    // Verified dark but the one bounded local fixed-resume attempt failed.
    // An unrelated peer transaction must not implicitly resurrect this route.
    bool hasFailedVrrLocalResume() const
    {
        return m_vrrLocalResumeFailed && m_vrrNativeDark && m_vrrDarkEpoch == m_vrrAuthorityEpoch
                && !*m_vrrDeviceAuthorityFault;
    }
    // Bind the live route predicate separately from prospective native admission.
    // The direct single-output enable path may reserve a pristine allocation;
    // display-layout transactions instead set Configuration::reservePrivateVrr.
    void setVrrRouteQuery(std::function<bool()> query, bool singlePhysicalOutput);
    void revalidateVrrRoute();
    bool drawingFrame() const { return m_scheduler.state() == render::OutputScheduler::State::Rendering; }
    void warmUp();
    // Answers whether the frame requested next redraws the whole output, for
    // the scheduler to begin it early enough.
    void setFullRepaintQuery(std::function<bool()> query) { m_fullRepaintQuery = std::move(query); }

    base::WeakPtr<DrmOutput> weakPtr() { return m_weakFactory.getWeakPtr(); }

    struct FlipEvent {
        base::WeakPtr<DrmOutput> output;
        uint64_t frame;
        // Retained even after output teardown: only the expected CRTC may
        // consume this kernel cookie and allow its eventual destruction.
        uint32_t expectedCrtcId = 0;
        uint64_t fifoClockEpoch = 0;
        render::OutputScheduler::Time fifoSubmitStarted {};
        bool delivered = false;
        uint64_t nativeEpoch = 0;
        uint64_t vrrEpoch = 0;
        uint64_t authorityEpoch = 0;
        uint64_t secureGeneration = 0;
        std::optional<render::OutputScheduler::Time> submitStart;
        // Immutable monotonic upper bound from the first actual receipt.
        // A deferred continuation must not age a future kernel stamp valid.
        std::optional<render::OutputScheduler::Time> receivedAt;
        struct NativeReceipt {
            uint32_t seconds, microseconds, sequence;
            render::OutputScheduler::Time receivedAt;
        };
        std::optional<NativeReceipt> receipt;
        bool modeset = false;
        bool qualifying = false;
        bool cursorOnly = false;
        uint32_t cursorFramebuffer = 0;
        // Delivered marks actual receipt, even if native ownership still
        // needs to settle. Recovery can account for it before its deferred
        // continuation; retirement must not count that receipt a second time.
        bool recoveryCallbackCounted = false;
        // Ordinary accepted flips may precede their first active scanline.
        // Keep the first-receipt classification immutable until completion.
        std::optional<render::OutputScheduler::Time> ordinaryPhase;
        bool ordinaryFutureRejected = false;
    };

    void setEventRetirementHandler(std::function<void(std::unique_ptr<FlipEvent>)> handler)
    {
        m_retireEvent = std::move(handler);
    }

    void setFlipTimeout(std::chrono::milliseconds timeout) { m_flipTimeout.setInterval(timeout); }

    // Production dispatch verifies the actual kernel cookie and CRTC.
    // The value overload is only the injected fake-device test adapter.
    static void dispatchPageFlip(FlipEvent *event, uint32_t crtcId, uint32_t seconds,
                                 uint32_t microseconds, uint32_t sequence);
    static void dispatchPageFlip(FlipEvent event, uint32_t seconds, uint32_t microseconds,
                                 uint32_t sequence);
    void onPageFlip(uint64_t frame, uint32_t seconds, uint32_t microseconds, uint32_t sequence);
    std::shared_ptr<render::PresentationOutput> presentationOutput;
    std::function<void(const render::PresentationSubmission &)> presentationSubmitted;
    void noteCompositorChange() { m_compositorChange = true; }
    std::function<void()> compositorFrameDrawn;
    void reportStats() const;
    std::string statsLine() const;

    // This slot has callbacks but no image submission.
    base::Signal<> frameCallbacksDue;
    // Internal FIFO events, separate from callback and presentation signals.
    // Image: actual non-tearing atomic commit accepted, never TEST_ONLY or a
    // frame merely queued in userspace. Idle: a selected scheduler slot with
    // nothing to draw and no pending image, never a manufactured page-flip.
    base::Signal<uint64_t> fifoImageAccepted;
    base::Signal<uint64_t> fifoIdleOpportunity;
    base::Signal<> fifoPacingAvailabilityChanged;
    // The second value is the refresh it was drawn for, in monotonic
    // nanoseconds.
    base::Signal<uint64_t, uint64_t> frameDrawn;
    // Time in milliseconds, then generation.
    base::Signal<uint32_t, uint64_t> framePresented;
    // Monotonic nanoseconds.
    base::Signal<uint64_t, uint64_t> imagePresented;
    base::Signal<uint64_t> frameDiscarded;
    // The last thing the destructor does; the output still answers.
    base::Signal<> destroyed;

private:
    // Hold native mutation through callbacks without writing through a
    // reference into an output destroyed by a reentrant observer.
    struct NativeBusyGuard {
        explicit NativeBusyGuard(DrmOutput &output);
        ~NativeBusyGuard();
        base::WeakPtr<DrmOutput> output;
        bool previous;
    };
    struct SubmittedFrame {
        render::PresentationSubmission presentation;
        std::vector<PlaneContent> planes;
        // Null when the frame scanned a client buffer out directly. A
        // cursor-only transaction may retain exactly the same compositor
        // primary as its predecessor without acquiring another GBM lock.
        std::shared_ptr<CompositedBuffer> composited;
        // Signals when this commit reaches the screen, so it is the previous
        // frame's release fence.
        render::SyncFence releaseFence;
        render::GpuTimer::Mark drawnMark;
        render::SyncFence drawnFence;
        bool secure = false;
        // A real flip or an accepted blocking modeset established this
        // retained image. The synthetic lost-event path never proves it.
        bool nativeConfirmed = false;
        std::optional<render::OutputScheduler::Time> nativeSubmitStart;
        uint64_t acceptedFrame = 0;
        uint64_t acceptedNativeEpoch = 0;
        uint64_t authorityEpoch = 0;
        uint64_t secureGeneration = 0;
        uint64_t topologyEpoch = 0;
        bool leasesAcquired = false;
        bool cursorOnly = false;
        std::optional<CursorSelection> cursorSelection;
        std::function<void()> acceptedScene;
        uint64_t fifoSelectionEpoch = 0;
        uint64_t fifoRouteSerial = 0;
        bool fifoCaptured = false;
    };

    // Exact accepted native image identity. Scene-node lifetimes are
    // deliberately absent; the accepted slot holds every native lease.
    struct NativeImageWitness {
        struct Plane {
            uint32_t planeId, framebufferId, format;
            uint64_t modifier;
            base::Rect displayRect, sourceRect;
            PlaneRole role;
            const render::ScanoutBuffer *client;
            const DrmFramebuffer *cursor;
            bool operator==(const Plane &) const = default;
        };
        uint64_t frame, nativeEpoch, authorityEpoch, secureGeneration;
        const CompositedBuffer *composited;
        bool leasesAcquired;
        std::vector<Plane> planes;
        static NativeImageWitness capture(const SubmittedFrame &frame);
        bool matches(const SubmittedFrame &frame) const;
    };

    // KMS holds one flip per CRTC, so this is committed the moment the pending
    // flip lands.
    struct QueuedFrame {
        uint64_t frame = 0;
        SubmittedFrame submitted;
        uint64_t nativeEpoch = 0;
    };

    struct AcceptedCommit {
        render::SyncFence releaseFence;
        render::OutputScheduler::Time submitStart;
        uint64_t nativeEpoch;
        uint64_t authorityEpoch;
        uint64_t secureGeneration;
        uint64_t frame;
    };
    static bool configureImpl(const std::vector<Configuration> &configuration, bool testOnly,
                              DrmCommitStatus *status, std::string *diagnostic,
                              DrmDeviceApi **failedDevice, bool allowReuse, bool *retryFresh,
                              const std::function<bool()> &authority);
    bool canReuseForMode(const Configuration &change) const;
    void rebaseRetainedMode(bool resume);
    void resetNativeSequenceEpoch();
    std::unique_ptr<CompositedBuffer> acquireComposited(gbm_surface *surface);
    uint64_t commitQueued();
    bool fixedFifoRoute() const;
    struct FifoFlip {
        uint64_t epoch;
        render::OutputScheduler::Time submitStarted;
        // The first actual kernel callback's monotonic receipt, before any
        // presentation observer, owner retirement or queued submission.
        render::OutputScheduler::Time receivedAt;
        uint32_t sequence;
    };
    bool validFifoFlip(const FifoFlip &flip,
                       std::optional<render::OutputScheduler::Time> presented) const;
    bool ordinaryPhasePending() const;
    void drainOrdinaryFlips();
    void finishOrdinaryFlip(std::unique_ptr<FlipEvent> event);
    void updateOrdinaryFlipTimeout();
    void acceptFifoSelection(uint64_t frame);
    void clearFifoCaptures();
    bool invalidateFifoPacing(bool notify = true);
    void recheckFifoIdleAfterRetirement();
    bool canScheduleImages() const;
    // Hand an unusable EGL allocation to the existing native owner recovery.
    bool requestTargetRecovery();
    bool discardedPoolUnresolved() const;
    bool canRetryFailedImage(uint64_t nativeEpoch) const;
    // Scene damage may already have been consumed before an image failed.
    // Mark the actual target invalid before retirement/discard callbacks,
    // then schedule a full retry only if that native route still exists.
    bool markFailedImage(uint64_t nativeEpoch);
    void requestFailedImageRetry(uint64_t nativeEpoch);
    bool vrrPlatformSupported() const;
    bool pristinePrivateVrrCandidate(bool configuring) const;
    void adoptPrivateVrrReservation();
    bool vrrRouteEligible() const;
    bool vrrQualifyingScene(uint64_t nativeCursorNode = 0) const;
    bool canPresentAtomicCursor() const;
    bool cursorSelectionStillAllowed(const CursorSelection *selection) const;
    struct PreparedAtomicCursor {
        PlaneContent plane;
        CursorSelection selection;
    };
    std::optional<PreparedAtomicCursor> prepareAtomicCursor(const render::OutputRenderContext &context);
    struct CursorOnlyRequest {
        CursorSelection selection;
        uint64_t nativeEpoch;
        uint64_t authorityEpoch;
        uint64_t secureGeneration;
        uint64_t topologyEpoch;
        uint64_t predecessorFrame;
        uint32_t primaryFramebuffer;
        uint64_t sceneMutation;
    };
    bool cursorOnlyOwnerCurrent(const CursorOnlyRequest &request) const;
    enum class CursorSubmitResult { Repaint, Unchanged, Accepted };
    CursorSubmitResult submitCursorOnly(uint64_t frame, const CursorOnlyRequest &request);
    bool vrrTimingActive() const;
    bool vrrPrivateImage(const std::vector<PlaneContent> &planes) const;
    bool vrrNativeFramesPrivate() const;
    bool vrrFrameOwned(const SubmittedFrame &frame) const;
    void resetVrrEpoch(bool clearInhibition);
    void latchVrrFault();
    void latchVrrDeviceAuthorityFault();
    void recoverVrrTimingFault();
    bool verifiedPrivateDark() const;
    enum class CursorPlaneCheck { CanDetach, CursorDetached, AllDetached };
    bool checkAssignedCursorPlanes(CursorPlaneCheck check, bool requireCursor = true,
                                   bool strictCursorInventory = true,
                                   const std::set<uint32_t> &changingCrtcs = {},
                                   bool preserveLegacyCursor = false) const;
    bool recordPrivateCursorClear(uint64_t authority, bool off);
    void settlePrivateConfiguration();
    bool privateCursorClearKnown() const;
    bool verifyPrivateOff(bool connectorExists = true);
    void recoverVrr(bool fault = true);
    void postVrrLocalResume();
    void resumeVrrLocally();
    void markVrrLocalResumeFailed();
    void scheduleVrrRecoveryReprobe(const std::tuple<uint64_t, uint64_t, uint64_t> &epoch);
    void retireVrrEvents();
    void countAbandonedVrrFlip(FlipEvent &event);
    void continueVrrFlip(uint64_t frame);
    void finishVrrFlip(FlipEvent event);
    void finishVrrPresentation(uint64_t frame);
    void postVrrContinuation();
    void cancelVrrPresentation();
    // A shared one-shot absolute monotonic timer; no periodic polling. Each
    // frame owns its immutable validated phase and one terminal continuation.
    bool deferPresentation(uint64_t frame, render::OutputScheduler::Time stamp,
                           std::function<void()> due, std::function<void()> failed);
    void cancelPresentationDeadline(uint64_t frame);
    void cancelPresentationDeadlines();
    bool armPresentationTimer();
    void stopPresentationTimer();
    void failPresentationDeadlines();
    void onPresentationTimer(uint32_t events);
    bool notifyVrrSubmission(uint64_t frame, bool modeset);
    // Returns their tokens for frameDiscarded once the caller's state is
    // consistent.
    std::vector<uint64_t> takeOutstandingContentFrames();
    std::vector<uint64_t> dropOutstandingFrames();
    bool renderFrame(uint64_t frame, bool modeset, bool &targetUnavailable,
                     bool forceSoftwareCursor = false);
    bool renderAttempt(uint64_t frame, bool modeset, bool allowPromotion, bool &prepared,
                       bool &targetUnavailable, uint64_t fifoSelectionEpoch, bool retry = false, bool *retryCursor = nullptr,
                       bool *retryDirect = nullptr, bool allowAtomicCursor = true,
                       bool metadataOnly = false, bool *metadataDirect = nullptr);
    void wakeup();
    void armWakeup();
    // The refresh the frame begun last is drawn for, in monotonic nanoseconds.
    uint64_t aimedNs() const;
    void finishFlip(uint64_t frame, uint32_t timeMs,
                    std::optional<render::OutputScheduler::Time> presented,
                    std::optional<FifoFlip> fifoFlip = std::nullopt,
                    bool unmeasured = false, const FlipEvent *nativeReceipt = nullptr);
    void onFlipTimeout();
    void requestOrdinaryRecovery(bool resume);
    void settleOrdinaryRecovery();
    void recoverOrdinary();
    bool verifyOrdinaryOff(bool connectorExists = true);
    // The kernel keeps the event's address as its cookie, so it must outlive
    // this output.
    void retireEvent(std::unique_ptr<FlipEvent> event);
    std::optional<AcceptedCommit> commit(const std::vector<PlaneContent> &planes, bool modeset,
                                         uint64_t frame, bool qualifying, uint64_t secureGeneration,
                                         uint64_t topologyEpoch, const CursorSelection *cursorSelection = nullptr,
                                         std::optional<uint64_t> cursorReadyMutation = std::nullopt,
                                         bool *retryCursor = nullptr, bool *retryDirect = nullptr,
                                         bool cursorOnly = false,
                                         const scene::FullscreenTimingWitness *scaledTiming = nullptr);
    static void acquireLeases(SubmittedFrame &frame);
    void installAccepted(SubmittedFrame &frame, AcceptedCommit accepted);
    void recordAcceptedImage(const std::vector<PlaneContent> &planes, bool cursorOnly = false);
    void notifyAcceptedScene(SubmittedFrame &frame);
    void postDeferredColorTransform();
    void clearAcceptedScene();
    bool notifyOrdinarySubmission(uint64_t frame, bool modeset);
    // Copies the CRTC's current framebuffer when the sizes match and clears it
    // black otherwise.
    bool fillModesetBuffer(render::EglRenderTarget *target, const base::Size &size, bool copyScanout);
    bool createModeBlob();
    void destroyModeBlob();
    void releaseScanoutBuffers();
    void clearPromotions();
    // Hands the buffers of a retired frame back, with the fence that says when
    // the display actually stopped reading them.
    static void retire(SubmittedFrame &frame, const render::SyncFence &fence);

    DrmBackend *m_backend = nullptr;
    Config m_config;
    DrmDeviceApi *m_device = nullptr;
    std::function<bool()> m_sessionActive;
    bool m_monotonicClock = false;
    AcquireBuffer m_acquireBuffer;
    CreateTarget m_createTarget;

    render::EglRenderer *m_renderer = nullptr;
    gbm_surface *m_gbmSurface = nullptr;
    std::unique_ptr<render::EglRenderTarget> m_target;

    uint32_t m_modeBlobId = 0;

    // Scanning out now; released only once KMS has moved on.
    gbm_bo *m_scanoutBuffer = nullptr;
    gbm_bo *m_pendingBuffer = nullptr;

    std::function<void(render::Renderer &, uint64_t)> m_renderCallback;
    std::function<void(render::Renderer &, uint64_t)> m_prepareCallback;
    std::function<std::optional<render::OutputRenderContext>(uint64_t)> m_scanoutMetadataCallback;
    std::function<render::FrameDemand(double)> m_beginFrameCallback;
    std::function<bool()> m_fullRepaintQuery;
    bool m_forceFrame = true;
    bool m_compositorChange = false;
    std::function<scene::OverlayPlan(const base::Size &, size_t, uint64_t)> m_scanoutPlanner;
    CursorPlanQuery m_cursorPlanQuery;
    std::optional<CursorOnlyRequest> m_cursorOnlyRequest;
    // Internal scheduler/native frame, never registered as a client image.
    std::optional<uint64_t> m_cursorOnlyFrame;
    std::function<bool()> m_modeReuseVeto;
    SceneAcceptanceFactory m_acceptedSceneFactory;

    std::unique_ptr<ScanoutController> m_scanout;
    std::unique_ptr<DrmCursor> m_cursor;
    std::unique_ptr<AtomicDrmCursor> m_atomicCursor;
    // Do not keep retrying an identical rejected geometry. Invalid plane
    // inventory needs a new native epoch; actual TEST/commit rejection may
    // instead be specific to cursor position or image (e.g. edge clipping).
    struct CursorRejection {
        uint64_t nativeEpoch;
        std::shared_ptr<const render::CursorImageStorage> image;
        base::Point hotspot;
        bool incompatiblePlaneSet;
    };
    std::optional<CursorRejection> m_cursorRejection;
    // Cleared once the frame is committed, so a later fallback composites them
    // again.
    std::vector<base::WeakPtr<scene::SurfaceNode>> m_promoted;
    PresentationTracker m_presentations;
    SubmittedFrame m_pendingFrame;
    SubmittedFrame m_scanoutFrame;
    std::optional<QueuedFrame> m_queuedFrame;
    bool m_directScanoutEnabled = true;
    render::ColorTransform m_colorTransform;
    std::optional<render::ColorTransform> m_deferredColorTransform;
    bool m_deferredColorPosted = false;
    // Full repaints still owed after a blended tint ends, one per buffer the
    // GBM surface may still hold tinted.
    int m_untintedRepaints = 0;
    bool m_secureScanout = false;
    std::function<bool(double)> m_secureContentCheck;
    bool m_keepCarriedFrame = false;
    bool m_carryOverWhileSecure = false;
    std::unique_ptr<render::Texture> m_carriedFrame;
    bool m_lastPresentedSecure = false;
    // Accepted native images, not proposed planes or userspace-queued frames.
    uint64_t m_directScanoutFrames = 0, m_overlayFrames = 0;
    uint64_t m_acceptedCompositedFrames = 0, m_acceptedDirectFrames = 0;
    uint64_t m_acceptedCursorOnlyCommits = 0;

    bool m_enabled = false;
    bool m_blanked = false;
    bool m_linearBuffers = false;
    // Allocation policy of the target we actually own, not the desired
    // policy for a resource fallback during the next configuration.
    bool m_targetLinearBuffers = false;
    uint32_t m_targetFormat = 0;
    bool m_transferUnavailable = false;
    int m_transferRoute = -1;
    bool m_retiring = false;
    bool m_configuring = false;
    bool m_nativeFrameBusy = false;
    // A logical disable is not proof of native darkness. Fresh unowned
    // routes have no buffer references; accepted image submission revokes
    // this witness until an actual blocking Off.
    bool m_ordinaryNativeDark = false;
    bool m_ordinaryNativeOwned = false;
    // Lifetime witness, unlike the current owner and native timing epoch.
    // Public scanout that was accepted (even if compensated) must not later
    // become private merely because a subsequent Off retired its buffers.
    bool m_ordinaryNativeEverUsed = false;
    uint64_t m_ordinaryDarkAuthority = 0;
    bool m_ordinaryRecoveryRequested = false;
    bool m_ordinaryRecoveryResume = false;
    bool m_ordinaryRecoveryPosted = false;
    std::optional<uint64_t> m_configurationRetryEpoch;
    std::function<render::OutputScheduler::Time()> m_now;
    render::OutputScheduler m_scheduler;
    base::Timer m_wakeup {core::mainLoop()};
    render::OutputScheduler::Time m_armedDeadline {};
    base::Timer m_flipTimeout {core::mainLoop()};
    struct PresentationDeadline {
        render::OutputScheduler::Time stamp;
        std::function<void()> due, failed;
    };
    std::map<uint64_t, PresentationDeadline> m_presentationDeadlines;
    ScopedFd m_presentationTimer;
    int m_presentationWatch = 0;
    std::map<uint64_t, std::unique_ptr<FlipEvent>> m_events;
    // At most the oldest delivered ordinary token waits for its native
    // phase. A second real receipt stays ordered behind it.
    std::optional<uint64_t> m_ordinaryDeferredFrame;
    bool m_drainingOrdinaryFlips = false;
    std::function<void(std::unique_ptr<FlipEvent>)> m_retireEvent;
    uint64_t m_bufferFrame = 0;
    // Frames whose wl_surface.frame callbacks are still owed, oldest first:
    // committed, queued, or a modeset's; gone once presented or discarded.
    std::vector<uint64_t> m_outstanding;
    uint64_t m_frameCount = 0, m_commits = 0, m_flipCommits = 0, m_completions = 0;
    // Render preparation can include texture uploads even when no GPU scene
    // pass follows. Scene paint/configuration clear passes and successful EGL
    // swaps are independent of native acceptance, and do not measure GPU
    // execution time. Attempts count runtime frame preparation only.
    uint64_t m_renderAttempts = 0, m_gpuOutputBegins = 0, m_gpuRenderPasses = 0, m_gpuSwaps = 0;
    // Classified unique kernel callbacks, never the timeout completion path.
    uint64_t m_kernelDirect = 0, m_kernelComposited = 0, m_kernelOverlay = 0;
    uint64_t m_kernelUnclassified = 0, m_flipTimeouts = 0, m_callbacksOnlySkips = 0;
    uint64_t m_kernelCursorOnly = 0;
    std::clock_t m_cpuStart = std::clock();
    uint32_t m_lastSequence = 0, m_lastTimeMs = 0;
    uint64_t m_nativeEpoch = 0;
    std::optional<uint32_t> m_epochLastSequence;
    // Ordinary future phases must advance past preceding feedback even
    // when a secure or otherwise unsuitable route cannot establish FIFO.
    std::optional<render::OutputScheduler::Time> m_lastOrdinaryStamp;
    bool m_unsynced = false;
    uint64_t m_fifoClockEpoch = 1;
    uint64_t m_fifoSelectingGeneration = 0, m_fifoSelectingEpoch = 0;
    uint64_t m_fifoRouteSerial = 0, m_fifoSelectingRouteSerial = 0;
    bool m_fifoSelectingImage = false, m_fifoSelectingCaptured = false;
    std::optional<render::OutputScheduler::Time> m_fifoLastPresented;
    std::optional<uint32_t> m_fifoLastSequence;
    bool m_fifoOpportunityPending = false;
    bool m_fifoIdleDeferred = false;
    // The requested flag is static. A pristine allocation may reserve the
    // private-composition experiment independently for its prospective native route.
    // Once admitted it stays private for its whole lifetime.
    bool m_vrrRequested = false;
    bool m_vrrPrivatePath = false;
    // Transaction guard only; TEST_ONLY and rejected commits never publish
    // private ownership or discard the ordinary cursor allocation.
    bool m_vrrAdmissionPending = false;
    bool m_peerCursorPending = false;
    bool m_peerSoftwareCursor = false;
    bool m_peerCursorCleared = false;
    bool m_peerCursorDeviceFault = false;
    uint64_t m_peerCursorNativeEpoch = 0, m_peerCursorAuthorityEpoch = 0, m_peerCursorTopologyEpoch = 0;
    bool m_vrrInhibited = false;
    bool m_vrrRecoveryRequested = false;
    // A secure transition is compositor-wide, not an isolated timing fault.
    // Remember it even when lock/unlock reenters an in-flight native owner.
    bool m_vrrSecureRecoveryRequested = false;
    bool m_vrrRecoveryBlocked = false;
    // General native selection, private timing, and active native authority.
    using PrivateEpoch = std::tuple<uint64_t, uint64_t, uint64_t>;
    PrivateEpoch privateEpoch() const { return {m_nativeEpoch, m_vrrEpoch, m_vrrAuthorityEpoch}; }
    std::optional<PrivateEpoch> m_postedPrivateRecovery;
    struct VrrLocalResume {
        PrivateEpoch epoch;
        uint64_t secureGeneration, queryGeneration, desiredGeneration;
    };
    std::optional<VrrLocalResume> m_vrrLocalResume;
    VrrLocalResumeQuery m_vrrLocalResumeQuery;
    uint64_t m_vrrLocalResumeQueryGeneration = 0;
    bool m_vrrLocalResumePosted = false;
    bool m_vrrLocalResumeTried = false;
    bool m_vrrLocalResumeFailed = false;
    bool m_vrrNativeDark = false;
    bool m_vrrDarkDeviceFault = false;
    bool m_vrrFrameBusy = false;
    uint64_t m_vrrAuthorityEpoch = 0;
    uint64_t m_vrrDarkEpoch = 0;
    uint64_t m_vrrCursorClearEpoch = 0;
    bool m_vrrCursorCleared = false;
    uint64_t m_secureGeneration = 0;
    RecoveryReprobeSchedule m_scheduleRecoveryReprobe;
    std::shared_ptr<bool> m_vrrLifetimeFault = std::make_shared<bool>(false);
    // Separately inhibit the clock experiment for this physical route
    // after untrustworthy timing or an unavailable phase timer. Reprobe may
    // use normal fixed rendering, but cannot silently readmit the bad clock.
    std::shared_ptr<bool> m_vrrTimingFault = std::make_shared<bool>(false);
    // A local timing or recovered route failure does not contaminate any
    // other connector. Unknown native ownership/authority is different:
    // only this stable KMS device's peers receive the broader inhibition.
    std::shared_ptr<bool> m_vrrDeviceAuthorityFault = std::make_shared<bool>(false);
    // The registry's persistent VRR admission inhibitor may already be
    // latched when a fresh ordinary allocation is created after reprobe.
    // A transition on this allocation is a different, live authority loss.
    bool m_vrrDeviceFaultBindingEstablished = false;
    bool m_vrrDeviceFaultAtBinding = false;
    bool ordinaryPeerDeviceAuthorityCurrent() const
    {
        return *m_vrrDeviceAuthorityFault == m_vrrDeviceFaultAtBinding;
    }
    unsigned m_vrrQualifyingFlips = 0;
    uint64_t m_vrrEpoch = 0;
    std::optional<uint32_t> m_vrrLastSequence;
    std::optional<render::OutputScheduler::Time> m_vrrLastPresentation;
    // Native ownership was transferred at actual receipt. No scheduler,
    // presentation feedback or security acknowledgement until phase reached.
    struct PendingVrrPresentation {
        FlipEvent event;
        render::OutputScheduler::Time stamp;
        render::OutputScheduler::TimingMode timing;
        NativeImageWitness owner;
    };
    std::optional<PendingVrrPresentation> m_vrrPresentation;
    bool m_vrrContinuationPosted = false;
    std::function<bool()> m_vrrRouteQuery;
    std::chrono::steady_clock::time_point m_statsStart = std::chrono::steady_clock::now();
    // Last, so flip events lose this output before anything else of it goes.
    base::WeakPtrFactory<DrmOutput> m_weakFactory {this};
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_OUTPUT_H_
