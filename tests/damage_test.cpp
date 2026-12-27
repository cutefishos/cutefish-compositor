// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "compositor/compositor.h"
#include "compositor/sub_surface.h"
#include "compositor/surface.h"
#include "fake_renderer.h"
#include "render/damage.h"
#include "scene/damage_tracker.h"
#include "scene/scene.h"
#include "scene/window_animation.h"
#include "shm_test_util.h"
#include "base/region.h"

using namespace cutefish;

namespace {

struct RestoreAdaptiveGlass {
    bool enabled = render::adaptiveGlassQuality();
    ~RestoreAdaptiveGlass() { render::setAdaptiveGlassQuality(enabled); }
};

} // namespace

TEST(Damage, AdaptiveGlassOnlyHalvesLargeFullDensityLenses)
{
    const RestoreAdaptiveGlass restore;
    render::GlassParams glass;
    glass.enabled = true;
    render::setAdaptiveGlassQuality(false);
    EXPECT_EQ(render::backdropQuality(glass, 1, {3840, 2160}), 1.0f);
    const auto original = render::backdropReach(glass, 1, {3840, 2160});
    render::setAdaptiveGlassQuality(true);
    EXPECT_EQ(render::backdropQuality(glass, 1), 1.0f);
    EXPECT_EQ(render::backdropQuality(glass, 1, {1000, 1000}), 1.0f);
    EXPECT_EQ(render::backdropQuality(glass, 1, {1001, 1000}), 0.5f);
    EXPECT_EQ(render::backdropQuality(glass, 1, {3840, 2160}), 0.5f);
    EXPECT_EQ(render::backdropQuality(glass, 1.25, base::SizeF(900, 900) * 1.25), 0.5f);
    const auto adaptive = render::backdropReach(glass, 1, {3840, 2160});
    EXPECT_GE(adaptive.shown, original.shown);
    EXPECT_GE(adaptive.read, original.read);

    glass.blurSigma = 8;
    EXPECT_EQ(render::backdropQuality(glass, 1, {3840, 2160}), 0.5f);
    EXPECT_FALSE(render::halvesLargeGlass(glass, 1, {3840, 2160}));
    glass.blurSigma = 12;
    EXPECT_EQ(render::backdropQuality(glass, 1, {3840, 2160}), 0.25f);
    glass.enabled = false;
    EXPECT_EQ(render::backdropQuality(glass, 1.25, {3840, 2160}),
              render::backdropQuality(glass, 1.25));
}

TEST(Damage, AdaptiveGlassReachCoversRoundedKernelOnEitherClippedAxis)
{
    const RestoreAdaptiveGlass restore;
    render::setAdaptiveGlassQuality(true);
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 3.1f;
    for (double scale : {1.0, 1.25}) {
        const auto reach = render::backdropReach(glass, scale, {1600, 1200});
        ASSERT_TRUE(render::halvesLargeGlass(glass, scale, {1600, 1200}));
        for (const base::Size size : {base::Size(1, 257), base::Size(5, 257),
                                       base::Size(257, 1), base::Size(511, 513)}) {
            const float sx = float(std::ceil(size.width() * 0.5)) / size.width();
            const float sy = float(std::ceil(size.height() * 0.5)) / size.height();
            const int kernel = render::backdropKernelReachAtQuality(glass, scale, std::max(sx, sy));
            const double actualRead = (2 * kernel + 3) / (std::min(sx, sy) * scale);
            EXPECT_GE(reach.read, int(std::ceil(actualRead))) << size.width() << "x" << size.height();
        }
    }
}

TEST(Damage, AdaptiveGlassUsesTheNominalLensInAllThreeBackdropPaths)
{
    const RestoreAdaptiveGlass restore;
    render::setAdaptiveGlassQuality(true);
    const base::Rect viewport(0, 0, 320, 320);
    const base::Rect lens(0, 0, 1200, 1000);
    const base::Rect change(160, 160, 1, 1);
    render::GlassParams glass;
    glass.enabled = true;
    glass.sampleReach = 40;
    glass.displacement = 0;
    render::BackdropItem item;
    item.rect = base::RectF(lens);
    item.glass = glass;
    item.glass->displacement = 30;
    const std::vector<render::BackdropItem> items {item};
    for (int path = 0; path < 3; ++path) {
        scene::Node root;
        auto *below = root.addChild(std::make_unique<scene::Node>());
        below->setGeometry(viewport);
        auto *surface = static_cast<scene::SurfaceNode *>(
                root.addChild(std::make_unique<scene::SurfaceNode>()));
        surface->setGeometry(lens);
        uint64_t owner = surface->damageId();
        if (path == 0) {
            surface->setBackgroundBlur(lens, 8, glass, {}, items);
        } else if (path == 1) {
            surface->setSubsurfaceBlur(lens, 8, {}, glass);
            owner = surface->subsurfaceBlurId();
        } else {
            surface->setContentGlass(items, glass);
            owner = surface->contentGlassId();
        }
        scene::DamageTracker tracker;
        tracker.update(root, viewport);
        const auto kept = [owner](uint64_t id) { return id == owner; };
        const auto nominal = base::SizeF(lens.size());
        const auto reach = path == 1 ? render::backdropReach(glass, 1, nominal)
                                     : render::backdropReach(glass, items, 1, nominal);
        (path == 2 ? static_cast<scene::Node *>(surface) : below)->notifyDamage(change);
        const auto damage = tracker.update(root, viewport);
        const base::Rect shown = change.adjusted(-reach.shown, -reach.shown,
                                                 reach.shown, reach.shown).intersected(viewport);
        EXPECT_EQ(damage, base::Region(shown)) << path;
        EXPECT_EQ(tracker.samples(kept), (std::vector<base::Rect> {
                change.adjusted(-reach.read, -reach.read, reach.read, reach.read)})) << path;
        EXPECT_EQ(tracker.keptBackdrops(kept),
                  (std::vector<render::KeptBackdrop> {{owner, change}})) << path;
    }
}

