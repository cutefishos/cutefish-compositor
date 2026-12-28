// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SCENE_SCENE_H_
#define CUTEFISH_SCENE_SCENE_H_

#include <map>
#include <memory>
#include <string>
#include <utility>

#include "scene/damage_tracker.h"
#include "scene/node.h"
#include "base/geometry.h"

namespace cutefish::scene {

class Scene
{
public:
    Scene();
    Scene(const Scene &) = delete;
    Scene &operator=(const Scene &) = delete;
    ~Scene();

    Node *root() { return m_root.get(); }

    const Node *root() const { return m_root.get(); }

    void setSize(const base::Size &size);

    base::Size size() const { return m_root->geometry().size(); }

    void render(render::Renderer &renderer) const;

    bool hasDamage(const render::OutputRenderContext &context) const;

    // The image chosen for native scanout, before its ioctl or queued
    // submission. It contains no renderer state and does not advance the
    // history of the GPU target.
    class ScanoutSnapshot
    {
    public:
        ScanoutSnapshot(ScanoutSnapshot &&) = default;
        ScanoutSnapshot &operator=(ScanoutSnapshot &&) = default;

    private:
        friend class Scene;
        ScanoutSnapshot(const Scene *scene, const render::OutputRenderContext &output)
            : owner(scene), context(output), tracker(std::make_unique<DamageTracker>(DamageTracker::BackdropDomain::Output))
        {
        }

        const Scene *owner;
        render::OutputRenderContext context;
        std::unique_ptr<DamageTracker> tracker;
    };

    ScanoutSnapshot snapshotScanout(const render::OutputRenderContext &context) const;

    // Apply only after KMS accepts the corresponding image, in that output's
    // native transaction order. A rejected/discarded snapshot is never applied.
    // Clear on accepted GPU replacement or retirement, not on an attempted draw.
    void acceptScanout(ScanoutSnapshot snapshot);
    void clearScanout(const std::string &outputId);

    bool requiresFullRepaint(const base::Rect &viewport) const;

    void retireClosing();

    render::Color background() const { return m_background; }

    void setBackground(const render::Color &color)
    {
        m_background = color;
        m_root->notifyChanged();
    }

private:
    base::Rect viewportFor(const render::OutputRenderContext &context) const;

    mutable std::map<std::string, DamageTracker> m_damageTrackers;
    std::map<std::string, ScanoutSnapshot> m_scanoutTrackers;
    std::unique_ptr<Node> m_root;
    render::Color m_background;
};

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_SCENE_H_
