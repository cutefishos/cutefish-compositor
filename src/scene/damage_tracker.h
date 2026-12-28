// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "render/damage.h"
#include "render/renderer.h"
#include "scene/node.h"
#include "scene/surface_node.h"
#include "base/region.h"
#include "base/transform.h"
#include "ui/geometry_conversions.h"

namespace cutefish::scene {

// Coverage history follows cc/trees/damage_tracker at Chromium 7acd40ddefff.
class DamageTracker
{
public:
    // With `rootIsViewport`, only changes to the root's children are damage.
    explicit DamageTracker(bool rootIsViewport = false)
        : m_rootIsViewport(rootIsViewport)
    {
    }

    enum class BackdropDomain { Scene, Output };
    explicit DamageTracker(BackdropDomain domain)
        : m_backdropDomain(domain)
    {
    }

    // Needs a root that is the viewport.
    void setChildRange(size_t begin, size_t end)
    {
        if (m_childBegin == begin && m_childEnd == end)
            return;
        // The sibling range is local to this tracker, not a scene mutation.
        discardCached();
        m_childBegin = begin;
        m_childEnd = end;
    }

    // Returns what changed behind a blur's sampled region outside the tracked tree.
    using BackdropChanged = std::function<base::Rect(uint64_t, const base::Rect &)>;
    base::Region update(const Node &root, const base::Rect &viewport, double scale = 1,
                   uint32_t transform = 0, const BackdropChanged &backdropChanged = {},
                   uint64_t nativeCursorNode = 0)
    {
        Frame frame;
        if (m_cached && !backdropChanged
            && m_cached->matches(root, viewport, scale, transform, nativeCursorNode))
            frame = std::move(m_cached->frame);
        else
            frame = collect(root, viewport, scale, transform, backdropChanged, nativeCursorNode);
        discardCached();
        m_backdropRevision = render::backdropPolicyRevision();
        m_history.swap(frame.history);
        recycleHistory(frame.history);
        m_viewport = viewport;
        m_scale = scale;
        m_transform = transform;
        m_blurs = std::move(frame.blurs);
        m_usesBackdropPaint = frame.usesBackdropPaint;
        return frame.damage;
    }

    // Leaves the history be; the collection is kept for the next update() unless a node changes.
    bool hasDamage(const Node &root, const base::Rect &viewport, double scale = 1,
                   uint32_t transform = 0, uint64_t nativeCursorNode = 0) const
    {
        // The key precedes traversal just as for update's one-shot probe.
        // Virtual draw decisions can change without a node mutation; a new
        // probe must still traverse the whole scene before replacing the old.
        Cached fresh {Node::mutations(), &root, viewport, scale, transform, nativeCursorNode,
                      render::backdropPolicyRevision(),
                      collect(root, viewport, scale, transform, {}, nativeCursorNode)};
        discardCached();
        m_cached.emplace(std::move(fresh));
        return !m_cached->frame.damage.isEmpty();
    }

    bool usesBackdropPaint() const { return m_usesBackdropPaint; }

    std::vector<base::Rect> samples(const std::function<bool(uint64_t)> &kept = {}) const
    {
        std::vector<base::Rect> result;
        for (const Blur &blur : m_blurs) {
            if (blur.stale || !kept || !kept(blur.owner))
                result.push_back(blur.sampled);
            else if (!blur.read.isEmpty())
                result.push_back(blur.read);
        }
        return result;
    }

    std::vector<render::KeptBackdrop> keptBackdrops(const std::function<bool(uint64_t)> &kept) const
    {
        std::vector<render::KeptBackdrop> result;
        for (const Blur &blur : m_blurs)
            if (kept(blur.owner))
                result.push_back({blur.owner, blur.stale ? base::Rect() : blur.changed, blur.stale});
        return result;
    }

private:
    struct Entry {
        base::Rect bounds;
        uint64_t revision;
        uint64_t contentRevision;
        uint64_t contentGlassRevision = 0;
    };