TEST(Damage, AdaptiveGlassIgnoresShapeAreaAndInvalidatesHistoryAcrossTierChanges)
{
    const RestoreAdaptiveGlass restore;
    render::setAdaptiveGlassQuality(true);
    scene::Node root;
    const base::Rect viewport(0, 0, 320, 320);
    auto *below = root.addChild(std::make_unique<scene::Node>());
    below->setGeometry(viewport);
    auto *surface = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    surface->setGeometry({0, 0, 1200, 1200});
    render::GlassParams glass;
    glass.enabled = true;
    glass.displacement = 0;
    ui::Path shape;
    shape.addEllipse({0, 0, 1200, 1200});
    surface->setBackgroundBlur({0, 0, 900, 900}, 8, glass, shape);
    scene::DamageTracker tracker;
    const auto kept = [surface](uint64_t id) { return id == surface->damageId(); };
    tracker.update(root, viewport);
    const base::Rect change(160, 160, 1, 1);
    below->notifyDamage(change);
    tracker.update(root, viewport);
    const auto ordinary = render::backdropReach(glass, 1);
    EXPECT_EQ(tracker.samples(kept), (std::vector<base::Rect> {
            change.adjusted(-ordinary.read, -ordinary.read, ordinary.read, ordinary.read)}));
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
    // No node/viewport size changed: the new scale crosses the area tier.
    EXPECT_TRUE(tracker.hasDamage(root, viewport, 1.25));
    EXPECT_EQ(tracker.update(root, viewport, 1.25), base::Region(viewport));
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{surface->damageId(), {}, true}}));
    EXPECT_FALSE(tracker.hasDamage(root, viewport, 1.25));
    const auto revision = render::backdropPolicyRevision();
    render::setAdaptiveGlassQuality(true);
    EXPECT_EQ(render::backdropPolicyRevision(), revision);
    render::setAdaptiveGlassQuality(false);
    EXPECT_NE(render::backdropPolicyRevision(), revision);
    EXPECT_EQ(tracker.update(root, viewport, 1.25), base::Region(viewport));
    EXPECT_FALSE(tracker.hasDamage(root, viewport, 1.25));
    render::setAdaptiveGlassQuality(true);
    EXPECT_EQ(tracker.update(root, viewport, 1.25), base::Region(viewport));
    EXPECT_EQ(tracker.update(root, viewport, 1.25), base::Region());
    surface->setBackgroundBlur({0, 0, 600, 600}, 8, glass, shape);
    EXPECT_FALSE(tracker.update(root, viewport, 1.25).isEmpty());
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{surface->damageId(), {}, true}}));
}

TEST(Damage, ChangingSiblingRangeInvalidatesAnUnconsumedProbe)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 160, 100);
    auto *a = root.addChild(std::make_unique<scene::Node>());
    auto *b = root.addChild(std::make_unique<scene::Node>());
    a->setGeometry({5, 5, 10, 10});
    b->setGeometry({40, 20, 10, 10});
    scene::DamageTracker tracker(true);
    tracker.setChildRange(0, 1);
    tracker.update(root, viewport);
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
    tracker.setChildRange(1, 2);
    EXPECT_EQ(tracker.update(root, viewport), base::Region(a->geometry()) + b->geometry());
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
}

TEST(Damage, OldNewRemovedAndRestoredCoverage)
{
    scene::Scene scene;
    const base::Rect viewport(0, 0, 400, 300);
    scene.setSize(viewport.size());
    auto *node = scene.root()->addChild(std::make_unique<scene::Node>());
    node->setGeometry({10, 20, 30, 40});
    scene::DamageTracker tracker;
    EXPECT_EQ(tracker.update(*scene.root(), viewport), base::Region(viewport));
    EXPECT_TRUE(tracker.update(*scene.root(), viewport).isEmpty());
    node->setGeometry({20, 30, 50, 60});
    EXPECT_EQ(tracker.update(*scene.root(), viewport),
              base::Region(base::Rect(10, 20, 30, 40)) + base::Rect(20, 30, 50, 60));
    node->setVisible(false);
    EXPECT_EQ(tracker.update(*scene.root(), viewport), base::Region(base::Rect(20, 30, 50, 60)));
    node->setVisible(true);
    EXPECT_EQ(tracker.update(*scene.root(), viewport), base::Region(base::Rect(20, 30, 50, 60)));
    auto owned = scene.root()->removeChild(node);
    EXPECT_EQ(tracker.update(*scene.root(), viewport), base::Region(base::Rect(20, 30, 50, 60)));
}

TEST(Damage, OutputsRetainIndependentContentHistory)
{
    scene::Node root;
    auto *node = root.addChild(std::make_unique<scene::Node>());
    node->setGeometry({90, 0, 30, 40});
    scene::DamageTracker left, right;
    const base::Rect a(0, 0, 100, 100), b(100, 0, 100, 100);
    left.update(root, a);
    right.update(root, b);
    node->notifyDamage(base::Rect(5, 2, 20, 3));
    EXPECT_EQ(left.update(root, a), base::Region(base::Rect(95, 2, 5, 3)));
    EXPECT_TRUE(left.update(root, a).isEmpty());
    EXPECT_EQ(right.update(root, b), base::Region(base::Rect(100, 2, 15, 3)));
    for (int i = 0; i < 40; ++i)
        node->notifyDamage(base::Rect(0, i, 1, 1));
    EXPECT_EQ(right.update(root, b), base::Region(base::Rect(100, 0, 20, 40)));
}

