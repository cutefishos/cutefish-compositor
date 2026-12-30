// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include "render/damage.h"
#include "scene/damage_tracker.h"
#include "scene/node.h"
#include "scene/surface_node.h"
#include "ui/path.h"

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
