// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/sub_surface.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#pragma once

#include <memory>

#include "base/geometry.h"

namespace cutefish::compositor {

class Surface;

// The protocol resource owns this role object.
class SubSurface
{
public:
    static std::unique_ptr<SubSurface> create(Surface* surface, Surface* parent,
                                              bool *resourceExhausted = nullptr);
    ~SubSurface();
    SubSurface(const SubSurface&) = delete;
    SubSurface& operator=(const SubSurface&) = delete;

    Surface* surface() const { return m_surface; }

    Surface* parent() const { return m_parent; }

    void setPosition(const base::Point& position);
    bool placeAbove(Surface* reference);
    bool placeBelow(Surface* reference);
    bool setCommitBehavior(bool synchronized);
    // Once commits before it are applied.
    void applyCommitBehavior(bool synchronized);
    bool isSurfaceSynchronized() const;
    void onSurfaceDestroying(Surface* surface);

private:
    SubSurface(Surface* surface, Surface* parent);
    Surface* m_surface;
    Surface* m_parent;
    bool m_isSynchronized = true;
};
} // namespace cutefish::compositor