TEST(Damage, ParentMovementAndStackingDamageDescendants)
{
    scene::Node root;
    auto *parent = root.addChild(std::make_unique<scene::Node>());
    auto *child = parent->addChild(std::make_unique<scene::Node>());
    child->setGeometry({10, 20, 30, 40});
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 400, 300);
    tracker.update(root, viewport);
    parent->setPosition({5, 6});
    EXPECT_EQ(tracker.update(root, viewport),
              base::Region(base::Rect(10, 20, 30, 40)) + base::Rect(15, 26, 30, 40));
    root.addChild(std::make_unique<scene::Node>());
    tracker.update(root, viewport);
    root.raise(parent);
    EXPECT_EQ(tracker.update(root, viewport), base::Region(base::Rect(15, 26, 30, 40)));
}

TEST(Damage, BlurUsesCompleteSourcePixels)
{
    scene::Node root;
    auto *node = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry({20, 20, 50, 50});
    node->setBackgroundBlur({0, 0, 50, 50}, 12);
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 100, 100);
    tracker.update(root, viewport);
    node->notifyDamage(base::Rect(2, 2, 1, 1));
    const base::Region damage = tracker.update(root, viewport);
    EXPECT_EQ(damage, base::Region(base::Rect(22, 22, 1, 1)));
    const int halo = render::kBackdropBlurSupport + 2;
    const base::Rect sampled = base::Rect(20, 20, 50, 50).adjusted(-halo, -halo, halo, halo);
    EXPECT_EQ(render::coverSamples(damage.boundingRect(), tracker.samples()), sampled);
}

TEST(Damage, ABlurReadsOnlyWhatIsDrawnBeforeIt)
{
    scene::Node root;
    auto *below = root.addChild(std::make_unique<scene::Node>());
    below->setGeometry({500, 400, 10, 10});
    const auto addBlur = [&](const base::Rect &geometry) {
        auto *node = static_cast<scene::SurfaceNode *>(
                root.addChild(std::make_unique<scene::SurfaceNode>()));
        node->setGeometry(geometry);
        node->setBackgroundBlur({base::Point(), geometry.size()}, 12);
        return node;
    };
    const auto *first = addBlur({0, 0, 100, 40});
    const auto *second = addBlur({150, 0, 100, 40});
    auto *above = root.addChild(std::make_unique<scene::Node>());
    above->setGeometry({500, 400, 10, 10});
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 800, 600);
    tracker.update(root, viewport);
    const int halo = render::kBackdropBlurSupport + 2;
    const auto grown = [](const base::Rect &rect, int by) {
        return rect.adjusted(-by, -by, by, by);
    };
    const base::Rect firstSampled = grown({0, 0, 100, 40}, halo);
    const base::Rect secondSampled = grown({150, 0, 100, 40}, halo);
    const base::Rect firstBlurred(-1, -1, 102, 42), secondBlurred(149, -1, 102, 42);
    const auto [shown, read] = render::backdropReach({}, 1);
    EXPECT_EQ(tracker.samples(), (std::vector<base::Rect> {firstSampled, secondSampled}));
    const auto kept = [](uint64_t) {
        return true;
    };

    above->setPosition({10, 50});
    EXPECT_EQ(tracker.update(root, viewport),
              base::Region(base::Rect(500, 400, 10, 10)) + base::Rect(10, 50, 10, 10));
    EXPECT_TRUE(tracker.samples(kept).empty());
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{first->damageId()}, {second->damageId()}}));
    EXPECT_EQ(tracker.samples(), (std::vector<base::Rect> {firstSampled, secondSampled}));

    below->setPosition({10, 50});
    const base::Rect firstChanged(10, 50, 10, 10);
    const base::Rect firstRedone = grown(firstChanged, shown).intersected(firstBlurred);
    const base::Rect secondChanged = firstRedone.intersected(secondSampled);
    const base::Rect secondRedone = grown(secondChanged, shown).intersected(secondBlurred);
    EXPECT_EQ(tracker.update(root, viewport),
              (base::Region(base::Rect(500, 400, 10, 10)) + firstChanged + firstRedone + secondRedone)
                      .intersected(viewport));
    EXPECT_EQ(tracker.samples(kept),
              (std::vector<base::Rect> {grown(firstChanged, read).intersected(firstSampled),
                                        grown(secondChanged, read).intersected(secondSampled)}));
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{first->damageId(), firstChanged},
                                                  {second->damageId(), secondChanged}}));

    below->setPosition({600, 400});
    tracker.update(root, viewport);
    below->setPosition({300, 100});
    tracker.update(root, viewport);
    const base::Rect changed(300, 100, 10, 10);
    EXPECT_EQ(tracker.samples(kept),
              (std::vector<base::Rect> {grown(changed, read).intersected(secondSampled)}));
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{first->damageId()}, {second->damageId(), changed}}));
}

TEST(Damage, ABlurIsRedoneOnlyWhereItReadsTheChange)
{
    for (bool glassy : {false, true}) {
        scene::Node root;
        auto *node = static_cast<scene::SurfaceNode *>(
                root.addChild(std::make_unique<scene::SurfaceNode>()));
        node->setGeometry({100, 100, 600, 400});
        render::GlassParams glass;
        glass.enabled = glassy;
        node->setBackgroundBlur({0, 0, 600, 400}, 12, glass);
        auto *beside = root.addChild(std::make_unique<scene::Node>());
        root.lower(beside);
        beside->setGeometry({720, 300, 10, 10});
        const auto kept = [](uint64_t) {
            return true;
        };
        scene::DamageTracker tracker;
        const base::Rect viewport(0, 0, 1000, 800);
        tracker.update(root, viewport);
        beside->setPosition({720, 320});
        const int halo = render::kBackdropBlurSupport + 2;
        const base::Rect sampled = base::Rect(100, 100, 600, 400).adjusted(-halo, -halo, halo, halo);
        const auto [shown, read] = render::backdropReach(glass, 1);
        const base::Rect changed(720, 300, 10, 30);
        const base::Rect redone =
                changed.adjusted(-shown, -shown, shown, shown).intersected(base::Rect(99, 99, 602, 402));
        EXPECT_EQ(tracker.update(root, viewport),
                  base::Region(base::Rect(720, 300, 10, 10)) + base::Rect(720, 320, 10, 10) + redone)
                << "glass=" << glassy;
        EXPECT_EQ(tracker.samples(kept),
                  std::vector<base::Rect> {changed.adjusted(-read, -read, read, read).intersected(sampled)})
                << "glass=" << glassy;
        EXPECT_EQ(tracker.keptBackdrops(kept),
                  (std::vector<render::KeptBackdrop> {{node->damageId(), changed}}));
        EXPECT_EQ(tracker.samples(), std::vector<base::Rect> {sampled});
        EXPECT_TRUE(tracker.update(root, viewport).isEmpty());
        EXPECT_EQ(tracker.keptBackdrops(kept), (std::vector<render::KeptBackdrop> {{node->damageId()}}));
    }
}

