// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/scene.h"

#include <algorithm>
#include <cmath>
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
    const auto tracker = m_damageTrackers.find(context.outputId);
    return tracker == m_damageTrackers.end()
            || tracker->second.hasDamage(*m_root, viewportFor(context), context.scale,
                                         context.transform);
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
        auto &tracker = m_damageTrackers[context.outputId];
        const base::Region damage =
                tracker.update(*m_root, viewportFor(context), context.scale, context.transform);
        const auto scope = uint64_t(reinterpret_cast<uintptr_t>(&tracker));
        const auto kept = [&](uint64_t owner) {
            return renderer.keepsBackdrop(scope, owner);
        };
        renderer.prepareDamage(damage, tracker.samples(kept));
        backdrops.emplace(renderer, scope, tracker.keptBackdrops(kept));
    }
    // Under a node covering the output, a clear is a full-screen write for nothing.
    if (!m_root->subtreeOccludesOutput(renderer))
        renderer.clear(m_background);
    m_root->render(renderer);
    if (!renderer.capturing && m_roundedCornerRadius > 0.0) {
        const base::Rect viewport = viewportFor(renderer.outputContext());
        if (!viewport.isEmpty()) {
            const int extent = std::max(1, int(std::ceil(m_roundedCornerRadius * 1.5)) + 1);
            const int w = std::min(extent, viewport.width());
            const int h = std::min(extent, viewport.height());
            renderer.pushExcludedRoundedClip({base::RectF(viewport), m_roundedCornerRadius});
            const render::Color black {0, 0, 0, 1};
            renderer.fillRect(base::Rect(viewport.x(), viewport.y(), w, h), black);
            renderer.fillRect(base::Rect(viewport.x() + viewport.width() - w, viewport.y(), w, h), black);
            renderer.fillRect(base::Rect(viewport.x(), viewport.y() + viewport.height() - h, w, h), black);
            renderer.fillRect(base::Rect(viewport.x() + viewport.width() - w,
                                         viewport.y() + viewport.height() - h, w, h),
                              black);
            renderer.popRoundedClip();
        }
    }
    if (renderer.presentationSubmission)
        removeOccludedPresentation(*m_root, m_root->geometry().size(),
                                   *renderer.presentationSubmission);
    if (!renderer.capturing)
        m_root->collectRetired();
}

} // namespace cutefish::scene
