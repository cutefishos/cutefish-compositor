// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "fake_renderer.h"
#include "render/renderer.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "base/geometry.h"

using namespace cutefish;
using namespace cutefish::scene;

namespace {

using RecordingRenderer = cutefish::testsupport::FakeRenderer;

class NamedNode : public Node
{
public:
    using Node::Node;
    mutable std::vector<std::string>* log = nullptr;

protected:
    void paint(render::Renderer&, const base::Rect&) const override
    {
        if (log)
            log->push_back(name());
    }
};

class TestSystemCursorNode : public NamedNode
{
public:
    using NamedNode::NamedNode;
    bool isSystemCursorNode() const override { return true; }
    bool occludesOutput(const render::Renderer&) const override { return true; }
};

NamedNode* addNamed(Node* parent, const std::string& name, std::vector<std::string>* log)
{
    auto node = std::make_unique<NamedNode>(name);
    node->log = log;
    return static_cast<NamedNode*>(parent->addChild(std::move(node)));
}

} // namespace

TEST(SceneNode, BoundedLeafWakeCoversBothExtentsWithoutTheGap)
{
    Node root;
    auto *container = root.addChild(std::make_unique<Node>());
    container->setPosition({100, 20});
    auto *leaf = static_cast<ColorNode *>(container->addChild(
            std::make_unique<ColorNode>(render::Color{1, 1, 1, 1})));
    leaf->setGeometry({10, 10, 20, 20});
    std::vector<WakeHint> hints;
    root.setScopedChangeCallback([&](const WakeHint &hint) { hints.push_back(hint); });

    leaf->setPosition({210, 10});
    ASSERT_EQ(hints.size(), 1u);
    ASSERT_TRUE(hints.back().bounded);
    EXPECT_TRUE(hints.back().intersects({100, 0, 80, 100}));
    EXPECT_TRUE(hints.back().intersects({300, 0, 80, 100}));
    EXPECT_FALSE(hints.back().intersects({180, 0, 100, 100}));

    hints.clear();
    leaf->setVisible(false);
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_TRUE(hints.back().bounded);
    EXPECT_TRUE(hints.back().after.isEmpty());
    EXPECT_TRUE(hints.back().intersects({300, 0, 80, 100}));
    EXPECT_FALSE(hints.back().intersects({100, 0, 80, 100}));

    hints.clear();
    leaf->setVisible(true);
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_TRUE(hints.back().bounded);
    EXPECT_TRUE(hints.back().before.isEmpty());
    EXPECT_TRUE(hints.back().intersects({300, 0, 80, 100}));

    hints.clear();
    container->removeChild(leaf);
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_TRUE(hints.back().bounded);
    EXPECT_TRUE(hints.back().intersects({300, 0, 80, 100}));
    EXPECT_TRUE(hints.back().after.isEmpty());
}

TEST(SceneNode, UnknownSubtreeAndExplicitDemandNeverBecomeScopedWake)
{
    Node root;
    auto *leaf = static_cast<ColorNode *>(root.addChild(
            std::make_unique<ColorNode>(render::Color{1, 1, 1, 1})));
    leaf->setGeometry({10, 10, 20, 20});
    std::vector<WakeHint> hints;
    root.setScopedChangeCallback([&](const WakeHint &hint) { hints.push_back(hint); });

    leaf->requestFrame();
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_FALSE(hints.back().bounded);
    hints.clear();
    leaf->notifyDamage(base::Region(base::Rect(0, 0, 1, 1)));
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_FALSE(hints.back().bounded);
    // An upper custom node can read the lower result or paint beyond
    // geometry. Its presence invalidates the narrow proof.
    root.addChild(std::make_unique<NamedNode>());
    hints.clear();
    leaf->setColor({1, 0, 0, 1});
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_FALSE(hints.back().bounded);

    hints.clear();
    root.setPosition({100, 0});
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_FALSE(hints.back().bounded);
}