TEST(Damage, ABlurRepaintsWhenWhatItReadsChangesOutOfSight)
{
    scene::Node root;
    auto *node = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry({100, 100, 50, 50});
    node->setBackgroundBlur({0, 0, 50, 50}, 12);
    bool changed = false;
    const auto backdropChanged = [&](uint64_t, const base::Rect &sampled) {
        return changed ? sampled : base::Rect();
    };
    const auto kept = [](uint64_t) {
        return true;
    };
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 400, 400);
    tracker.update(root, viewport, 1, 0, backdropChanged);
    EXPECT_TRUE(tracker.update(root, viewport, 1, 0, backdropChanged).isEmpty());
    EXPECT_TRUE(tracker.samples(kept).empty());
    changed = true;
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.update(root, viewport, 1, 0, backdropChanged),
              base::Region(base::Rect(99, 99, 52, 52)));
    EXPECT_EQ(tracker.samples(kept),
              (std::vector<base::Rect> {base::Rect(100, 100, 50, 50).adjusted(-halo, -halo, halo, halo)}));
}

TEST(Damage, ABlurRedoneInPartOutOfSightRepaintsOnlyThatPart)
{
    scene::Node root;
    auto *node = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry({100, 100, 600, 400});
    node->setBackgroundBlur({0, 0, 600, 400}, 12);
    base::Rect outside;
    const auto backdropChanged = [&](uint64_t owner, const base::Rect &) {
        EXPECT_EQ(owner, node->damageId());
        return outside;
    };
    const auto kept = [](uint64_t) {
        return true;
    };
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 1000, 800);
    tracker.update(root, viewport, 1, 0, backdropChanged);
    EXPECT_TRUE(tracker.update(root, viewport, 1, 0, backdropChanged).isEmpty());
    outside = base::Rect(720, 300, 100, 200);
    const auto [shown, read] = render::backdropReach({}, 1);
    const base::Rect changed(720, 300, 72, 200);
    EXPECT_EQ(tracker.update(root, viewport, 1, 0, backdropChanged),
              base::Region(changed.adjusted(-shown, -shown, shown, shown)
                                   .intersected(base::Rect(99, 99, 602, 402))));
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.samples(kept),
              std::vector<base::Rect> {changed.adjusted(-read, -read, read, read).intersected(
                      base::Rect(100, 100, 600, 400).adjusted(-halo, -halo, halo, halo))});
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{node->damageId(), changed}}));
}

TEST(Damage, ABlurDrawnAgainWholeReadsEverythingAgain)
{
    class Retained : public scene::Node
    {
    public:
        bool redraws = false;

        bool redrawsSubtree(const base::Rect &, double) const override { return redraws; }
    };

    scene::Node root;
    auto *retained = static_cast<Retained *>(root.addChild(std::make_unique<Retained>()));
    auto *node = static_cast<scene::SurfaceNode *>(
            retained->addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry({100, 100, 50, 50});
    node->setBackgroundBlur({0, 0, 50, 50}, 12);
    const auto kept = [](uint64_t) {
        return true;
    };
    scene::DamageTracker tracker, inner;
    const base::Rect viewport(0, 0, 400, 400);
    tracker.update(root, viewport);
    inner.update(*retained, viewport);
    EXPECT_TRUE(tracker.update(root, viewport).isEmpty());
    retained->redraws = true;
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.update(root, viewport), base::Region(base::Rect(99, 99, 52, 52)));
    EXPECT_EQ(tracker.samples(kept),
              (std::vector<base::Rect> {base::Rect(100, 100, 50, 50).adjusted(-halo, -halo, halo, halo)}));
    EXPECT_TRUE(inner.update(*retained, viewport).isEmpty());
}

TEST(Damage, OpaqueBackdropSkipsBlurDamageUnlessExempt)
{
    scene::Node root;
    auto *below = root.addChild(std::make_unique<scene::Node>());
    below->setGeometry({20, 20, 10, 10});
    auto *plain = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    plain->setGeometry({0, 0, 100, 100});
    plain->setBackgroundBlur({0, 0, 100, 100}, 12);
    auto *exempt = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    exempt->setGeometry({300, 0, 100, 100});
    render::GlassParams dock;
    dock.enabled = true;
    dock.ignoresOpaqueBackdrop = true;
    dock.blurSigma = 30.0f;
    dock.displacement = 0;
    dock.chroma = 0;
    exempt->setBackgroundBlur({0, 0, 100, 100}, 12, dock);

    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1});
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 500, 300);
    tracker.update(root, viewport);
    const auto kept = [](uint64_t) {
        return true;
    };
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.samples(),
              (std::vector<base::Rect> {base::Rect(300, 0, 100, 100).adjusted(-halo, -halo, halo, halo)}));

    below->setPosition({30, 20});
    EXPECT_EQ(tracker.update(root, viewport),
              base::Region(base::Rect(20, 20, 10, 10)) + base::Rect(30, 20, 10, 10));
    EXPECT_TRUE(tracker.samples(kept).empty());
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{exempt->damageId()}}));

    below->setPosition({320, 20});
    const base::Region exemptDamage = tracker.update(root, viewport);
    EXPECT_TRUE(exemptDamage.intersects(base::Rect(300, 0, 100, 100)));
    EXPECT_FALSE(tracker.samples(kept).empty());
    render::setOpaqueBackdrop(std::nullopt);
}