    // Collected in paint order; sorted by the immutable damage ID before
    // the frame is used as history. The older sorted vector stays untouched
    // during traversal, so reading it needs neither allocations nor hashing.
    using History = std::vector<std::pair<uint64_t, Entry>>;

    struct Blur {
        base::Rect sampled;
        uint64_t owner;
        bool stale;
        render::BackdropReach reach;
        base::Rect changed;
        base::Rect read;
        base::Rect outside;
    };

    struct Step {
        base::Region damage;
        base::Rect blurred;
        size_t blur = SIZE_MAX;
    };

    struct Frame {
        base::Region damage;
        History history;
        std::vector<Blur> blurs;
        bool usesBackdropPaint = false;
    };

    struct Cached {
        uint64_t mutations;
        const Node *root;
        base::Rect viewport;
        double scale;
        uint32_t transform;
        uint64_t nativeCursorNode;
        uint64_t backdropRevision;
        Frame frame;

        bool matches(const Node &node, const base::Rect &rect, double s, uint32_t t,
                     uint64_t cursor) const
        {
            return mutations == Node::mutations() && root == &node && viewport == rect
                    && scale == s && transform == t && nativeCursorNode == cursor
                    && backdropRevision == render::backdropPolicyRevision();
        }
    };

    void recycleHistory(History &retired) const
    {
        // No entries survive. Only one spare allocation per tracker, and an
        // exceptional scene must not permanently enlarge that spare.
        constexpr size_t kRetainedHistoryEntries = 512;
        if (retired.capacity() <= kRetainedHistoryEntries
            && retired.capacity() > m_historyScratch.capacity()) {
            retired.clear();
            retired.swap(m_historyScratch);
        }
    }

    void discardCached() const
    {
        if (!m_cached)
            return;
        recycleHistory(m_cached->frame.history);
        m_cached.reset();
    }

