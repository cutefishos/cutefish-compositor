// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/scene.h"

#include <optional>

#include "scene/overlay_candidate.h"
#include "base/region.h"

namespace cutefish::scene {

Scene::Scene()
    : m_root(std::make_unique<Node>("root"))
{
}

Scene::~Scene() = default;

void Scene::setSize(const base::Size &size)
{
    m_root->setGeometry(base::Rect(base::Point(0, 0), size));
}

base::Rect Scene::viewportFor(const render::OutputRenderContext &context) const
{
    return context.logicalViewport.isEmpty() ? m_root->geometry() : context.logicalViewport;
}

bool Scene::requiresFullRepaint(const base::Rect &viewport) const
{
    const std::function<bool(const Node &)> visit = [&](const Node &node) {
        if (!node.isVisible())
            return false;
        if (node.requiresFullRepaint() && node.absoluteGeometry().intersects(viewport))
            return true;
        for (const Node *child : node.children()) {
            if (visit(*child))
                return true;
        }
        return false;
    };
    return visit(*m_root);
}

bool Scene::hasDamage(const render::OutputRenderContext &context) const
{
    const auto scanout = m_scanoutTrackers.find(context.outputId);
    if (scanout != m_scanoutTrackers.end()) {
        const auto &accepted = scanout->second;
        const auto &previous = accepted.context;
        return previous.logicalViewport != context.logicalViewport
                || previous.nativeTargetSize != context.nativeTargetSize
                || previous.nativeContentRect != context.nativeContentRect
                || previous.scale != context.scale || previous.transform != context.transform
                || previous.nativeCursorNode != context.nativeCursorNode
                || accepted.tracker->hasDamage(*m_root, viewportFor(context), context.scale,
                                               context.transform, context.nativeCursorNode);
    }
    const auto tracker = m_damageTrackers.find(context.outputId);
    return tracker == m_damageTrackers.end()
            || tracker->second.hasDamage(*m_root, viewportFor(context), context.scale,
                                         context.transform, context.nativeCursorNode);
}

Scene::ScanoutSnapshot Scene::snapshotScanout(const render::OutputRenderContext &context) const
{
    ScanoutSnapshot snapshot(this, context);
    snapshot.tracker->update(*m_root, viewportFor(context), context.scale, context.transform,
                             {}, context.nativeCursorNode);
    return snapshot;
}

void Scene::acceptScanout(ScanoutSnapshot snapshot)
{
    if (snapshot.owner == this && snapshot.tracker) {
        const auto outputId = snapshot.context.outputId;
        m_scanoutTrackers.insert_or_assign(outputId, std::move(snapshot));
    }
}

void Scene::clearScanout(const std::string &outputId)
{
    m_scanoutTrackers.erase(outputId);
}

void Scene::retireClosing()
{
    m_root->finishRetiring();
    m_root->collectRetired();
}

void Scene::render(render::Renderer &renderer) const
{
    std::optional<render::BackdropPass> backdrops;
    if (!renderer.capturing) {
        const auto &context = renderer.outputContext();
        auto &tracker = m_damageTrackers.try_emplace(context.outputId,
                DamageTracker::BackdropDomain::Output).first->second;
        base::Region damage =
                tracker.update(*m_root, viewportFor(context), context.scale, context.transform,
                               {}, renderer.nativeCursorNode());
        // A KMS-only image does not update the target or its EGL buffer age.
        // Re-enter composition with a full repaint even when the displayed
        // scene is unchanged. Keep its separate accepted history until the
        // composited image is actually accepted.
        if (m_scanoutTrackers.contains(context.outputId))
            damage += viewportFor(context);
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer.keepsBackdrop(scope, owner);
        };
        renderer.prepareDamage(damage, tracker.samples(kept), tracker.usesBackdropPaint());
        backdrops.emplace(renderer, scope, tracker.keptBackdrops(kept));
    }
    // Under a node covering the output, a clear is a full-screen write for nothing.
    if (!m_root->subtreeOccludesOutput(renderer))
        renderer.clear(m_background);
    m_root->render(renderer);
    if (renderer.presentationSubmission)
        removeOccludedPresentation(*m_root, viewportFor(renderer.outputContext()),
                                   *renderer.presentationSubmission, renderer.nativeCursorNode());
    if (!renderer.capturing)
        m_root->collectRetired();
}

} // namespace cutefish::scene