TEST(Damage, ChangingBackdropPrecedenceInvalidatesACachedEmptyFrame)
{
    scene::Node root;
    auto *surface = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    const base::Rect viewport(0, 0, 80, 80);
    surface->setGeometry(viewport);
    render::GlassParams exempt;
    exempt.ignoresOpaqueBackdrop = true;
    surface->setBackgroundBlur(viewport, 8, exempt);
    const render::Color color {0.9f, 0.9f, 0.9f, 1};
    render::setOpaqueBackdrop(color);
    scene::DamageTracker tracker;
    tracker.update(root, viewport);
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
    render::setOpaqueBackdrop(color, true);
    EXPECT_TRUE(tracker.hasDamage(root, viewport));
    EXPECT_EQ(tracker.update(root, viewport), base::Region(viewport));
    EXPECT_TRUE(tracker.samples().empty());
    render::setOpaqueBackdrop(color);
    EXPECT_EQ(tracker.update(root, viewport), base::Region(viewport));
    EXPECT_FALSE(tracker.samples().empty());
    render::setOpaqueBackdrop(std::nullopt);
}

TEST(Damage, AWindowCoveringTheViewportHidesTheDamageAndBlursBelowIt)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 400, 300);
    auto *below = static_cast<scene::WindowAnimation *>(
            root.addChild(std::make_unique<scene::WindowAnimation>()));
    below->finish();
    auto *blurred = static_cast<scene::SurfaceNode *>(
            below->addChild(std::make_unique<scene::SurfaceNode>()));
    blurred->setGeometry({50, 50, 100, 100});
    blurred->setBackgroundBlur({0, 0, 100, 100}, 12);
    auto *cover = static_cast<scene::WindowAnimation *>(
            root.addChild(std::make_unique<scene::WindowAnimation>()));
    cover->finish();
    auto *background = static_cast<scene::SurfaceNode *>(
            cover->addChild(std::make_unique<scene::SurfaceNode>()));
    background->setGeometry(viewport);
    background->setOpaque(true);
    testsupport::FakeRenderer renderer;
    const std::vector<uint8_t> pixels(400 * 300 * 4, 255);
    background->setTexture(renderer.createTexture({400, 300}, pixels.data(), 400 * 4,
                                                  render::PixelFormat::Rgba8888));
    auto *video = static_cast<scene::SurfaceNode *>(
            background->addChild(std::make_unique<scene::SurfaceNode>()));
    video->setGeometry({0, 40, 400, 200});
    scene::DamageTracker tracker;
    tracker.update(root, viewport);
    EXPECT_TRUE(tracker.samples().empty());

    video->notifyDamage(base::Rect(0, 0, 400, 200));
    EXPECT_EQ(tracker.update(root, viewport), base::Region(base::Rect(0, 40, 400, 200)));
    EXPECT_TRUE(tracker.samples().empty());

    blurred->notifyDamage(base::Rect(0, 0, 10, 10));
    EXPECT_TRUE(tracker.update(root, viewport).isEmpty());

    background->setOpaque(false);
    EXPECT_EQ(tracker.update(root, viewport), base::Region(viewport));
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.samples(),
              (std::vector<base::Rect> {base::Rect(50, 50, 100, 100).adjusted(-halo, -halo, halo, halo)}));
}

TEST(Damage, BackdropReachFollowsGlassSigma)
{
    render::GlassParams dock;
    dock.enabled = true;
    dock.blurSigma = 30.0f;
    dock.displacement = 0;
    dock.chroma = 0;
    const auto dockReach = render::backdropReach(dock, 1);
    EXPECT_LT(dockReach.shown, 200);
    EXPECT_LT(dockReach.read, 300);

    render::GlassParams lightGlass;
    lightGlass.enabled = true;
    lightGlass.blurSigma = 1.2f;
    lightGlass.displacement = 0;
    lightGlass.chroma = 0;
    const auto lightReach = render::backdropReach(lightGlass, 1);
    EXPECT_LT(lightReach.shown, 20);
    EXPECT_LT(lightReach.read, 25);
}

TEST(Damage, AReflectingRimShowsAChangeAcrossTheGlass)
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.displacement = 0;
    glass.chroma = 0;
    glass.rim = 1;
    const auto line = render::backdropReach(glass, 1);
    glass.rimStyle = render::GlassRim::Reflection;
    const auto reflection = render::backdropReach(glass, 1);
    EXPECT_GE(reflection.shown, render::kRimReflectionReach);
    EXPECT_EQ(line.shown + render::kRimReflectionReach, reflection.shown);
    EXPECT_EQ(line.read, reflection.read);
    // Unlit, it reflects nothing.
    glass.rim = 0;
    EXPECT_EQ(line.shown, render::backdropReach(glass, 1).shown);
}

TEST(Damage, PartialSurfaceBlurSamplesOnlyItsBlurRect)
{
    scene::Node root;
    auto *video = root.addChild(std::make_unique<scene::Node>());
    video->setGeometry({600, 100, 200, 150});
    auto *overlay = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    overlay->setGeometry({0, 0, 1200, 800});
    overlay->setBackgroundBlur({0, 0, 200, 800}, 12);

    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 1200, 800);
    tracker.update(root, viewport);
    const auto kept = [](uint64_t) {
        return true;
    };
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.samples(),
              (std::vector<base::Rect> {base::Rect(0, 0, 200, 800).adjusted(-halo, -halo, halo, halo)}));

    video->setPosition({610, 100});
    const base::Region damage = tracker.update(root, viewport);
    EXPECT_EQ(damage, base::Region(base::Rect(600, 100, 200, 150)) + base::Rect(610, 100, 200, 150));
    EXPECT_TRUE(tracker.samples(kept).empty());
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{overlay->damageId()}}));
}