TEST(SceneNode, TracksParentAndChildren)
{
    Node root;
    Node* child = root.addChild(std::make_unique<Node>("child"));

    ASSERT_NE(child, nullptr);
    EXPECT_EQ(child->parent(), &root);
    EXPECT_EQ(root.children().size(), 1u);
    EXPECT_EQ(root.children().front(), child);
    EXPECT_EQ(child->name(), "child");
}

TEST(SceneNode, RemoveChildTransfersOwnership)
{
    Node root;
    Node* child = root.addChild(std::make_unique<Node>());

    std::unique_ptr<Node> detached = root.removeChild(child);
    ASSERT_EQ(detached.get(), child);
    EXPECT_EQ(child->parent(), nullptr);
    EXPECT_TRUE(root.children().empty());
    EXPECT_EQ(root.removeChild(child), nullptr);
}

TEST(SceneNode, AbsoluteGeometryAccumulatesAncestorOffsets)
{
    Node root;
    root.setGeometry(base::Rect(0, 0, 1920, 1080));

    Node* parent = root.addChild(std::make_unique<Node>());
    parent->setGeometry(base::Rect(100, 50, 800, 600));

    Node* child = parent->addChild(std::make_unique<Node>());
    child->setGeometry(base::Rect(10, 20, 100, 200));

    EXPECT_EQ(child->absolutePosition(), base::Point(110, 70));
    EXPECT_EQ(child->absoluteGeometry(), base::Rect(110, 70, 100, 200));
    EXPECT_EQ(parent->absoluteGeometry(), base::Rect(100, 50, 800, 600));
}

TEST(SceneNode, SetPositionKeepsSize)
{
    Node node;
    node.setGeometry(base::Rect(0, 0, 640, 480));
    node.setPosition(base::Point(5, 7));
    EXPECT_EQ(node.geometry(), base::Rect(5, 7, 640, 480));
}

TEST(SceneNode, EffectiveVisibilityFollowsAncestors)
{
    Node root;
    Node* parent = root.addChild(std::make_unique<Node>());
    Node* child = parent->addChild(std::make_unique<Node>());

    EXPECT_TRUE(child->isEffectivelyVisible());
    parent->setVisible(false);
    EXPECT_FALSE(child->isEffectivelyVisible());
    EXPECT_TRUE(child->isVisible());
}

TEST(SceneNode, PaintsChildrenBackToFrontAfterTheParent)
{
    std::vector<std::string> log;
    Node root;
    NamedNode* first = addNamed(&root, "first", &log);
    addNamed(&root, "second", &log);
    addNamed(first, "first-child", &log);

    RecordingRenderer renderer;
    root.render(renderer);

    EXPECT_EQ(log, std::vector<std::string>({"first", "first-child",
                                "second"}));
}

TEST(SceneNode, RaiseAndLowerReorderSiblings)
{
    std::vector<std::string> log;
    Node root;
    NamedNode* a = addNamed(&root, "a", &log);
    NamedNode* b = addNamed(&root, "b", &log);
    NamedNode* c = addNamed(&root, "c", &log);

    root.raise(a);
    EXPECT_EQ(root.children(), std::vector<Node*>({b, c, a}));

    root.lower(c);
    EXPECT_EQ(root.children(), std::vector<Node*>({c, b, a}));

    RecordingRenderer renderer;
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"c", "b", "a"}));
}

