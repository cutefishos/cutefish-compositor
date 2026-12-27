// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "scene/damage_tracker.h"
#include "scene/node.h"
#include "scene/surface_node.h"

using namespace cutefish;

namespace {

class ChangingNode : public scene::Node
{
public:
    bool full = false;
    bool covers = false;
    bool requiresFullRepaint() const override { return full; }
    bool occludesViewport(const base::Rect &) const override { return covers; }
};

} // namespace

TEST(DamageHistory, ReorderedAndReparentedIdsRetainTheirOwnPreviousBounds)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 160, 100);
    auto *a = root.addChild(std::make_unique<scene::Node>());
    auto *b = root.addChild(std::make_unique<scene::Node>());
    auto *c = root.addChild(std::make_unique<scene::Node>());
    auto *group = root.addChild(std::make_unique<scene::Node>());
    a->setGeometry({5, 5, 10, 10});
    b->setGeometry({45, 10, 10, 10});
    c->setGeometry({85, 15, 10, 10});
    group->setPosition({20, 40});

    scene::DamageTracker tracker(true);
    EXPECT_EQ(tracker.update(root, viewport), base::Region(viewport));
    root.lower(c); // Paint order is no longer the damage ID order.
    EXPECT_EQ(tracker.update(root, viewport), base::Region(c->geometry()));

    const auto formerB = b->absolutePaintBounds();
    group->addChild(root.removeChild(b));
    const auto newB = b->absolutePaintBounds();
    EXPECT_EQ(tracker.update(root, viewport), base::Region(formerB) + newB);
    EXPECT_FALSE(tracker.hasDamage(root, viewport));

    // Remove in reverse creation order, then change after the one-shot probe.
    auto retiredC = root.removeChild(c);
    auto retiredA = root.removeChild(a);
    EXPECT_TRUE(tracker.hasDamage(root, viewport));
    EXPECT_TRUE(tracker.hasDamage(root, viewport));
    b->setPosition({60, 20});
    EXPECT_EQ(tracker.update(root, viewport),
              base::Region(retiredA->geometry()) + retiredC->geometry() + newB
                      + b->absolutePaintBounds());
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
}

TEST(DamageHistory, OccludedHistoryIsUpdatedWithoutAddingHiddenDamageOrSamples)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 400, 300);
    root.setGeometry(viewport);
    auto *under = root.addChild(std::make_unique<scene::Node>());
    under->setGeometry({4, 4, 8, 8});
    auto *blur = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    blur->setGeometry({250, 200, 40, 30});
    blur->setBackgroundBlur({0, 0, 40, 30}, 6);
    auto *cover = static_cast<ChangingNode *>(root.addChild(std::make_unique<ChangingNode>()));
    cover->setGeometry(viewport);
    cover->covers = true;

    scene::DamageTracker tracker;
    tracker.update(root, viewport);
    EXPECT_TRUE(tracker.samples().empty());
    const base::Rect hiddenPosition(12, 10, 8, 8);
    under->setGeometry(hiddenPosition);
    EXPECT_TRUE(tracker.update(root, viewport).isEmpty());
    EXPECT_TRUE(tracker.samples().empty());

    cover->covers = false;
    cover->notifyChanged();
    EXPECT_EQ(tracker.update(root, viewport), base::Region(viewport));
    EXPECT_EQ(tracker.samples().size(), 1u);
    // The old hidden geometry is the current history, not the pre-occlusion
    // position and not another node's record.
    under->setGeometry({20, 10, 8, 8});
    EXPECT_EQ(tracker.update(root, viewport), base::Region(hiddenPosition) + under->geometry());
}

TEST(DamageHistory, ProbesRemainFreshAndExternalChangeForcesAnotherCollection)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 120, 100);
    auto *node = static_cast<ChangingNode *>(root.addChild(std::make_unique<ChangingNode>()));
    node->setGeometry({10, 10, 20, 20});
    scene::DamageTracker tracker(true);
    tracker.update(root, viewport);
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
    const auto mutations = scene::Node::mutations();
    node->full = true;
    ASSERT_EQ(scene::Node::mutations(), mutations);
    EXPECT_TRUE(tracker.hasDamage(root, viewport));
    // update consumes the latest matching snapshot, exactly once.
    node->full = false;
    EXPECT_EQ(tracker.update(root, viewport), base::Region(viewport));
    EXPECT_TRUE(tracker.update(root, viewport).isEmpty());

    node->full = true;
    EXPECT_TRUE(tracker.hasDamage(root, viewport));
    node->full = false;
    EXPECT_TRUE(tracker.update(root, viewport, 1, 0,
                               [](uint64_t, const base::Rect &) { return base::Rect(); })
                        .isEmpty());
}

TEST(DamageHistory, NonemptyExternalBackdropUpdatesAPreviouslyEmptyProbe)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 120, 100);
    auto *surface = static_cast<scene::SurfaceNode *>(
            root.addChild(std::make_unique<scene::SurfaceNode>()));
    surface->setGeometry({30, 20, 60, 60});
    surface->setBackgroundBlur({0, 0, 60, 60}, 6);
    scene::DamageTracker tracker;
    tracker.update(root, viewport);
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
    const base::Rect change(45, 40, 2, 3);
    uint64_t queried = 0;
    const auto result = tracker.update(root, viewport, 1, 0,
                                        [&](uint64_t owner, const base::Rect &) {
                                            queried = owner;
                                            return change;
                                        });
    EXPECT_EQ(queried, surface->damageId());
    const auto reach = render::backdropReach(surface->glass(), 1);
    const auto shown = change.adjusted(-reach.shown, -reach.shown, reach.shown, reach.shown)
                               .intersected(surface->geometry().adjusted(-1, -1, 1, 1))
                               .intersected(viewport);
    EXPECT_EQ(result, base::Region(shown));
    const auto kept = [](uint64_t) { return true; };
    EXPECT_EQ(tracker.keptBackdrops(kept),
              (std::vector<render::KeptBackdrop> {{surface->damageId(), change}}));
    const int halo = render::kBackdropBlurSupport + 2;
    EXPECT_EQ(tracker.samples(kept), (std::vector<base::Rect> {
            change.adjusted(-reach.read, -reach.read, reach.read, reach.read)
                   .intersected(surface->geometry().adjusted(-halo, -halo, halo, halo))}));
}