TEST(Damage, AFullRepaintStaysOnTheOutputsItDrawsOn)
{
    class Filter : public scene::Node
    {
    public:
        bool requiresFullRepaint() const override { return true; }
    };

    scene::Node root;
    auto *node = root.addChild(std::make_unique<Filter>());
    node->setGeometry({10, 10, 50, 50});
    scene::DamageTracker left, right;
    const base::Rect a(0, 0, 100, 100), b(100, 0, 100, 100);
    left.update(root, a);
    right.update(root, b);
    node->notifyDamage(base::Rect(0, 0, 1, 1));
    EXPECT_EQ(left.update(root, a), base::Region(a));
    EXPECT_TRUE(right.update(root, b).isEmpty());
    node->setPosition({80, 10});
    EXPECT_EQ(left.update(root, a), base::Region(a));
    EXPECT_EQ(right.update(root, b), base::Region(b));
}

TEST(Damage, RepaintCoversEveryBlurItReaches)
{
    const render::OutputRenderContext context {"test", base::Rect(100, 0, 200, 100), base::Size(400, 200),
                                               2};
    const base::Size size(400, 200);
    const std::vector<base::Rect> samples {base::Rect(110, 10, 20, 20), base::Rect(125, 25, 20, 20),
                                      base::Rect(250, 60, 10, 10)};
    EXPECT_EQ(render::coverSamples(base::Rect(300, 0, 10, 10), samples, context, size),
              base::Rect(300, 0, 10, 10));
    EXPECT_TRUE(render::coverSamples(base::Rect(), samples, context, size).isEmpty());
    EXPECT_EQ(render::coverSamples(base::Rect(0, 0, 30, 30), samples, context, size),
              base::Rect(0, 0, 90, 90));
    EXPECT_EQ(render::coverSamples(base::Rect(0, 0, 100, 100), samples, context, size),
              base::Rect(0, 0, 100, 100));
}

TEST(Damage, CheckingForDamageLeavesTheHistoryAlone)
{
    scene::Scene scene;
    scene.setSize({400, 300});
    auto *left = scene.root()->addChild(std::make_unique<scene::Node>());
    left->setGeometry({10, 20, 30, 40});
    auto *right = scene.root()->addChild(std::make_unique<scene::Node>());
    right->setGeometry({300, 20, 30, 40});
    testsupport::FakeRenderer renderer;
    const render::OutputRenderContext context {"left", base::Rect(0, 0, 200, 300), {200, 300}, 1};
    renderer.setOutputContext(context);
    EXPECT_TRUE(scene.hasDamage(context));
    scene.render(renderer);
    EXPECT_FALSE(scene.hasDamage(context));
    right->setPosition({310, 20});
    EXPECT_FALSE(scene.hasDamage(context));
    left->setPosition({20, 20});
    EXPECT_TRUE(scene.hasDamage(context));
    EXPECT_TRUE(scene.hasDamage(context));
    scene.render(renderer);
    EXPECT_FALSE(scene.hasDamage(context));
}

TEST(Damage, FractionalTranslatedAndRotatedPhysicalCoverage)
{
    render::OutputRenderContext context {"test", base::Rect(-100, 50, 80, 60), base::Size(100, 75), 1.25};
    EXPECT_EQ(render::physicalDamage(base::Rect(-99, 51, 2, 2), context, {100, 75}), base::Rect(1, 1, 4, 4));
    context.transform = 1;
    EXPECT_EQ(render::physicalDamage(base::Rect(-99, 51, 2, 2), context, {75, 100}), base::Rect(1, 95, 4, 4));
    context.transform = 2;
    EXPECT_EQ(render::physicalDamage(base::Rect(-99, 51, 2, 2), context, {100, 75}),
              base::Rect(95, 70, 4, 4));
    context.transform = 3;
    EXPECT_EQ(render::physicalDamage(base::Rect(-99, 51, 2, 2), context, {75, 100}), base::Rect(70, 1, 4, 4));
    context.transform = 0;
    context.nativeContentRect = {10, 20, 100, 75};
    EXPECT_EQ(render::physicalDamage(base::Rect(-99, 51, 2, 2), context, {120, 120}),
              base::Rect(11, 21, 4, 4));
    EXPECT_TRUE(render::physicalDamage(base::Rect(500, 500, 1, 1), context, {120, 120}).isEmpty());
}

TEST(Damage, LogicalRepaintTakesInEverythingThatReachesTheRepaint)
{
    for (const double scale : {1.0, 1.25, 1.5, 1.75, 2.0}) {
        for (uint32_t transform = 0; transform < 4; ++transform) {
            for (const bool letterboxed : {false, true}) {
                render::OutputRenderContext context {"test", base::Rect(-40, 30, 24, 20), {}, scale,
                                                     transform};
                base::Size content(int(std::ceil(24 * scale)), int(std::ceil(20 * scale)));
                if (transform % 2)
                    content = content.transposed();
                base::Size target = content;
                if (letterboxed) {
                    context.nativeContentRect = base::Rect(base::Point(3, 5), content);
                    target += base::Size(7, 9);
                }
                for (const base::Rect &damage : {base::Rect(-37, 33, 1, 1), base::Rect(-30, 40, 5, 3)}) {
                    const base::Rect repaint = render::physicalDamage(damage, context, target);
                    const auto clip = render::logicalRepaint(repaint, context, target);
                    ASSERT_TRUE(clip);
                    for (int y = 30; y < 50; ++y) {
                        for (int x = -40; x < -16; ++x) {
                            const base::Rect rect(x, y, 1, 1);
                            if (render::physicalDamage(rect, context, target).intersects(repaint))
                                EXPECT_TRUE(clip->intersects(rect))
                                        << scale << " " << transform << " " << letterboxed
                                        << " " << x << "," << y;
                        }
                    }
                }
            }
        }
    }
    render::OutputRenderContext flipped {"test", base::Rect(0, 0, 10, 10), {}, 1, 4};
    EXPECT_FALSE(render::logicalRepaint(base::Rect(0, 0, 2, 2), flipped, {10, 10}));
}

