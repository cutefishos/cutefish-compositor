// Copyright 2016 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/viz/service/display/overlay_strategy_fullscreen.cc
//           chromium/src/components/viz/service/display/overlay_strategy_single_on_top.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include <gtest/gtest.h>

#include <memory>

#include "render/scanout.h"
#include "scene/node.h"
#include "scene/overlay_candidate.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "base/geometry.h"

namespace cutefish {

namespace {

constexpr base::Size kOutputSize {1920, 1080};

class TestScanoutBuffer final : public render::ScanoutBuffer
{
public:
    explicit TestScanoutBuffer(const base::Size &size, bool yInvert = false)
    {
        m_attributes.size = size;
        m_attributes.yInvert = yInvert;
        m_attributes.format = 0x34325258; // DRM_FORMAT_XRGB8888
        m_attributes.modifier = 0;
        m_attributes.planes.push_back(render::DmaBufPlane {ScopedFd(), 0, 4096});
    }

    const render::DmaBufAttributes &scanoutAttributes() const override { return m_attributes; }

private:
    render::DmaBufAttributes m_attributes;
};

class TestTexture final : public render::Texture
{
public:
    explicit TestTexture(const base::Size &size)
        : m_size(size)
    {
    }

    base::Size size() const override { return m_size; }

private:
    base::Size m_size;
};

class TestSystemCursorNode : public scene::ColorNode
{
public:
    TestSystemCursorNode() : ColorNode({1, 1, 1, .5f}) {}
    bool isSystemCursorNode() const override { return true; }
};

scene::SurfaceNode *addSurface(scene::Node *parent, const base::Rect &geometry, bool opaque = true)
{
    auto *node = static_cast<scene::SurfaceNode *>(
            parent->addChild(std::make_unique<scene::SurfaceNode>("surface")));
    node->setGeometry(geometry);
    node->setTexture(std::make_shared<TestTexture>(geometry.size()));
    node->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(geometry.size()));
    node->setOpaque(opaque);
    return node;
}

class OverlayCandidateTest : public ::testing::Test
{
protected:
    void SetUp() override { m_scene.setSize(kOutputSize); }

    scene::OverlayPlan propose(size_t maxOverlays = 2)
    {
        return scene::proposeOverlays(*m_scene.root(), kOutputSize, maxOverlays);
    }

    scene::Scene m_scene;
};

} // namespace

TEST_F(OverlayCandidateTest, AFullscreenOpaqueSurfaceTakesThePrimaryPlane)
{
    scene::SurfaceNode *surface = addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));

    const scene::OverlayPlan plan = propose();

    ASSERT_TRUE(plan.hasDirectScanout());
    EXPECT_EQ(plan.primary.node.get(), surface);
    EXPECT_EQ(plan.primary.zOrder, 0);
    EXPECT_TRUE(plan.primary.opaque);
    EXPECT_EQ(plan.primary.displayRect, base::Rect(base::Point(0, 0), kOutputSize));
    EXPECT_EQ(plan.primary.sourceRect, base::Rect(base::Point(0, 0), kOutputSize));
    EXPECT_TRUE(plan.overlays.empty());
}

TEST_F(OverlayCandidateTest, StretchedFullscreenQualifiesForTimingOnly)
{
    const base::Size buffer {1024, 768};
    const base::Rect bounds {0, 0, 1536, 864};
    auto *surface = addSurface(m_scene.root(), bounds);
    surface->setTexture(std::make_shared<TestTexture>(buffer));
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(buffer));
    const auto select = [&] {
        return scene::proposeOverlays(*m_scene.root(), kOutputSize, 2, 1.25, bounds);
    };
    const auto plan = select();
    EXPECT_TRUE(plan.qualifiesForVrr());
    EXPECT_TRUE(plan.isEmpty());
    EXPECT_FALSE(plan.hasDirectScanout());
    surface->setOpaque(false);
    EXPECT_FALSE(plan.qualifiesForVrr());
    EXPECT_FALSE(select().qualifiesForVrr());
    surface->setOpaque(true);
    surface->setGeometry({0, 0, 1535, 864});
    EXPECT_FALSE(select().qualifiesForVrr());
    surface->setGeometry(bounds.adjusted(0, 0, 1, 0)); // clipped source is not a whole buffer
    EXPECT_FALSE(select().qualifiesForVrr());
    surface->setGeometry(bounds);
    surface->setTextureMapping(base::AffineTransform::fromScale(0.5, 0.5));
    EXPECT_FALSE(select().qualifiesForVrr());
    surface->setTextureMapping({});
    auto *above = m_scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color{1, 1, 1, 1}));
    above->setGeometry({0, 0, 32, 32});
    EXPECT_FALSE(select().qualifiesForVrr());
    m_scene.root()->removeChild(above);
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(buffer, true));
    EXPECT_FALSE(select().qualifiesForVrr());
}