TEST(DamageHistory, LargeHistoryCanBeReplacedRepeatedlyWithoutStaleEntries)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 100, 100);
    std::vector<scene::Node *> nodes;
    base::Region removed;
    for (int i = 0; i < 700; ++i) {
        auto *node = root.addChild(std::make_unique<scene::Node>());
        node->setGeometry({2 * (i % 30), 2 * (i / 30), 1, 1});
        if (i)
            removed += node->geometry();
        nodes.push_back(node);
    }
    scene::DamageTracker tracker(true);
    tracker.update(root, viewport);
    for (int i = 0; i < 4; ++i)
        EXPECT_FALSE(tracker.hasDamage(root, viewport));

    // More entries than the retained scratch budget. Keep old IDs and add
    // them again in reverse paint order, with no aliasing of active history.
    std::vector<std::unique_ptr<scene::Node>> detached;
    for (size_t i = nodes.size(); i-- > 1;)
        detached.push_back(root.removeChild(nodes[i]));
    for (int i = 0; i < 4; ++i)
        EXPECT_TRUE(tracker.hasDamage(root, viewport));
    EXPECT_EQ(tracker.update(root, viewport), removed);
    for (int i = 0; i < 4; ++i)
        EXPECT_FALSE(tracker.hasDamage(root, viewport));
    for (auto &node : detached)
        root.addChild(std::move(node));
    for (int i = 0; i < 4; ++i)
        EXPECT_TRUE(tracker.hasDamage(root, viewport));
    EXPECT_EQ(tracker.update(root, viewport), removed);
    EXPECT_TRUE(tracker.update(root, viewport).isEmpty());

    const auto former = nodes.front()->geometry();
    nodes.front()->setPosition({85, 85});
    EXPECT_EQ(tracker.update(root, viewport), base::Region(former) + nodes.front()->geometry());
}

TEST(DamageHistory, IndependentViewportsAndStashedTrackersKeepIndependentHistory)
{
    scene::Node root;
    auto *node = root.addChild(std::make_unique<scene::Node>());
    node->setGeometry({40, 0, 20, 30});
    const base::Rect a(0, 0, 50, 50), b(50, 0, 50, 50);
    scene::DamageTracker left, right;
    left.update(root, a);
    right.update(root, b);
    node->notifyDamage(base::Rect(3, 2, 14, 5));
    ASSERT_TRUE(left.hasDamage(root, a));
    ASSERT_TRUE(right.hasDamage(root, b));
    // Same operation as a stashed animation swapping its texture/history.
    std::swap(left, right);
    EXPECT_EQ(right.update(root, a), base::Region(base::Rect(43, 2, 7, 5)));
    EXPECT_EQ(left.update(root, b), base::Region(base::Rect(50, 2, 7, 5)));
    EXPECT_TRUE(right.update(root, a).isEmpty());
    EXPECT_TRUE(left.update(root, b).isEmpty());
}

TEST(DamageHistory, ChangingSiblingRangeDiscardsOnlyTheUnconsumedProbe)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 120, 100);
    auto *first = root.addChild(std::make_unique<scene::Node>());
    auto *second = root.addChild(std::make_unique<scene::Node>());
    first->setGeometry({5, 5, 10, 10});
    second->setGeometry({40, 20, 10, 10});
    scene::DamageTracker tracker(true);
    tracker.setChildRange(0, 1);
    tracker.update(root, viewport);
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
    tracker.setChildRange(1, 2);
    EXPECT_TRUE(tracker.hasDamage(root, viewport));
    EXPECT_EQ(tracker.update(root, viewport),
              base::Region(first->geometry()) + second->geometry());
    EXPECT_FALSE(tracker.hasDamage(root, viewport));
}


TEST(DamageHistory, SmallRepeatedUnconsumedProbesDoNotAdvancePreviousEntries)
{
    scene::Node root;
    const base::Rect viewport(0, 0, 120, 100);
    std::vector<scene::Node *> nodes;
    for (int i = 0; i < 73; ++i) {
        auto *node = root.addChild(std::make_unique<scene::Node>());
        node->setGeometry({3 * (i % 20), 3 * (i / 20), 2, 2});
        nodes.push_back(node);
    }
    scene::DamageTracker tracker(true);
    tracker.update(root, viewport);
    for (int i = 0; i < 8; ++i) {
        auto *node = nodes[i];
        const auto before = node->geometry();
        node->setPosition({90 + i, 70});
        for (int p = 0; p < 5; ++p)
            EXPECT_TRUE(tracker.hasDamage(root, viewport));
        // Reordered after the previous probe, its first matching old entry
        // still describes pre-mutation coverage, not an earlier cached frame.
        root.raise(node);
        EXPECT_EQ(tracker.update(root, viewport), base::Region(before) + node->geometry());
        for (int p = 0; p < 3; ++p)
            EXPECT_FALSE(tracker.hasDamage(root, viewport));
    }
}