TEST(Damage, BufferAgeRepairsMissingFramesAndResets)
{
    render::BufferDamageHistory history;
    const base::Rect full(0, 0, 100, 100), a(1, 1, 2, 2), b(20, 20, 3, 3), c(40, 40, 4, 4);
    EXPECT_EQ(history.repair(a, 0, full), full);
    EXPECT_EQ(history.repair(a, 2, full), full);
    history.presented(a);
    history.presented(b);
    EXPECT_EQ(history.repair(c, 1, full), c);
    EXPECT_EQ(history.repair(c, 2, full), b.united(c));
    EXPECT_EQ(history.repair(c, 3, full), a.united(b).united(c));
    EXPECT_EQ(history.repair(c, 4, full), full);
    history.reset();
    EXPECT_EQ(history.repair(c, 2, full), full);
}

TEST(Damage, SynchronizedSurfaceDamageWaitsForParentAndSurvivesUpload)
{
    scene::Scene scene;
    compositor::Compositor compositor(scene.root());
    auto parent = compositor.createSurface(), child = compositor.createSurface();
    auto sub = compositor::SubSurface::create(child.get(), parent.get());
    auto pool = testsupport::makePool(65536);
    auto buffer = pool->createBuffer({64, 64}, 0, 256, render::PixelFormat::Bgrx8888, nullptr);
    child->attach(buffer, {});
    child->setBufferScale(2);
    child->commit();
    parent->attach(buffer, {});
    parent->commit();
    testsupport::FakeRenderer renderer;
    compositor.updateTextures(renderer);
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 100, 100);
    tracker.update(*scene.root(), viewport);
    child->damageBuffer({4, 6, 8, 10});
    child->attach(buffer, {});
    child->commit();
    EXPECT_TRUE(tracker.update(*scene.root(), viewport).isEmpty());
    parent->commit();
    compositor.updateTextures(renderer);
    EXPECT_EQ(tracker.update(*scene.root(), viewport), base::Region(base::Rect(1, 2, 6, 7)));
    child->setBufferScale(1);
    child->attach(buffer, {});
    child->damageBuffer({40, 40, 2, 2});
    child->commit();
    child->setBufferScale(2);
    child->attach(buffer, {});
    child->commit();
    EXPECT_TRUE(tracker.update(*scene.root(), viewport).isEmpty());
    parent->commit();
    compositor.updateTextures(renderer);
    EXPECT_EQ(tracker.update(*scene.root(), viewport), base::Region(base::Rect(0, 0, 32, 32)));
}

namespace {

struct SubsurfaceDamageFixture {
    scene::Scene scene;
    compositor::Compositor compositor {scene.root()};
    std::unique_ptr<compositor::Surface> parent = compositor.createSurface();
    std::unique_ptr<compositor::Surface> child = compositor.createSurface();
    std::unique_ptr<compositor::SubSurface> sub =
            compositor::SubSurface::create(child.get(), parent.get());
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1024 * 1024);
    std::shared_ptr<compositor::ShmBuffer> parentBuffer =
            pool->createBuffer({256, 512}, 0, 1024, render::PixelFormat::Bgrx8888, nullptr);
    std::shared_ptr<compositor::ShmBuffer> childBuffer = pool->createBuffer(
            {64, 128}, 256 * 512 * 4, 256, render::PixelFormat::Bgrx8888, nullptr);
    testsupport::FakeRenderer renderer;
    scene::DamageTracker tracker;
    const base::Rect viewport {0, 0, 400, 600};

    explicit SubsurfaceDamageFixture(bool synchronized)
    {
        sub->setCommitBehavior(synchronized);
        child->attach(childBuffer, {});
        child->commit();
        parent->attach(parentBuffer, {});
        parent->commit();
        compositor.updateTextures(renderer);
    }

    base::Region update()
    {
        compositor.updateTextures(renderer);
        return tracker.update(*scene.root(), viewport);
    }
};

// Linear sampling reaches one texel past the damage at scale 1.
bool approximately(const base::Region &damage, const base::Rect &expected)
{
    return damage.boundingRect().contains(expected)
            && expected.adjusted(-1, -1, 1, 1).contains(damage.boundingRect());
}

} // namespace

TEST(Damage, SubsurfaceDamageAggregation)
{
    SubsurfaceDamageFixture f(true);
    EXPECT_EQ(f.update(), base::Region(f.viewport));

    f.child->damage({32, 32, 16, 16});
    f.child->commit();
    f.parent->commit();
    EXPECT_TRUE(approximately(f.update(), base::Rect(32, 32, 16, 16)));

    f.parent->damage({0, 0, 16, 16});
    f.parent->commit();
    const base::Region damage = f.update();
    EXPECT_TRUE(approximately(damage, base::Rect(0, 0, 16, 16)));
    EXPECT_FALSE(damage.intersects(base::Rect(32, 32, 16, 16)));
}

TEST(Damage, SubsurfaceDamageSynchronizedCommitBehavior)
{
    SubsurfaceDamageFixture f(true);
    f.update();

    f.child->damage({32, 32, 16, 16});
    EXPECT_EQ(f.child->pendingDamage(), base::Region(base::Rect(32, 32, 16, 16)));
    f.child->commit();
    EXPECT_TRUE(f.child->pendingDamage().isEmpty());
    EXPECT_TRUE(f.update().isEmpty());

    f.child->damage({0, 0, 16, 16});
    f.parent->commit();
    const base::Region damage = f.update();
    EXPECT_TRUE(approximately(damage, base::Rect(32, 32, 16, 16)));
    EXPECT_FALSE(damage.intersects(base::Rect(0, 0, 16, 16)));
    EXPECT_EQ(f.child->pendingDamage(), base::Region(base::Rect(0, 0, 16, 16)));
}