TEST_F(OverlayCandidateTest, StretchedFullscreenWitnessDoesNotOwnOrOutliveTheAttachment)
{
    const base::Size buffer(1024, 768);
    auto *surface = addSurface(m_scene.root(), base::Rect(kOutputSize));
    auto attachment = std::make_shared<TestScanoutBuffer>(buffer);
    std::weak_ptr<render::ScanoutBuffer> weak = attachment;
    surface->setScanoutBuffer(std::move(attachment));
    auto plan = propose();
    ASSERT_TRUE(plan.qualifiesForVrr());
    const auto mutation = scene::Node::mutations();
    surface->setAcquireFence({});
    EXPECT_EQ(scene::Node::mutations(), mutation);
    EXPECT_FALSE(plan.current());
    EXPECT_FALSE(plan.qualifiesForVrr());

    plan = propose();
    ASSERT_TRUE(plan.qualifiesForVrr());
    surface->setPresentationContent(std::make_shared<render::PresentationContent>());
    EXPECT_EQ(scene::Node::mutations(), mutation);
    EXPECT_FALSE(plan.qualifiesForVrr());

    plan = propose();
    ASSERT_TRUE(plan.qualifiesForVrr());
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(buffer));
    EXPECT_EQ(scene::Node::mutations(), mutation);
    EXPECT_TRUE(weak.expired()); // the timing observation is not a buffer owner
    EXPECT_FALSE(plan.qualifiesForVrr());

    plan = propose();
    ASSERT_TRUE(plan.qualifiesForVrr());
    m_scene.root()->removeChild(surface).reset();
    EXPECT_FALSE(plan.current());
    EXPECT_FALSE(plan.qualifiesForVrr());
}

TEST_F(OverlayCandidateTest, RetiredSceneNodeDoesNotRetireTheSelectedBufferObject)
{
    auto *surface = addSurface(m_scene.root(), base::Rect(kOutputSize));
    const auto plan = propose();
    ASSERT_TRUE(plan.hasDirectScanout());
    ASSERT_TRUE(plan.current());
    ASSERT_TRUE(plan.primary.nodeCurrent());
    ASSERT_TRUE(plan.primary.buffer);
    m_scene.root()->removeChild(surface).reset();
    EXPECT_FALSE(plan.primary.node);
    EXPECT_FALSE(plan.primary.nodeCurrent());
    EXPECT_FALSE(plan.current());
    EXPECT_TRUE(plan.primary.buffer); // Native ownership is not a scene pointer.
}

TEST_F(OverlayCandidateTest, IntentionalPromotionDoesNotInvalidateTheNodeAttachment)
{
    auto *surface = addSurface(m_scene.root(), base::Rect(kOutputSize));
    const auto plan = propose();
    ASSERT_TRUE(plan.primary.nodeCurrent());
    surface->setPromotedToOverlay(true);
    EXPECT_TRUE(plan.primary.nodeCurrent());
    surface->setPromotedToOverlay(false);
    EXPECT_TRUE(plan.primary.nodeCurrent());
    // A new prepared attachment of the same storage is a different witness,
    // even without an explicit fence or a different texture pointer.
    const auto buffer = surface->scanoutBuffer();
    surface->setAcquireFence({});
    EXPECT_EQ(surface->scanoutBuffer(), buffer);
    EXPECT_FALSE(plan.primary.nodeCurrent());
}

TEST_F(OverlayCandidateTest, AncestorMovementOrDetachmentInvalidatesTheSelection)
{
    auto *parent = m_scene.root()->addChild(std::make_unique<scene::Node>());
    addSurface(parent, base::Rect(kOutputSize));
    auto plan = propose();
    ASSERT_TRUE(plan.primary.nodeCurrent());
    parent->setPosition({1, 0});
    EXPECT_FALSE(plan.primary.nodeCurrent());
    EXPECT_FALSE(plan.current());
    parent->setPosition({0, 0});
    plan = propose();
    ASSERT_TRUE(plan.primary.nodeCurrent());
    auto detached = m_scene.root()->removeChild(parent);
    ASSERT_TRUE(plan.primary.node);
    EXPECT_FALSE(plan.primary.nodeCurrent());
    EXPECT_FALSE(plan.current());
}

TEST_F(OverlayCandidateTest, IndependentOutputsUseTheirOwnLogicalOrigin)
{
    const base::Rect left(-300, 20, 300, 200);
    const base::Rect right(0, 0, 200, 100);
    auto *first = addSurface(m_scene.root(), left);
    auto *second = addSurface(m_scene.root(), right);
    second->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(300, 150)));
    auto plan = scene::proposeOverlays(*m_scene.root(), left.size(), 1, 1, left);
    ASSERT_EQ(plan.primary.node.get(), first);
    EXPECT_EQ(plan.primary.displayRect, base::Rect(left.size()));
    auto other = scene::proposeOverlays(*m_scene.root(), {300, 150}, 1, 1.5, right);
    ASSERT_EQ(other.primary.node.get(), second);
    EXPECT_EQ(other.primary.displayRect, base::Rect(0, 0, 300, 150));

    // A surface straddling the seam may not be scanned out uncropped on either head.
    first->setGeometry({-299, 20, 300, 200});
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), left.size(), 1, 1, left).isEmpty());
}

TEST_F(OverlayCandidateTest, NativeCursorCanBeOmittedOnlyFromTheOutputWithItsPlane)
{
    const base::Rect left(0, 0, 300, 200), right(300, 0, 300, 200);
    auto* first = addSurface(m_scene.root(), left);
    auto* second = addSurface(m_scene.root(), right);
    auto* cursor = m_scene.root()->addChild(std::make_unique<TestSystemCursorNode>());
    cursor->setGeometry({290, 20, 20, 20}); // The pointer straddles the seam.

    const auto select = [&](const base::Rect& output, uint64_t nativeCursor = 0) {
        return scene::proposeOverlays(*m_scene.root(), output.size(), 1, 1, output, nativeCursor);
    };
    EXPECT_TRUE(select(left).isEmpty());
    EXPECT_TRUE(select(right).isEmpty());
    const auto mutations = scene::Node::mutations();
    EXPECT_EQ(select(left, cursor->damageId()).primary.node.get(), first);
    EXPECT_EQ(select(right, cursor->damageId()).primary.node.get(), second);
    EXPECT_TRUE(select(right).isEmpty()); // Unsupported peer still composites its cursor.
    EXPECT_TRUE(select(left).isEmpty()); // Rejected native cursor falls back without omission.
    EXPECT_EQ(scene::Node::mutations(), mutations);
    EXPECT_TRUE(cursor->isVisible());
}

