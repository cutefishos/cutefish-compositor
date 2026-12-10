// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SCENE_ANIMATION_TYPES_H_
#define CUTEFISH_SCENE_ANIMATION_TYPES_H_

namespace cutefish::scene {

enum class MinimizeEffect : int {
    Scale = 0,
    Genie = 1,
};

enum class MinimizeEdge : int {
    Bottom = 0,
    Left = 1,
    Right = 2,
};

constexpr MinimizeEffect minimizeEffectFromInt(int value)
{
    return value == int(MinimizeEffect::Genie) ? MinimizeEffect::Genie : MinimizeEffect::Scale;
}

// Maps DockSettings::Direction values (0 Left, 1 Bottom, 2 Right) to their screen edge.
constexpr MinimizeEdge minimizeEdgeFromDockDirection(int direction)
{
    switch (direction) {
    case 0:
        return MinimizeEdge::Left;
    case 2:
        return MinimizeEdge::Right;
    default:
        return MinimizeEdge::Bottom;
    }
}

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_ANIMATION_TYPES_H_