TEST(Damage, SubsurfaceDamageDesynchronizedCommitBehavior)
{
    SubsurfaceDamageFixture f(false);
    f.update();

    f.child->damage({32, 32, 16, 16});
    f.child->commit();
    EXPECT_TRUE(f.child->pendingDamage().isEmpty());
    EXPECT_TRUE(approximately(f.update(), base::Rect(32, 32, 16, 16)));
}

TEST(Damage, SubsurfaceReorderDamagesOnlyWhenTheOrderChanges)
{
    SubsurfaceDamageFixture f(true);
    auto sibling = f.compositor.createSurface();
    auto siblingSub = compositor::SubSurface::create(sibling.get(), f.parent.get());
    siblingSub->setPosition({100, 0});
    sibling->attach(f.childBuffer, {});
    sibling->commit();
    f.parent->commit();
    f.update();

    siblingSub->placeAbove(f.child.get());
    f.sub->placeBelow(sibling.get());
    f.parent->commit();
    EXPECT_TRUE(f.update().isEmpty());

    siblingSub->placeBelow(f.child.get());
    f.parent->commit();
    EXPECT_FALSE(f.update().isEmpty());
}

TEST(Damage, RemovingASubsurfaceDamagesOnlyWhereItWas)
{
    SubsurfaceDamageFixture f(true);
    f.sub->setPosition({20, 10});
    f.parent->commit();
    f.update();

    f.sub.reset();
    EXPECT_TRUE(f.parent->pendingDamage().isEmpty());
    EXPECT_EQ(f.update(), base::Region(base::Rect(20, 10, 64, 128)));
    EXPECT_TRUE(f.update().isEmpty());
}

TEST(Damage, AGlassChangeOverABlurRepaintsItAndKeepsTheBlur)
{
    scene::Node root;
    auto *node = static_cast<scene::SurfaceNode *>(root.addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry({100, 100, 300, 200});
    render::GlassParams glass;
    glass.enabled = true;
    render::BackdropItem item;
    item.rect = base::RectF(0, 0, 300, 200);
    node->setBackgroundBlur({0, 0, 300, 200}, 0, glass, {}, {item});
    const auto kept = [](uint64_t) {
        return true;
    };
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 800, 600);
    tracker.update(root, viewport);

    // An item's opacity and its own material, and the surface's tint, are
    // drawn over the blur as it was captured.
    item.opacity = 0.5f;
    item.glass = glass;
    item.glass->displacement = 12;
    glass.tintAlpha = 0.3f;
    node->setBackgroundBlur({0, 0, 300, 200}, 0, glass, {}, {item});
    EXPECT_EQ(tracker.update(root, viewport), base::Region(base::Rect(100, 100, 300, 200)));
    EXPECT_TRUE(tracker.samples(kept).empty());
    EXPECT_EQ(tracker.keptBackdrops(kept), (std::vector<render::KeptBackdrop> {{node->damageId()}}));

    // A different blur is captured again.
    glass.blurSigma = 3;
    node->setBackgroundBlur({0, 0, 300, 200}, 0, glass, {}, {item});
    tracker.update(root, viewport);
    EXPECT_EQ(tracker.samples(kept).size(), 1u);
    EXPECT_EQ(tracker.keptBackdrops(kept), (std::vector<render::KeptBackdrop> {{node->damageId(), {}, true}}));
}

TEST(Damage, AMovingLensRepaintsWhereItWasAndIsAndKeepsTheBlurBehind)
{
    scene::Node root;
    auto *node = static_cast<scene::SurfaceNode *>(root.addChild(std::make_unique<scene::SurfaceNode>()));
    node->setGeometry({100, 100, 300, 200});
    render::GlassParams glass;
    glass.enabled = true;
    render::BackdropItem item;
    item.rect = base::RectF(0, 0, 300, 200);
    node->setBackgroundBlur({0, 0, 300, 200}, 0, glass, {}, {item});
    render::GlassParams lens;
    lens.enabled = true;
    lens.sampleReach = 20;
    render::BackdropItem knob;
    knob.rect = base::RectF(10, 10, 30, 20);
    node->setContentGlass({knob}, lens);
    const auto kept = [](uint64_t) {
        return true;
    };
    scene::DamageTracker tracker;
    const base::Rect viewport(0, 0, 800, 600);
    tracker.update(root, viewport);

    // Moved, the lens samples afresh within its reach; the blur stays.
    knob.rect = base::RectF(50, 10, 30, 20);
    node->setContentGlass({knob}, lens);
    const base::Region moved = tracker.update(root, viewport);
    EXPECT_TRUE(moved.contains(base::Point(115, 115)));
    EXPECT_TRUE(moved.contains(base::Point(165, 115)));
    EXPECT_FALSE(moved.contains(base::Point(350, 250)));
    const int halo = 20 + 2;
    EXPECT_EQ(tracker.samples(kept),
              (std::vector<base::Rect> {base::Rect(150, 110, 30, 20).adjusted(-halo, -halo, halo, halo)}));
    const std::vector<render::KeptBackdrop> backdrops = tracker.keptBackdrops(kept);
    ASSERT_EQ(2u, backdrops.size());
    EXPECT_FALSE(backdrops[0].stale);
    EXPECT_TRUE(backdrops[1].stale);

    // A glass change over the blur repaints it and keeps it too.
    item.opacity = 0.5f;
    node->setBackgroundBlur({0, 0, 300, 200}, 0, glass, {}, {item});
    EXPECT_EQ(tracker.update(root, viewport), base::Region(base::Rect(100, 100, 300, 200)));
    for (const base::Rect &sample : tracker.samples(kept))
        EXPECT_TRUE(base::Rect(150, 110, 30, 20).adjusted(-halo, -halo, halo, halo).contains(sample));

    // Gone, only where it was repaints.
    node->setContentGlass({}, lens);
    EXPECT_EQ(tracker.update(root, viewport), base::Region(base::Rect(150, 110, 30, 20)));
}