TEST_F(OverlayCandidateTest, NativeCursorExclusionNeverDropsClientCursorOrDragIcon)
{
    const base::Rect viewport(kOutputSize);
    auto* video = addSurface(m_scene.root(), viewport);
    auto* drag = m_scene.root()->addChild(std::make_unique<scene::ColorNode>(
            render::Color {1, 1, 1, .5f}));
    drag->setGeometry({40, 30, 20, 20});
    auto* client = addSurface(m_scene.root(), {50, 40, 20, 20}, false);
    auto* cursor = m_scene.root()->addChild(std::make_unique<TestSystemCursorNode>());
    cursor->setGeometry({70, 50, 20, 20});

    const auto select = [&](uint64_t nativeCursor) {
        return scene::proposeOverlays(*m_scene.root(), kOutputSize, 1, 1, viewport, nativeCursor);
    };
    EXPECT_FALSE(select(cursor->damageId()).hasDirectScanout());
    client->setVisible(false);
    EXPECT_FALSE(select(cursor->damageId()).hasDirectScanout());
    EXPECT_FALSE(select(drag->damageId()).hasDirectScanout());
    drag->setVisible(false);
    EXPECT_EQ(select(cursor->damageId()).primary.node.get(), video);
}

TEST_F(OverlayCandidateTest, OverlayRoundingUsesTheOutputsPixelPhase)
{
    const base::Rect view(-101, 11, 200, 100);
    auto *surface = addSurface(m_scene.root(), {-100, 12, 20, 10});
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(30, 15)));
    const auto proposeHere = [&] {
        return scene::proposeOverlays(*m_scene.root(), {300, 150}, 1, 1.5, view);
    };
    auto plan = proposeHere();
    ASSERT_EQ(plan.overlays.size(), 1u);
    EXPECT_EQ(plan.overlays.front().displayRect, base::Rect(2, 2, 30, 15));
    // The neighbouring translucent item touches the last pixel after raster rounding.
    addSurface(m_scene.root(), {-80, 12, 2, 10}, false);
    EXPECT_TRUE(proposeHere().isEmpty());
}

TEST_F(OverlayCandidateTest, OffOutputAnimationsStillRequireComposition)
{
    const base::Rect left(0, 0, 300, 200), right(300, 0, 300, 200);
    auto *animation = static_cast<scene::WindowAnimation *>(
            m_scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
    animation->setGeometry({350, 50, 100, 100});
    auto *video = addSurface(m_scene.root(), left);
    auto *other = addSurface(m_scene.root(), right);
    // The peer may be blanked, and a fullscreen window can occlude it.
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), left.size(), 1, 1, left).isEmpty());
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), right.size(), 1, 1, right).isEmpty());
    // No output covers this animation any longer, just as on unplug.
    animation->setGeometry({-200, 50, 100, 100});
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), left.size(), 1, 1, left).isEmpty());
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), right.size(), 1, 1, right).isEmpty());
    animation->finish();
    EXPECT_EQ(scene::proposeOverlays(*m_scene.root(), left.size(), 1, 1, left).primary.node.get(), video);
    EXPECT_EQ(scene::proposeOverlays(*m_scene.root(), right.size(), 1, 1, right).primary.node.get(), other);
}

namespace {

struct RestoreBackdropPolicy {
    std::optional<render::Color> color = render::opaqueBackdrop();
    bool mandatory = [] {
        render::GlassParams exempt;
        exempt.ignoresOpaqueBackdrop = true;
        return render::effectiveOpaqueBackdrop(exempt).has_value();
    }();

    ~RestoreBackdropPolicy() { render::setOpaqueBackdrop(color, mandatory); }
};

void setOwnEffect(scene::SurfaceNode &surface, int effect)
{
    const base::Rect lens(20, 20, 100, 100);
    render::GlassParams glass;
    glass.enabled = true;
    // Even a surface whose glass normally exempts itself must remain
    // composited when the power saver imposes an opaque replacement.
    glass.ignoresOpaqueBackdrop = true;
    surface.setBackgroundBlur(effect == 0 ? lens : base::Rect(), effect == 0 ? 12 : 0, glass);
    surface.setSubsurfaceBlur(effect == 1 ? lens : base::Rect(), effect == 1 ? 12 : 0, {}, glass);
    std::vector<render::BackdropItem> items;
    if (effect == 2) {
        render::BackdropItem item;
        item.rect = base::RectF(lens);
        item.radius = 12;
        items.push_back(item);
    }
    surface.setContentGlass(items, glass);
}

} // namespace

TEST_F(OverlayCandidateTest, FullscreenOwnEffectsRequireCompositionEvenWithMandatoryOpaqueBackdrop)
{
    const RestoreBackdropPolicy restore;
    auto *surface = addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    surface->setPrefersMediaOverlay(true);
    for (const bool saver : {false, true}) {
        SCOPED_TRACE(saver);
        render::setOpaqueBackdrop(saver ? std::optional(render::Color {0.5f, 0.5f, 0.5f, 1})
                                       : std::nullopt, saver);
        ASSERT_EQ(propose().primary.node.get(), surface);
        for (int effect = 0; effect < 3; ++effect) {
            SCOPED_TRACE(effect);
            setOwnEffect(*surface, effect);
            if (saver) {
                EXPECT_FALSE(surface->readsBackgroundBlur());
                EXPECT_FALSE(surface->readsSubsurfaceBlur());
                EXPECT_FALSE(surface->readsContentGlass());
            }
            // Neither primary nor fallback overlay may lose the own effect.
            EXPECT_TRUE(propose().isEmpty());
            setOwnEffect(*surface, -1);
            EXPECT_EQ(propose().primary.node.get(), surface);
        }
    }
}