    // Bounds are kept relative to the viewport's origin.
    Frame collect(const Node &root, const base::Rect &viewport, double scale, uint32_t transform,
                  const BackdropChanged &backdropChanged, uint64_t nativeCursorNode) const
    {
        Frame frame;
        // Only the empty scratch; neither the active nor a still-unconsumed
        // probe's history can be overwritten by this collection.
        frame.history.swap(m_historyScratch);
        // Two unconsumed probes may need a third backing store, or the
        // old scene may exceed the retained scratch budget. The committed
        // entry count is a bounded sizing hint, not a claim about this walk.
        constexpr size_t kMaxHistoryReserve = 1024;
        const size_t reserve = std::min(m_history.size(), kMaxHistoryReserve);
        if (frame.history.capacity() < reserve)
            frame.history.reserve(reserve);
        bool filtered = false;
        const base::Point origin = viewport.topLeft();
        // Move the empty backing store out while traversing: nested queries
        // still get independent stacks. Never cache a scene's virtual draw
        // decisions just because its node revisions have not changed.
        std::vector<Step> steps;
        steps.swap(m_steps);
        // Nodes often still arrive in ID order within a subtree. Try the
        // next previous entry first, but never use it unless the ID matches.
        // Any insertion, removal or reordering can instead require a full
        // binary search in the immutable sorted previous history.
        auto nextPrevious = m_history.begin();
        // A hidden node, under a sibling occluding the viewport, is drawn by
        // nothing: its history is kept, its damage and blurs are not.
        const auto visit = [&](const auto &self, const Node &node, bool ancestorChanged,
                               bool redrawn, bool hidden) -> void {
            // A native cursor is not drawn into this target. Treat its
            // software footprint as removed/included when policy switches,
            // preserving old/new bounds through the usual history walk.
            if (node.isNativeCursorExcluded(nativeCursorNode))
                return;
            if (!node.isVisible() && !node.paintsWhenHidden())
                return;
            const auto &children = node.children();
            if (m_rootIsViewport && &node == &root) {
                for (size_t i = m_childBegin; i < std::min(m_childEnd, children.size()); ++i)
                    self(self, *children[i], false, false, false);
                return;
            }
            const base::Rect absolute = node.absolutePaintBounds();
            const auto *surface = dynamic_cast<const SurfaceNode *>(&node);
            const Entry current {absolute.translated(-origin), node.revision(), node.contentRevision(),
                                 surface ? surface->contentGlassRevision() : 0};
            const auto id = node.damageId();
            auto previous = nextPrevious;
            if (previous == m_history.end() || previous->first != id) {
                previous = std::lower_bound(m_history.begin(), m_history.end(), id,
                                            [](const auto &entry, uint64_t key) {
                                                return entry.first < key;
                                            });
            }
            if (previous != m_history.end() && previous->first == id) {
                nextPrevious = previous + 1;
            } else {
                nextPrevious = previous; // Insertion point, still only a hint.
                previous = m_history.end();
            }
            const bool changed = ancestorChanged || previous == m_history.end()
                    || previous->second.bounds != current.bounds
                    || previous->second.revision != current.revision;
            base::Region damage;
            if (changed) {
                damage += current.bounds;
                if (previous != m_history.end())
                    damage += previous->second.bounds;
            } else {
                damage += expandedContentDamage(node,
                                                node.damageSince(previous->second.contentRevision))
                                  .translated(node.absolutePosition() - origin);
            }
            frame.history.emplace_back(id, current);
            filtered |= !hidden && node.requiresFullRepaint() && absolute.intersects(viewport);
            // A cached or opaque backdrop may draw even when it currently
            // has no read region. Plan its single scissor before touching GL.
            frame.usesBackdropPaint |= !hidden && node.usesBackdropPaint() && absolute.intersects(viewport);
            const bool redrawsChildren =
                    redrawn || (&node != &root && node.redrawsSubtree(viewport, scale));
            const size_t split = std::min(node.childrenBelowParent(), children.size());
            size_t first = 0;
            for (size_t i = children.size(); i-- > 0;) {
                if (!children[i]->isNativeCursorExcluded(nativeCursorNode)
                    && children[i]->isVisible() && children[i]->occludesViewport(viewport)) {
                    first = i;
                    break;
                }
            }
            for (size_t i = 0; i < split; ++i)
                self(self, *children[i], changed, redrawsChildren, hidden || i < first);
            if (!hidden && surface && surface->readsSubsurfaceBlur()) {
                if (transform != 0 || scale <= 0) {
                    filtered |= absolute.intersects(viewport);
                } else {
                    const base::Rect blurred = surface->subsurfaceBlurRect().translated(node.absolutePosition());
                    const int halo = render::kBackdropBlurSupport + int(std::ceil(2 / scale));
                    const base::Rect sampled = blurred.adjusted(-halo, -halo, halo, halo);
                    const uint64_t owner = surface->subsurfaceBlurId();
                    const base::Rect outside = backdropChanged
                            ? backdropChanged(owner, sampled).intersected(sampled)
                            : base::Rect();
                    steps.push_back({{}, blurred.adjusted(-1, -1, 1, 1), frame.blurs.size()});
                    frame.blurs.push_back({sampled, owner, changed || redrawn || outside == sampled,
                                           render::backdropReach(
                                                   surface->subsurfaceBlurFill(), scale,
                                                   base::SizeF(surface->subsurfaceBlurRect().size()) * scale),
                                           {}, {}, outside});
                }
            }
            if (!hidden && surface && surface->readsBackgroundBlur()) {
                const base::Point position = node.absolutePosition();
                const base::Rect blurred =
                        surface->backgroundBlurRect()
                                .translated(position)
                                .united(ui::toBase(surface->backgroundBlurShape().boundingRect())
                                                .translated(position)
                                                .toEnclosingRect())
                                .intersected(absolute);
                if (!blurred.isEmpty()) {
                    if (transform != 0 || scale <= 0) {
                        filtered |= blurred.intersects(viewport);
                    } else {
                        const int halo = render::kBackdropBlurSupport + int(std::ceil(2 / scale));
                        const base::Rect sampled = blurred.adjusted(-halo, -halo, halo, halo);
                        const base::Rect outside = backdropChanged
                                ? backdropChanged(node.damageId(), sampled).intersected(sampled)
                                : base::Rect();
                        steps.push_back({{}, blurred.adjusted(-1, -1, 1, 1), frame.blurs.size()});
                        frame.blurs.push_back({sampled, node.damageId(),
                                               changed || redrawn || outside == sampled,
                                               render::backdropReach(
                                                       surface->glass(), surface->backgroundBlurItems(), scale,
                                                       base::SizeF(surface->backgroundBlurRect().size()) * scale),
                                               {}, {}, outside});
                    }
                }
            }
            if (!hidden)
                steps.push_back({damage});
            // Over the surface's own content, which it reads.
            if (!hidden && surface && surface->readsContentGlass()) {
                if (transform != 0 || scale <= 0) {
                    filtered |= absolute.intersects(viewport);
                } else {
                    const base::Rect lens = surface->contentGlassRect().translated(node.absolutePosition());
                    const int halo = int(std::ceil(render::backdropSupport(surface->contentGlass())))
                            + int(std::ceil(2 / scale));
                    const base::Rect sampled = lens.adjusted(-halo, -halo, halo, halo);
                    const uint64_t owner = surface->contentGlassId();
                    const base::Rect outside = backdropChanged
                            ? backdropChanged(owner, sampled).intersected(sampled)
                            : base::Rect();
                    // Moved or remade, it samples afresh; the surface's own
                    // content under it is a change it redoes in part.
                    const bool remade = previous == m_history.end()
                            || previous->second.contentGlassRevision != surface->contentGlassRevision();
                    const auto &glass = surface->contentGlass();
                    const base::SizeF nominalPixels = base::SizeF(surface->contentGlassRect().size()) * scale;
                    const auto reach = render::halvesLargeGlass(glass, scale, nominalPixels)
                            ? render::backdropReach(glass, surface->contentGlassItems(), scale, nominalPixels)
                            : render::backdropReach(glass, scale);
                    steps.push_back({{}, lens.adjusted(-1, -1, 1, 1), frame.blurs.size()});
                    frame.blurs.push_back({sampled, owner, changed || remade || redrawn || outside == sampled,
                                           reach, {}, {}, outside});
                }
            }
            for (size_t i = split; i < children.size(); ++i)
                self(self, *children[i], changed, redrawsChildren, hidden || i < first);
        };
        visit(visit, root, false, false, false);
        // Reordering or reparenting may make paint order different from
        // ID order. That never changes the sequence of Step/blur processing.
        const auto byId = [](const auto &a, const auto &b) { return a.first < b.first; };
        if (!std::is_sorted(frame.history.begin(), frame.history.end(), byId))
            std::stable_sort(frame.history.begin(), frame.history.end(), byId);
        // Node IDs in the owned tree are unique. Retain the first entry if
        // that invariant were ever violated in a non-asserting build, as
        // map::emplace previously did.
        const auto unique = std::unique(frame.history.begin(), frame.history.end(),
                                        [](const auto &a, const auto &b) {
                                            return a.first == b.first;
                                        });
        assert(unique == frame.history.end());
        frame.history.erase(unique, frame.history.end());

        base::Region &damage = frame.damage;
        // Both vectors are sorted, so removed bounds accumulate in the same
        // ascending ID order as in the map, before the first blur step.
        auto now = frame.history.begin();
        for (const auto &[id, previous] : m_history) {
            while (now != frame.history.end() && now->first < id)
                ++now;
            if (now == frame.history.end() || now->first != id)
                damage += previous.bounds;
        }
        const bool full = m_history.empty() || viewport.size() != m_viewport.size() || filtered
                || m_scale != scale || m_transform != transform
                || m_backdropRevision != render::backdropPolicyRevision();
        for (const Step &step : steps) {
            if (step.blur == SIZE_MAX) {
                damage += step.damage;
                continue;
            }
            Blur &blur = frame.blurs[step.blur];
            const base::Rect sampled = blur.sampled.translated(-origin);
            blur.stale = full || blur.stale;
            if (blur.stale) {
                damage += step.blurred.translated(-origin);
                continue;
            }
            // An output backdrop captures from its own framebuffer (see
            // BackdropFilter::draw). The halo may extend across the logical
            // display seam, but pixels on the other display cannot change
            // this capture. Keep the existing conservative sample footprint
            // for repaint planning and leave offscreen subtree trackers free
            // to report changes from their external sources.
            const base::Rect dependency = m_backdropDomain == BackdropDomain::Output
                    ? sampled.intersected(base::Rect(viewport.size())) : sampled;
            const base::Rect changed = damage.intersected(dependency).boundingRect().united(
                    blur.outside.translated(-origin));
            if (changed.isEmpty())
                continue;
            const auto [shown, read] = blur.reach;
            const base::Rect redone = changed.adjusted(-shown, -shown, shown, shown)
                                              .intersected(step.blurred.translated(-origin));
            if (redone.isEmpty())
                continue;
            blur.changed = changed.translated(origin);
            blur.read = changed.adjusted(-read, -read, read, read).intersected(sampled).translated(origin);
            damage += redone;
        }
        if (full)
            damage = base::Rect(base::Point(), viewport.size());
        damage = damage.translated(origin).intersected(viewport);
        // Keep capacity, not rectangles or Region storage. An exceptional
        // scene should not permanently inflate every per-window tracker.
        constexpr size_t kRetainedSteps = 512;
        if (steps.capacity() <= kRetainedSteps && steps.capacity() > m_steps.capacity()) {
            steps.clear();
            steps.swap(m_steps);
        }
        return frame;
    }