TEST(SceneNode, ReorderingMovesOnlyWhatIsOutOfPlace)
{
    Node root;
    std::vector<Node*> nodes;
    for (int i = 0; i < 5; ++i)
        nodes.push_back(root.addChild(std::make_unique<Node>()));
    const auto revisions = [&] {
        std::vector<uint64_t> result;
        for (const Node* node : nodes)
            result.push_back(node->revision());
        return result;
    };
    auto before = revisions();
    root.reorderChildren({nodes[1], nodes[2], nodes[3], nodes[4], nodes[0]});
    EXPECT_EQ(root.children(), std::vector<Node*>({nodes[1], nodes[2], nodes[3], nodes[4], nodes[0]}));
    auto after = revisions();
    EXPECT_NE(after[0], before[0]);
    for (int i = 1; i < 5; ++i)
        EXPECT_EQ(after[i], before[i]);
    before = after;
    root.reorderChildren(root.children());
    EXPECT_EQ(revisions(), before);
    root.reorderChildren({nodes[2], nodes[1], nodes[3], nodes[4], nodes[0]});
    after = revisions();
    int moved = 0;
    for (int i = 0; i < 5; ++i)
        moved += after[i] != before[i];
    EXPECT_EQ(moved, 1);
    const auto children = root.children();
    root.reorderChildren({nodes[0], nodes[0], nodes[1], nodes[2], nodes[3]});
    root.reorderChildren({nodes[0]});
    EXPECT_EQ(root.children(), children);
}

TEST(SceneNode, ReorderingAnUnrelatedNodeIsANoOp)
{
    Node root;
    Node* a = root.addChild(std::make_unique<Node>());
    Node other;

    root.raise(&other);
    root.lower(&other);
    EXPECT_EQ(root.children(), std::vector<Node*>({a}));
}

TEST(SceneNode, InvisibleSubtreesAreSkipped)
{
    std::vector<std::string> log;
    Node root;
    NamedNode* hidden = addNamed(&root, "hidden", &log);
    addNamed(hidden, "hidden-child", &log);
    addNamed(&root, "shown", &log);
    hidden->setVisible(false);

    RecordingRenderer renderer;
    root.render(renderer);

    EXPECT_EQ(log, std::vector<std::string>({"shown"}));
}

TEST(SceneNode, NativeCursorExclusionIsScopedToOneOutputAndOneLeaf)
{
    std::vector<std::string> log;
    Node root;
    NamedNode* drag = addNamed(&root, "drag", &log);
    auto cursor = std::make_unique<TestSystemCursorNode>("cursor");
    cursor->log = &log;
    auto* system = root.addChild(std::move(cursor));

    RecordingRenderer renderer;
    render::OutputRenderContext hardware, software;
    hardware.outputId = "hardware";
    software.outputId = "software";
    hardware.nativeCursorNode = system->damageId();

    const auto mutations = Node::mutations();
    renderer.setOutputContext(hardware);
    EXPECT_FALSE(root.subtreeOccludesOutput(renderer));
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"drag"}));
    EXPECT_TRUE(system->isVisible());
    EXPECT_EQ(Node::mutations(), mutations);

    log.clear();
    renderer.setOutputContext(software);
    EXPECT_TRUE(root.subtreeOccludesOutput(renderer));
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"cursor"}));

    // A wrong ID cannot suppress a client/drag node, even when it is the top
    // painted leaf. Only the explicit system-cursor type can be omitted.
    log.clear();
    root.raise(drag);
    renderer.setNativeCursorNode(drag->damageId());
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"cursor", "drag"}));
}

TEST(SceneNode, NativeCursorScopeDoesNotSuppressCaptureOrFallback)
{
    std::vector<std::string> log;
    Node root;
    auto cursor = std::make_unique<TestSystemCursorNode>("cursor");
    cursor->log = &log;
    auto* system = root.addChild(std::move(cursor));
    RecordingRenderer renderer;
    renderer.setNativeCursorNode(system->damageId());
    root.render(renderer);
    EXPECT_TRUE(log.empty());

    renderer.capturing = true;
    EXPECT_EQ(renderer.nativeCursorNode(), 0u);
    root.renderForCapture(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"cursor"}));
    renderer.capturing = false;

    log.clear();
    renderer.setNativeCursorNode(0); // A rejected hardware plane retries with composition.
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"cursor"}));

    // The exclusion contract is leaf-only; descendants must never disappear.
    log.clear();
    addNamed(system, "child", &log);
    renderer.setNativeCursorNode(system->damageId());
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"cursor", "child"}));
}