TEST_F(OverlayCandidateTest, OverlayOwnEffectsRemainCompositedWithoutBlockingDisjointPlainSurface)
{
    const RestoreBackdropPolicy restore;
    auto *plain = addSurface(m_scene.root(), {100, 100, 240, 200});
    auto *effectSurface = addSurface(m_scene.root(), {1400, 500, 240, 200});
    effectSurface->setPrefersMediaOverlay(true);
    for (const bool saver : {false, true}) {
        SCOPED_TRACE(saver);
        render::setOpaqueBackdrop(saver ? std::optional(render::Color {0.5f, 0.5f, 0.5f, 1})
                                       : std::nullopt, saver);
        ASSERT_EQ(propose().overlays.size(), 2u);
        for (int effect = 0; effect < 3; ++effect) {
            SCOPED_TRACE(effect);
            setOwnEffect(*effectSurface, effect);
            if (saver) {
                EXPECT_FALSE(effectSurface->readsBackgroundBlur());
                EXPECT_FALSE(effectSurface->readsSubsurfaceBlur());
                EXPECT_FALSE(effectSurface->readsContentGlass());
            }
            const auto plan = propose();
            EXPECT_FALSE(plan.hasDirectScanout());
            ASSERT_EQ(plan.overlays.size(), 1u);
            EXPECT_EQ(plan.overlays.front().node.get(), plain);
            setOwnEffect(*effectSurface, -1);
            EXPECT_EQ(propose().overlays.size(), 2u);
        }
    }
}

TEST_F(OverlayCandidateTest, ATranslucentFullscreenSurfaceIsNotScannedOut)
{
    addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize), /*opaque=*/false);

    EXPECT_TRUE(propose().isEmpty());
}

TEST_F(OverlayCandidateTest, AFadedSurfaceIsNotScannedOut)
{
    scene::SurfaceNode *surface = addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));
    surface->setAlpha(0.5f);

    EXPECT_TRUE(propose().isEmpty());
}

TEST_F(OverlayCandidateTest, AScaledSurfaceIsNotScannedOut)
{
    auto *node = static_cast<scene::SurfaceNode *>(
            m_scene.root()->addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry(base::Rect(base::Point(0, 0), kOutputSize));
    node->setTexture(std::make_shared<TestTexture>(kOutputSize));
    node->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(960, 540)));
    node->setOpaque(true);

    EXPECT_FALSE(propose().hasDirectScanout());
    EXPECT_TRUE(propose().overlays.empty());
}

TEST_F(OverlayCandidateTest, ASurfaceClippedByTheOutputIsNotScannedOut)
{
    addSurface(m_scene.root(), base::Rect(base::Point(-10, 0), kOutputSize));

    const scene::OverlayPlan plan = propose();
    EXPECT_FALSE(plan.hasDirectScanout());
    EXPECT_TRUE(plan.overlays.empty());
}

TEST_F(OverlayCandidateTest, ASurfaceWithoutADmaBufIsNotScannedOut)
{
    scene::SurfaceNode *surface = addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));
    surface->setScanoutBuffer(nullptr);

    EXPECT_FALSE(propose().hasDirectScanout());
}

TEST_F(OverlayCandidateTest, AHiddenSurfaceIsNotProposed)
{
    scene::SurfaceNode *surface = addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));
    surface->setVisible(false);

    EXPECT_TRUE(propose().isEmpty());
}

TEST_F(OverlayCandidateTest, ContentAboveTheFullscreenSurfaceBlocksDirectScanout)
{
    addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));
    auto *overlayColor = static_cast<scene::ColorNode *>(m_scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {1.0f, 0.0f, 0.0f, 1.0f})));
    overlayColor->setGeometry(base::Rect(100, 100, 64, 64));

    EXPECT_FALSE(propose().hasDirectScanout());
}

TEST_F(OverlayCandidateTest, AnUnoccludedSurfaceGoesOnAnOverlayPlane)
{
    auto *backdrop = static_cast<scene::ColorNode *>(m_scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {0.0f, 0.0f, 0.0f, 1.0f})));
    backdrop->setGeometry(base::Rect(base::Point(0, 0), kOutputSize));
    scene::SurfaceNode *video = addSurface(m_scene.root(), base::Rect(200, 200, 640, 480));

    const scene::OverlayPlan plan = propose();

    EXPECT_FALSE(plan.hasDirectScanout());
    ASSERT_EQ(plan.overlays.size(), 1u);
    EXPECT_EQ(plan.overlays[0].node.get(), video);
    EXPECT_EQ(plan.overlays[0].zOrder, 1);
    EXPECT_EQ(plan.overlays[0].displayRect, base::Rect(200, 200, 640, 480));
}

TEST_F(OverlayCandidateTest, AnOccludedSurfaceStaysComposited)
{
    scene::SurfaceNode *lower = addSurface(m_scene.root(), base::Rect(200, 200, 640, 480));
    auto *above = static_cast<scene::ColorNode *>(m_scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {1.0f, 1.0f, 1.0f, 0.5f})));
    above->setGeometry(base::Rect(400, 400, 100, 100));

    const scene::OverlayPlan plan = propose();

    for (const scene::OverlayCandidate &candidate : plan.overlays)
        EXPECT_NE(candidate.node.get(), lower);
}