    static base::Region expandedContentDamage(const Node &node, const base::Region &damage)
    {
        const auto *surface = dynamic_cast<const SurfaceNode *>(&node);
        if (!surface || !surface->texture() || node.geometry().isEmpty() || damage.isEmpty())
            return damage;
        const base::Size size = node.geometry().size(), pixels = surface->texture()->size();
        const base::AffineTransform toBuffer = base::AffineTransform::fromScale(1.0 / size.width(), 1.0 / size.height())
                * surface->textureMapping()
                * base::AffineTransform::fromScale(pixels.width(), pixels.height());
        bool invertible = false;
        const base::AffineTransform toSurface = toBuffer.inverted(&invertible);
        const base::Rect bounds(base::Point(), size);
        if (!invertible)
            return bounds;
        base::Region result;
        for (const base::Rect &rect : damage.intersected(bounds)) {
            const base::RectF source = toBuffer.mapRect(base::RectF(rect)).adjusted(-1, -1, 1, 1);
            result += toSurface.mapRect(source).toEnclosingRect().intersected(bounds);
        }
        return result;
    }

    bool m_rootIsViewport = false;
    BackdropDomain m_backdropDomain = BackdropDomain::Scene;
    size_t m_childBegin = 0;
    size_t m_childEnd = SIZE_MAX;
    uint64_t m_backdropRevision = 0;
    History m_history;
    base::Rect m_viewport;
    double m_scale = 1;
    uint32_t m_transform = 0;
    std::vector<Blur> m_blurs;
    bool m_usesBackdropPaint = false;
    mutable std::optional<Cached> m_cached;
    mutable History m_historyScratch;
    mutable std::vector<Step> m_steps;
};

} // namespace cutefish::scene
