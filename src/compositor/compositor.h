// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/display.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_COMPOSITOR_COMPOSITOR_H_
#define CUTEFISH_COMPOSITOR_COMPOSITOR_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/geometry.h"

#include "base/signal.h"

#include "compositor/fifo_barrier.h"
#include "compositor/output_scale.h"
#include "compositor/scene_sample_time.h"
#include "render/frame_demand.h"

namespace cutefish::render {
class DmaBufDevice;
class PresentationSubmission;
class Renderer;
struct DmaBufAttributes;
} // namespace cutefish::render

namespace cutefish::scene {
class Node;
class SurfaceNode;
} // namespace cutefish::scene

namespace cutefish::compositor {

class Buffer;
class CommitTiming;
class ShmPool;
class Surface;

// Produced on the renderer's context at the start of every output frame, before
// the surfaces' textures are updated.
class ContentProducer
{
public:
    virtual bool hasPendingContent(const base::Rect &viewport) const = 0;
    virtual void produceContent(render::Renderer &renderer) = 0;
    // A producer must certify global quiescence, not just this viewport.
    virtual bool canSkipProduction() const { return false; }

protected:
    virtual ~ContentProducer() = default;
};

class Compositor
{
public:
    struct OutputView {
        std::string id;
        base::Rect bounds;
        OutputScale scale;
        // `id` is the logical display's session id.
        std::string waylandName;

        friend bool operator==(const OutputView &, const OutputView &) = default;
    };

    // `surfaceContainer` may be null.
    explicit Compositor(scene::Node *surfaceContainer);
    ~Compositor();

    // The wl_surface resource takes ownership of the returned Surface.
    std::unique_ptr<Surface> createSurface();

    // Takes ownership of `fd` in every case, including failure.
    std::shared_ptr<ShmPool> createShmPool(int fd, int32_t size);

    // Null when there is no GPU renderer, in which case no linux-dmabuf global
    // is advertised.
    void setDmaBufDevice(render::DmaBufDevice *device) { m_dmaBufDevice = device; }

    // Takes ownership of the plane fds in `attributes` in every case; null when
    // the import fails.
    std::shared_ptr<Buffer> createDmaBufBuffer(render::DmaBufAttributes attributes);

    const std::vector<Surface *> &surfaces() const { return m_surfaces; }

    OutputScale outputScale() const { return m_outputScale; }

    void setOutputScale(OutputScale scale);
    void setOutputViews(std::vector<OutputView> outputs);

    const std::vector<OutputView> &outputViews() const { return m_outputViews; }

    void refreshOutputScales();
    uint32_t preferredScaleFor(const Surface *surface) const;

    std::vector<std::shared_ptr<Surface *>> takeMovedSurfaces();

    // Internal FIFO pacing contract. A display adapter supplies one live
    // presentation destination per logical output; a mirrored group's
    // published leader is its sole pacing output.
    struct FifoPacingOutput {
        std::string id;
        base::Rect bounds;
        bool active = true; // false for a disabled, blanked or suspended output
    };
    // While a logical layout is being installed neither old geometry nor a
    // transient absence is authoritative. setFifoPacingOutputs ends the pause.
    void pauseFifoPacing() { m_fifoPacingPaused = true; }
    // Capability is sticky once a published native route proves a non-tearing
    // refresh. It is not evidence of current pacing or of presentation.
    bool hasProvenFifoPacing() const { return m_fifoPacingProven; }
    base::Signal<> fifoPacingProven;
    bool fifoPacingPaused() const { return m_fifoPacingPaused; }
    void setFifoPacingOutputs(std::vector<FifoPacingOutput> outputs);
    std::optional<std::string> fifoPacerFor(const Surface *surface) const;
    bool needsFifoOpportunity(const std::string &output) const;
    bool hasFifoBarriers() const { return !m_fifoSurfaces.empty(); }

    // Initialized by the protocol registry only when clients have a
    // presentation clock. An unusable wakeup is never advertised.
    bool initializeCommitTiming();
    bool initializeCommitTiming(std::unique_ptr<CommitTiming> timing);
    bool commitTimingAvailable() const;
    base::Signal<> commitTimingUnavailable;
    base::Signal<Surface *> commitTimingFailed;

    // Captured after readiness selection for one non-tearing latching
    // opportunity. The adapter must capture once per unique generation and
    // settle every capture, including terminal discard. Before reusing an
    // output id for a new native incarnation (reprobe, DPMS, seat loss), it
    // must discard the old binding's tickets and withdraw its availability.
    // Completion needs the exact output and generation; a discarded/failed
    // render and an arbitrary frame callback are not latches.
    class FifoOpportunity {
    public:
        FifoOpportunity() = default;
        FifoOpportunity(const FifoOpportunity &) = delete;
        FifoOpportunity &operator=(const FifoOpportunity &) = delete;
        FifoOpportunity(FifoOpportunity &&other) noexcept
            : output(std::move(other.output))
            , generation(std::exchange(other.generation, 0))
            , settled(std::exchange(other.settled, true))
            , participants(std::move(other.participants))
        {
        }
        FifoOpportunity &operator=(FifoOpportunity &&) = delete;
        bool empty() const { return participants.empty(); }