TEST_F(OverlayCandidateTest, OverlaysAreCappedAtTheAvailablePlaneCount)
{
    addSurface(m_scene.root(), base::Rect(0, 0, 100, 100));
    addSurface(m_scene.root(), base::Rect(200, 0, 100, 100));
    addSurface(m_scene.root(), base::Rect(400, 0, 100, 100));

    EXPECT_EQ(propose(/*maxOverlays=*/1).overlays.size(), 1u);
    EXPECT_EQ(propose(/*maxOverlays=*/3).overlays.size(), 3u);
    EXPECT_TRUE(propose(/*maxOverlays=*/0).overlays.empty());
}

TEST_F(OverlayCandidateTest, MediaHintOnlyRanksAlreadyEligiblePlanesAndPreservesStacking)
{
    auto *video = addSurface(m_scene.root(), {0, 0, 100, 100});
    auto *game = addSurface(m_scene.root(), {200, 0, 100, 100});
    auto *ordinary = addSurface(m_scene.root(), {400, 0, 100, 100});
    auto only = propose(1);
    ASSERT_EQ(only.overlays.size(), 1u);
    EXPECT_EQ(only.overlays[0].node.get(), ordinary);
    video->setPrefersMediaOverlay(true);
    only = propose(1);
    ASSERT_EQ(only.overlays.size(), 1u);
    EXPECT_EQ(only.overlays[0].node.get(), video);
    game->setPrefersMediaOverlay(true);
    only = propose(1);
    ASSERT_EQ(only.overlays.size(), 1u);
    EXPECT_EQ(only.overlays[0].node.get(), game); // Existing topmost order breaks ties.
    auto both = propose(2);
    ASSERT_EQ(both.overlays.size(), 2u);
    EXPECT_EQ(both.overlays[0].node.get(), video);
    EXPECT_EQ(both.overlays[0].zOrder, 1);
    EXPECT_EQ(both.overlays[1].node.get(), game);
    EXPECT_EQ(both.overlays[1].zOrder, 2);
    auto all = propose(3);
    ASSERT_EQ(all.overlays.size(), 3u);
    EXPECT_EQ(all.overlays[0].node.get(), video);
    EXPECT_EQ(all.overlays[1].node.get(), game);
    EXPECT_EQ(all.overlays[2].node.get(), ordinary);
    EXPECT_EQ(all.overlays[2].zOrder, 3);
}

TEST_F(OverlayCandidateTest, MediaPreferenceKeepsIndependentOutputRoundingAndOcclusion)
{
    const base::Rect view(-101, 11, 200, 100);
    auto *video = addSurface(m_scene.root(), {-100, 12, 20, 10});
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(30, 15)));
    auto *ordinary = addSurface(m_scene.root(), {-20, 12, 40, 20});
    ordinary->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(60, 30)));
    const auto proposeHere = [&] {
        return scene::proposeOverlays(*m_scene.root(), {300, 150}, 1, 1.5, view);
    };
    auto plan = proposeHere();
    ASSERT_EQ(plan.overlays.size(), 1u);
    EXPECT_EQ(plan.overlays.front().node.get(), ordinary);

    video->setPrefersMediaOverlay(true);
    plan = proposeHere();
    ASSERT_EQ(plan.overlays.size(), 1u);
    EXPECT_EQ(plan.overlays.front().node.get(), video);
    EXPECT_EQ(plan.overlays.front().displayRect, base::Rect(2, 2, 30, 15));

    // Media preference cannot bypass the neighbour touching the last native
    // pixel after raster rounding at this output's nonzero origin.
    addSurface(m_scene.root(), {-80, 12, 2, 10}, false);
    plan = proposeHere();
    ASSERT_EQ(plan.overlays.size(), 1u);
    EXPECT_EQ(plan.overlays.front().node.get(), ordinary);
}

TEST_F(OverlayCandidateTest, MediaHintCannotBypassOverlapBlurShapeAlphaOrImportRequirements)
{
    auto *video = addSurface(m_scene.root(), {0, 0, 640, 480});
    video->setPrefersMediaOverlay(true);
    auto *ordinary = addSurface(m_scene.root(), {1200, 100, 300, 200});
    auto *popup = addSurface(m_scene.root(), {450, 400, 100, 100}, false);
    const auto expectOrdinary = [&] {
        const auto plan = propose(1);
        ASSERT_EQ(plan.overlays.size(), 1u);
        EXPECT_EQ(plan.overlays[0].node.get(), ordinary);
    };
    expectOrdinary();
    popup->setGeometry({660, 100, 100, 100});
    popup->setBackgroundBlur({0, 0, 100, 100}, 12);
    expectOrdinary(); // Disjoint pixels, but backdrop halo reads them.
    popup->setVisible(false);
    video->setContentShape(base::Region(base::Rect(0, 0, 620, 480)));
    expectOrdinary();
    video->setContentShape(std::nullopt);
    video->setAlpha(0.5f);
    expectOrdinary();
    video->setAlpha(1.0f);
    video->setScanoutBuffer(nullptr);
    expectOrdinary();
}

TEST_F(OverlayCandidateTest, OverlaysAreProposedInAscendingZOrder)
{
    scene::SurfaceNode *lower = addSurface(m_scene.root(), base::Rect(0, 0, 100, 100));
    scene::SurfaceNode *upper = addSurface(m_scene.root(), base::Rect(200, 0, 100, 100));

    const scene::OverlayPlan plan = propose();

    ASSERT_EQ(plan.overlays.size(), 2u);
    EXPECT_EQ(plan.overlays[0].node.get(), lower);
    EXPECT_EQ(plan.overlays[0].zOrder, 1);
    EXPECT_EQ(plan.overlays[1].node.get(), upper);
    EXPECT_EQ(plan.overlays[1].zOrder, 2);
}