TEST(SceneNode, ACaptureLeavesOutChildrenExcludedFromCapture)
{
    std::vector<std::string> log;
    NamedNode root("root");
    root.log = &log;
    root.setChildrenBelowParent(1);
    addNamed(&root, "below", &log);
    NamedNode* overlay = addNamed(&root, "overlay", &log);
    addNamed(overlay, "overlay-child", &log);
    addNamed(&root, "above", &log);
    overlay->setExcludedFromCapture(true);

    RecordingRenderer renderer;
    root.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"below", "root",
                                "overlay", "overlay-child",
                                "above"}));

    log.clear();
    root.renderForCapture(renderer);
    EXPECT_EQ(log, std::vector<std::string>({"below", "root",
                                "above"}));
}

TEST(SceneNode, ColorNodeFillsItsAbsoluteGeometry)
{
    Node root;
    root.setGeometry(base::Rect(0, 0, 800, 600));
    Node* parent = root.addChild(std::make_unique<Node>());
    parent->setGeometry(base::Rect(30, 40, 400, 300));

    auto* color = static_cast<ColorNode*>(parent->addChild(
        std::make_unique<ColorNode>(render::Color{1.0f, 0.5f, 0.25f, 1.0f})));
    color->setGeometry(base::Rect(5, 5, 100, 100));

    RecordingRenderer renderer;
    root.render(renderer);

    ASSERT_EQ(renderer.calls.size(), 1);
    EXPECT_EQ(renderer.calls.at(0).kind, "fill");
    EXPECT_EQ(renderer.calls.at(0).rect, base::Rect(35, 45, 100, 100));
    EXPECT_FLOAT_EQ(renderer.calls.at(0).color.g, 0.5f);
}

TEST(SceneNode, EmptyGeometryDrawsNothing)
{
    Node root;
    auto* color = static_cast<ColorNode*>(
        root.addChild(std::make_unique<ColorNode>(render::Color{})));
    color->setGeometry(base::Rect(10, 10, 0, 50));

    RecordingRenderer renderer;
    root.render(renderer);
    EXPECT_TRUE(renderer.calls.empty());
}

TEST(SceneNode, TextureNodeDrawsWithAlpha)
{
    // A stand-in address; the recording renderer never dereferences it.
    auto* handle = reinterpret_cast<render::Texture*>(0x1);

    Node root;
    auto* node = static_cast<TextureNode*>(
        root.addChild(std::make_unique<TextureNode>(handle)));
    node->setGeometry(base::Rect(4, 8, 64, 64));
    node->setAlpha(0.5f);

    RecordingRenderer renderer;
    root.render(renderer);

    ASSERT_EQ(renderer.calls.size(), 1);
    EXPECT_EQ(renderer.calls.at(0).kind, "texture");
    EXPECT_EQ(renderer.calls.at(0).texture, handle);
    EXPECT_EQ(renderer.calls.at(0).rect, base::Rect(4, 8, 64, 64));
    EXPECT_FLOAT_EQ(renderer.calls.at(0).alpha, 0.5f);
}

TEST(SceneNode, TextureNodeWithoutATextureDrawsNothing)
{
    Node root;
    auto* node = static_cast<TextureNode*>(
        root.addChild(std::make_unique<TextureNode>(nullptr)));
    node->setGeometry(base::Rect(0, 0, 10, 10));

    RecordingRenderer renderer;
    root.render(renderer);
    EXPECT_TRUE(renderer.calls.empty());
}

TEST(Scene, SizeIsTheRootGeometry)
{
    Scene scene;
    scene.setSize(base::Size(1920, 1080));
    EXPECT_EQ(scene.size(), base::Size(1920, 1080));
    EXPECT_EQ(scene.root()->geometry(), base::Rect(0, 0, 1920, 1080));
}