    private:
        friend class Compositor;
        struct Participant {
            std::shared_ptr<Surface *> surface;
            FifoBarrier::Ticket ticket;
        };
        std::string output;
        uint64_t generation = 0;
        bool settled = false;
        std::vector<Participant> participants;
    };
    enum class FifoOpportunityKind { Image, Idle };
    FifoOpportunity captureFifoOpportunity(const std::string &output, uint64_t generation,
                                           FifoOpportunityKind kind);
    void completeFifoOpportunity(FifoOpportunity &opportunity, const std::string &output,
                                 uint64_t generation, bool latched);

    render::FrameDemand frameDemand(const base::Rect &viewport) const;
    bool awaitsFrame(const base::Rect &viewport) const
    {
        return frameDemand(viewport) != render::FrameDemand::None;
    }
    // Uses a fresh token just for callback ordering, never a presentation token
    // associated with an image submission.
    void finishIdleFrameCallbacks(const base::Rect &viewport, uint32_t timeMs, uint64_t token);

    // Null in tests that only exercise protocol behavior.
    scene::Node *surfaceContainer() const { return m_surfaceContainer; }

    // Above every window; hit testing searches it before the surface container.
    void setInputMethodContainer(scene::Node *container) { m_inputMethodContainer = container; }
    scene::Node *inputMethodContainer() const { return m_inputMethodContainer; }

    // Null for none.
    Surface *surfaceForNode(const scene::Node *node) const;

    // Null for none. The producer outlives the compositor or unsets itself.
    void setContentProducer(ContentProducer *producer) { m_contentProducer = producer; }
    ContentProducer *contentProducer() const { return m_contentProducer; }

    void updateTextures(render::Renderer &renderer);

    // Prepare only already imported attachments, with no GPU output frame.
    // Decline if any global texture/shell work needs the renderer.
    bool prepareScanoutMetadata();

    // Snapshot callbacks immediately before composition. Roll back on failed
    // submission or suspension; only the matching completion may finish them.
    void frameSubmitted(uint64_t generation = 0);
    void frameSubmittedForOutput(const base::Rect &viewport, uint64_t generation);
    // Content spanning outputs waits for one of them to present it, or for its
    // replacement.
    void abandonUnsubmittedPresentation(const base::Rect &viewport,
                                        const render::PresentationSubmission &submission);
    void frameDiscarded(uint64_t generation);
    void frameDrawn(uint32_t timeMs, uint64_t generation = 0);

    // Shared scene animations must not rewind when independently paced
    // outputs submit interleaved samples. Keep actual output scheduler and
    // presentation timestamps independent; only frameStarted and the
    // renderer's scene-animation sample use this value.
    double sharedFrameTime(double frameTimeMs) { return m_sceneSampleTime.sample(frameTimeMs); }
    void beginOutputFrame(double frameTimeMs) { frameStarted(sharedFrameTime(frameTimeMs)); }

    void scheduleRepaint(bool decoration = false);

    scene::SurfaceNode *createSurfaceNode(Surface *surface);
    void surfaceDestroyed(Surface *surface);

    base::Signal<bool> repaintNeeded;
    // Target only the owner of a constraint-only frame; ordinary damage still
    // uses the existing scene/output scheduling paths.
    base::Signal<const std::string &> fifoOpportunityNeeded;
    base::Signal<> outputScaleChanged;
    base::Signal<> outputViewsChanged;
    base::Signal<render::Renderer &> outputRendered;
    // `frameTimeMs` is on the renderer.frameTime clock; scene node animations
    // advance here, before the frame is drawn.
    base::Signal<double> frameStarted;
    // `aimedNs` is on the monotonic clock.
    base::Signal<uint64_t, uint64_t> outputDrawn;
    base::Signal<uint64_t, uint64_t> outputPresented;
    base::Signal<uint64_t> outputDiscarded;

private:
    friend class Surface;
    friend class CommitTiming;
    void reportCommitTimingFailure();
    void setFifoBarrierActive(Surface *surface, bool active);
    std::vector<std::shared_ptr<Surface *>> snapshotFifoSurfaces() const;
    std::vector<std::shared_ptr<Surface *>> snapshotSurfaces() const;

    OutputScale m_outputScale;
    std::vector<OutputView> m_outputViews;
    std::vector<FifoPacingOutput> m_fifoPacingOutputs;
    bool m_fifoPacingPaused = false;
    bool m_fifoPacingProven = false;
    // Do not add an unconditional surface walk or allocation to every frame
    // for a protocol that most clients never use.
    std::unordered_set<Surface *> m_fifoSurfaces;
    std::unique_ptr<CommitTiming> m_commitTiming;
    scene::Node *m_surfaceContainer = nullptr;
    scene::Node *m_inputMethodContainer = nullptr;
    render::DmaBufDevice *m_dmaBufDevice = nullptr;
    ContentProducer *m_contentProducer = nullptr;
    std::vector<Surface *> m_surfaces;
    std::unordered_map<const scene::Node *, Surface *> m_surfaceByNode;
    SceneSampleTime m_sceneSampleTime;
    int m_placementIndex = 0;
};

} // namespace cutefish::compositor

#endif // CUTEFISH_COMPOSITOR_COMPOSITOR_H_