TEST_F(OverlayCandidateTest, AnAnimationOverTheSceneBlocksEveryPlane)
{
    auto *animation = static_cast<scene::WindowAnimation *>(
            m_scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
    animation->setGeometry(base::Rect(base::Point(0, 0), kOutputSize));
    addSurface(animation, base::Rect(base::Point(0, 0), kOutputSize));

    EXPECT_TRUE(propose().isEmpty());
}

TEST_F(OverlayCandidateTest, ScanoutIsGivenUpAndTakenBackAsTheSceneChanges)
{
    scene::SurfaceNode *surface = addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));
    ASSERT_TRUE(propose().hasDirectScanout());

    auto *notification = static_cast<scene::ColorNode *>(m_scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {1.0f, 1.0f, 1.0f, 1.0f})));
    notification->setGeometry(base::Rect(0, 0, 300, 80));
    EXPECT_FALSE(propose().hasDirectScanout());

    m_scene.root()->removeChild(notification);
    const scene::OverlayPlan plan = propose();
    ASSERT_TRUE(plan.hasDirectScanout());
    EXPECT_EQ(plan.primary.node.get(), surface);
}

TEST_F(OverlayCandidateTest, PromotedContentIsSkippedByComposition)
{
    scene::SurfaceNode *surface = addSurface(m_scene.root(), base::Rect(base::Point(0, 0), kOutputSize));

    EXPECT_FALSE(surface->isPromotedToOverlay());
    surface->setPromotedToOverlay(true);
    EXPECT_TRUE(surface->isPromotedToOverlay());
}

TEST_F(OverlayCandidateTest, BackgroundBlurKeepsUnderlyingSurfacesInComposition)
{
    addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    auto *popup = addSurface(m_scene.root(), {100, 100, 200, 100}, false);
    popup->setBackgroundBlur({0, 0, 200, 100}, 12);
    auto plan = propose();
    EXPECT_FALSE(plan.hasDirectScanout());
    EXPECT_TRUE(plan.overlays.empty());
    popup->setVisible(false);
    EXPECT_TRUE(propose().hasDirectScanout());
}

TEST_F(OverlayCandidateTest, OpaqueBackdropBlurDoesNotBlockOverlaysUnlessExempt)
{
    auto *video = addSurface(m_scene.root(), {0, 0, 640, 480});
    auto *window = addSurface(m_scene.root(), {660, 100, 300, 200}, false);
    window->setBackgroundBlur({0, 0, 300, 200}, 12);
    EXPECT_TRUE(propose().overlays.empty());

    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1});
    const auto opaquePlan = propose();
    ASSERT_EQ(opaquePlan.overlays.size(), 1u);
    EXPECT_EQ(opaquePlan.overlays[0].node.get(), video);

    render::GlassParams dock;
    dock.enabled = true;
    dock.ignoresOpaqueBackdrop = true;
    window->setBackgroundBlur({0, 0, 300, 200}, 12, dock);
    EXPECT_TRUE(propose().overlays.empty());
    render::setOpaqueBackdrop(std::nullopt);
}

TEST_F(OverlayCandidateTest, DisjointBackgroundBlurDoesNotBlockUnrelatedOverlay)
{
    auto *video = addSurface(m_scene.root(), {100, 60, 640, 360});
    auto *dock = addSurface(m_scene.root(), {0, 920, 1920, 160}, false);
    render::GlassParams glass;
    glass.enabled = true;
    glass.ignoresOpaqueBackdrop = true;
    dock->setBackgroundBlur({400, 80, 1120, 72}, 20, glass);

    const auto farPlan = propose();
    ASSERT_EQ(farPlan.overlays.size(), 1u);
    EXPECT_EQ(farPlan.overlays[0].node.get(), video);

    video->setGeometry({400, 560, 640, 360});
    EXPECT_TRUE(propose().overlays.empty());
}

} // namespace cutefish

namespace cutefish {
TEST_F(OverlayCandidateTest, CroppingAndRotationFallBackAndResetRestoresPromotion)
{
    auto *surface = addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    EXPECT_TRUE(propose().primary.isValid());
    surface->setTextureMapping(base::AffineTransform(0.5, 0, 0, 0.5, 0.25, 0.25));
    EXPECT_FALSE(propose().primary.isValid());
    EXPECT_TRUE(propose().overlays.empty());
    surface->setTextureMapping(base::AffineTransform(0, -1, 1, 0, 0, 1));
    EXPECT_FALSE(propose().primary.isValid());
    surface->setTextureMapping({});
    EXPECT_TRUE(propose().primary.isValid());
}

TEST_F(OverlayCandidateTest, OutputScaleFallsBackAndResetRestoresPromotion)
{
    addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    for (double scale : {1.0, 1.25, 1.5, 1.75, 2.0, 1.0}) {
        const auto plan = scene::proposeOverlays(*m_scene.root(), kOutputSize, 2, scale);
        EXPECT_EQ(plan.hasDirectScanout(), scale == 1);
        EXPECT_TRUE(plan.overlays.empty());
    }
}

TEST_F(OverlayCandidateTest, AFullscreenBufferOfTheModeSizeScansOutAtAFractionalScale)
{
    const base::Size pixels(2160, 1440);
    const base::Rect logical(base::Point(), base::Size(1440, 960));
    m_scene.setSize(logical.size());
    scene::SurfaceNode *surface = addSurface(m_scene.root(), logical);
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(pixels));