TEST(Scene, ClearsBeforePaintingTheTree)
{
    Scene scene;
    scene.setSize(base::Size(640, 480));
    scene.setBackground(render::Color{0.1f, 0.2f, 0.3f, 1.0f});

    auto* color = static_cast<ColorNode*>(scene.root()->addChild(
        std::make_unique<ColorNode>(render::Color{1.0f, 1.0f, 1.0f, 1.0f})));
    color->setGeometry(base::Rect(0, 0, 640, 480));

    RecordingRenderer renderer;
    scene.render(renderer);

    const auto kinds = renderer.kinds();
    ASSERT_EQ(2, kinds.size());
    EXPECT_EQ(kinds.at(0), "clear");
    EXPECT_EQ(kinds.at(1), "fill");
    EXPECT_FLOAT_EQ(renderer.calls.at(0).color.b, 0.3f);
}

TEST(Scene, AnOpaqueWindowCoveringTheOutputHidesTheWindowsBelowIt)
{
    class PaintingRenderer : public RecordingRenderer
    {
    public:
        bool renderToTexture(std::unique_ptr<render::Texture>& texture, const base::Rect& bounds,
                             const std::function<void()>& paint) override
        {
            paint();
            const std::vector<uint8_t> pixels(size_t(bounds.width()) * bounds.height() * 4);
            texture = createTexture(bounds.size(), pixels.data(), bounds.width() * 4,
                                    render::PixelFormat::Rgba8888);
            return bool(texture);
        }
    };

    Scene scene;
    scene.setSize(base::Size(400, 300));
    std::vector<std::string> log;
    const auto addWindow = [&](const std::string& name, const base::Rect& bounds) {
        auto* window = static_cast<WindowAnimation*>(
            scene.root()->addChild(std::make_unique<WindowAnimation>()));
        window->setGeometry(bounds);
        window->finish();
        auto* surface = static_cast<SurfaceNode*>(
            window->addChild(std::make_unique<SurfaceNode>()));
        surface->setGeometry(base::Rect(base::Point(), bounds.size()));
        addNamed(surface, name, &log)->setGeometry(base::Rect(0, 0, 10, 10));
        return std::pair {window, surface};
    };
    const auto [below, belowSurface] = addWindow("below", base::Rect(50, 50, 100, 100));
    const auto [cover, coverSurface] = addWindow("cover", base::Rect(0, 0, 400, 300));
    coverSurface->setOpaque(true);
    PaintingRenderer renderer;
    const std::vector<uint8_t> pixels(400 * 300 * 4, 255);
    coverSurface->setTexture(renderer.createTexture(base::Size(400, 300), pixels.data(), 400 * 4,
                                                    render::PixelFormat::Rgba8888));

    scene.render(renderer);
    EXPECT_EQ(log, std::vector<std::string>{"cover"});
    EXPECT_EQ(renderer.kinds().count("clear"), 0);

    coverSurface->setOpaque(false);
    log.clear();
    renderer.calls.clear();
    scene.render(renderer);
    EXPECT_EQ(log, (std::vector<std::string>{"below", "cover"}));
    EXPECT_EQ(renderer.kinds().count("clear"), 1);
}

TEST(SceneContentGlass, SpansItsVisibleLenses)
{
    scene::SurfaceNode node;
    render::BackdropItem item;
    item.rect = base::RectF(10, 4, 29, 19);
    item.radius = 9.5;
    item.opacity = 1;
    node.setContentGlass({item});
    EXPECT_TRUE(node.readsContentGlass());
    EXPECT_EQ(base::Rect(10, 4, 29, 19), node.contentGlassRect());
    // An invisible lens is none.
    item.opacity = 0;
    node.setContentGlass({item});
    EXPECT_FALSE(node.readsContentGlass());
}