    const scene::OverlayPlan plan = scene::proposeOverlays(*m_scene.root(), pixels, 2, 1.5);
    ASSERT_TRUE(plan.hasDirectScanout());
    EXPECT_EQ(plan.primary.displayRect, base::Rect(base::Point(), pixels));
    EXPECT_EQ(plan.primary.sourceRect, base::Rect(base::Point(), pixels));
    EXPECT_TRUE(plan.overlays.empty());

    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(logical.size()));
    EXPECT_FALSE(scene::proposeOverlays(*m_scene.root(), pixels, 2, 1.5).hasDirectScanout());

    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(pixels));
    surface->setGeometry(base::Rect(base::Point(0, 0), base::Size(1440, 900)));
    const scene::OverlayPlan partial = scene::proposeOverlays(*m_scene.root(), pixels, 2, 1.5);
    EXPECT_FALSE(partial.hasDirectScanout());
    EXPECT_TRUE(partial.overlays.empty());

    // 1920x1200 at 175% has a clipped final logical pixel. Scene classification
    // still recognizes the fullscreen native-sized attachment; the display
    // route separately refuses direct promotion on this non-exact projection.
    const base::Size clippedPixels(1920, 1200);
    const base::Rect clippedLogical(0, 0, 1098, 686);
    m_scene.setSize(clippedLogical.size());
    surface->setGeometry(clippedLogical);
    surface->setTexture(std::make_shared<TestTexture>(clippedPixels));
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(clippedPixels));
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), clippedPixels, 2, 1.75).hasDirectScanout());
}

TEST_F(OverlayCandidateTest, WindowVisualEffectsBlockOnlyTheirSubtreeAndRestoreEligibility)
{
    auto animation = std::make_unique<scene::WindowAnimation>();
    auto *root = animation.get();
    root->setGeometry({base::Point(), kOutputSize});
    root->finish();
    auto visual = std::make_unique<scene::WindowVisualNode>();
    auto *body = visual.get();
    scene::WindowVisualState state;
    state.shape = {{base::Point(), kOutputSize}, 14};
    state.clipContent = state.drawOutline = true;
    body->setState(state);
    auto *surface = addSurface(body, {base::Point(), kOutputSize});
    root->addChild(std::move(visual));
    m_scene.root()->addChild(std::move(animation));
    EXPECT_FALSE(propose().hasDirectScanout());
    EXPECT_TRUE(propose().overlays.empty());
    auto *other = addSurface(m_scene.root(), {40, 40, 200, 100});
    ASSERT_EQ(propose().overlays.size(), 1u);
    EXPECT_EQ(propose().overlays.front().node.get(), other);
    other->setVisible(false);
    state.clipContent = state.drawOutline = false;
    state.shape.radius = 0;
    body->setState(state);
    EXPECT_EQ(propose().primary.node.get(), surface);
}

} // namespace cutefish

namespace cutefish {
TEST_F(OverlayCandidateTest, AnimationBelowFullscreenMustAdvanceThroughComposition)
{
    auto *animation = m_scene.root()->addChild(std::make_unique<scene::WindowAnimation>());
    animation->setGeometry({0, 0, 100, 100});
    addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    EXPECT_TRUE(propose().isEmpty());
    static_cast<scene::WindowAnimation *>(animation)->finish();
    EXPECT_TRUE(propose().hasDirectScanout());
}

TEST_F(OverlayCandidateTest, ATranslucentWindowIsComposited)
{
    auto *animation = static_cast<scene::WindowAnimation *>(
            m_scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
    animation->setGeometry({base::Point(), kOutputSize});
    animation->finish();
    scene::SurfaceNode *surface = addSurface(animation, {base::Point(), kOutputSize});
    ASSERT_EQ(propose().primary.node.get(), surface);
    animation->setOpacity(0);
    EXPECT_TRUE(propose().isEmpty());
    animation->setOpacity(1);
    EXPECT_EQ(propose().primary.node.get(), surface);
}
} // namespace cutefish

namespace cutefish {
TEST_F(OverlayCandidateTest, AMinimizeOfAHiddenWindowStillNeedsComposition)
{
    addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    auto *animation = static_cast<scene::WindowAnimation *>(
            m_scene.root()->addChild(std::make_unique<scene::WindowAnimation>()));
    const base::Rect bounds(100, 100, 400, 300);
    animation->setGeometry(bounds);
    animation->finish();
    animation->setVisible(false);
    ASSERT_TRUE(propose().hasDirectScanout());
    animation->start(scene::WindowAnimation::Type::Minimize, bounds, {900, 1040, 48, 40});
    EXPECT_TRUE(propose().isEmpty());
    animation->finish();
    EXPECT_TRUE(propose().hasDirectScanout());
}
} // namespace cutefish

namespace cutefish {
TEST_F(OverlayCandidateTest, InvertedDmaBufRequiresComposition)
{
    auto *surface = addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    surface->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(kOutputSize, true));
    EXPECT_TRUE(propose().isEmpty());
}

TEST_F(OverlayCandidateTest, OpacityAboveOneCannotBeReproducedByScanout)
{
    auto *surface = addSurface(m_scene.root(), base::Rect(base::Point(), kOutputSize));
    surface->setAlpha(1.5f);
    EXPECT_TRUE(propose().isEmpty());
}

TEST_F(OverlayCandidateTest, AnOverlayIsPlacedInDevicePixelsAtIntegerAndFractionalScales)
{
    // Integer 2x HiDPI: 3840x2160 device pixels, 1920x1080 logical.
    const base::Size pixels2x(3840, 2160);
    const base::Size logical2x(1920, 1080);
    m_scene.setSize(logical2x);
    addSurface(m_scene.root(), base::Rect(base::Point(), logical2x));
    scene::SurfaceNode *top2x = addSurface(m_scene.root(), base::Rect(100, 50, 400, 300));
    top2x->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(800, 600)));

    const scene::OverlayPlan plan2x = scene::proposeOverlays(*m_scene.root(), pixels2x, 2, 2.0);
    EXPECT_FALSE(plan2x.hasDirectScanout());
    ASSERT_EQ(plan2x.overlays.size(), 1u);
    EXPECT_EQ(plan2x.overlays.front().node.get(), top2x);
    EXPECT_EQ(plan2x.overlays.front().displayRect, base::Rect(200, 100, 800, 600));
    EXPECT_EQ(plan2x.overlays.front().sourceRect, base::Rect(0, 0, 800, 600));

    // Fractional 5/3: a 2560x1664 mode is 1536x999 logical.
    const double fractionalScale = 200.0 / 120.0;
    const base::Size pixelsFractional(2560, 1664);
    const base::Size logicalFractional(1536, 999);
    m_scene.setSize(logicalFractional);
    top2x->setVisible(false);
    scene::SurfaceNode *bg =
            addSurface(m_scene.root(), base::Rect(base::Point(), logicalFractional));
    bg->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(logicalFractional));
    scene::SurfaceNode *video = addSurface(m_scene.root(), base::Rect(100, 50, 960, 540));
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(1600, 900)));

    const scene::OverlayPlan planFractional =
            scene::proposeOverlays(*m_scene.root(), pixelsFractional, 1, fractionalScale);
    EXPECT_FALSE(planFractional.hasDirectScanout());
    ASSERT_EQ(planFractional.overlays.size(), 1u);
    EXPECT_EQ(planFractional.overlays.front().node.get(), video);
    EXPECT_EQ(planFractional.overlays.front().displayRect, base::Rect(167, 83, 1600, 900));
    EXPECT_EQ(planFractional.overlays.front().sourceRect, base::Rect(0, 0, 1600, 900));

    // A buffer of the logical size would need scaling, which planes never do.
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(960, 540)));
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), pixelsFractional, 1, fractionalScale)
                        .overlays.empty());

    // 999 logical rows end at device row 1665, past the mode's 1664.
    video->setGeometry(base::Rect(0, 459, 960, 540));
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(1600, 900)));
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), pixelsFractional, 1, fractionalScale)
                        .overlays.empty());

    // A width whose scaled extent is not an integer (961 * 5/3 = 1601.67 -> 1602)
    // must keep the same device-pixel size regardless of logical origin, matching
    // EglRenderer::alignTextureDraw().
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(1602, 900)));
    for (const auto &[logicalX, expectedDeviceX] :
         std::initializer_list<std::pair<int, int>>{{100, 167}, {101, 168}}) {
        video->setGeometry(base::Rect(logicalX, 50, 961, 540));
        const scene::OverlayPlan plan =
                scene::proposeOverlays(*m_scene.root(), pixelsFractional, 1, fractionalScale);
        ASSERT_EQ(plan.overlays.size(), 1u);
        EXPECT_EQ(plan.overlays.front().node.get(), video);
        EXPECT_EQ(plan.overlays.front().displayRect, base::Rect(expectedDeviceX, 83, 1602, 900));
        EXPECT_EQ(plan.overlays.front().sourceRect, base::Rect(0, 0, 1602, 900));
    }
}

TEST_F(OverlayCandidateTest, ContentSharingAnEdgePixelAtAFractionalScaleKeepsTheSurfaceComposited)
{
    const double fractionalScale = 200.0 / 120.0;
    const base::Size pixelsFractional(2560, 1664);
    m_scene.setSize(base::Size(1536, 999));
    scene::SurfaceNode *video = addSurface(m_scene.root(), base::Rect(100, 50, 960, 540));
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(1600, 900)));
    auto *strip = static_cast<scene::ColorNode *>(m_scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {1.0f, 1.0f, 1.0f, 0.5f})));
    strip->setGeometry(base::Rect(100, 0, 960, 50));

    // The strip ends at device row 83.33, so composition draws it over row 83,
    // where the overlay would start.
    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), pixelsFractional, 1, fractionalScale)
                        .overlays.empty());

    // At 2x the strip ends exactly at row 100, where the overlay starts.
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(1920, 1080)));
    const scene::OverlayPlan plan2x =
            scene::proposeOverlays(*m_scene.root(), base::Size(3072, 1998), 1, 2.0);
    ASSERT_EQ(plan2x.overlays.size(), 1u);
    EXPECT_EQ(plan2x.overlays.front().displayRect, base::Rect(200, 100, 1920, 1080));
}

TEST_F(OverlayCandidateTest, ANativeDensitySurfaceReachingAnEdgePixelKeepsTheSurfaceComposited)
{
    // At 1.5, a surface at x 101 and 99 wide is drawn from round(151.5) = 152
    // for round(148.5) = 149 pixels, so it covers column 300, where an overlay
    // at x 200 starts.
    const base::Size pixels(2400, 1500);
    m_scene.setSize(base::Size(1600, 1000));
    scene::SurfaceNode *video = addSurface(m_scene.root(), base::Rect(200, 100, 400, 300));
    video->setScanoutBuffer(std::make_shared<TestScanoutBuffer>(base::Size(600, 450)));
    addSurface(m_scene.root(), base::Rect(101, 100, 99, 300), false);

    EXPECT_TRUE(scene::proposeOverlays(*m_scene.root(), pixels, 1, 1.5).overlays.empty());
}
} // namespace cutefish
