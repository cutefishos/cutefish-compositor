// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_CORE_LOOK_H_
#define CUTEFISH_CORE_LOOK_H_

#include <array>
#include <optional>
#include <string>

namespace cutefish {

// A value at the clear, default and tinted ends of the dock's glass tint.
struct TintRamp
{
    double clear = 0;
    double middle = 0;
    double tinted = 0;

    bool operator==(const TintRamp &) const = default;
};

// Straight, each component from 0 to 1.
struct GlassColor
{
    double red = 0;
    double green = 0;
    double blue = 0;
    double alpha = 0;

    bool operator==(const GlassColor &) const = default;
};

// The dock's glass: its values follow the dock's glass tint setting.
struct DockMaterial
{
    std::optional<TintRamp> blur;
    std::optional<TintRamp> refraction;
    std::optional<double> chroma;
    std::optional<TintRamp> saturation;
    std::optional<double> rim;
    std::optional<double> bevel;
    // Blended premultiplied from end to end.
    std::optional<std::array<GlassColor, 3>> tintLight;
    std::optional<std::array<GlassColor, 3>> tintDark;

    bool operator==(const DockMaterial &) const = default;
};

struct GlassMaterial
{
    std::optional<double> blur;
    std::optional<double> refraction;
    std::optional<double> chroma;
    std::optional<double> saturation;
    std::optional<double> rim;
    std::optional<double> bevel;
    std::optional<GlassColor> tintLight;
    std::optional<GlassColor> tintDark;

    bool operator==(const GlassMaterial &) const = default;
};

struct DockStyle
{
    DockMaterial material;
    // The floating dock's corner radius as a fraction of its thickness.
    std::optional<double> radius;
    std::optional<double> shadow;

    bool operator==(const DockStyle &) const = default;
};

struct ComponentStyle
{
    GlassMaterial material;
    // Logical pixels.
    std::optional<double> radius;
    // Only for a component that owns its shadow.
    std::optional<double> shadow;

    bool operator==(const ComponentStyle &) const = default;
};

// Where the OSD shows a level.
enum class OsdPosition {
    // At the top of the screen, centred under the bar.
    Top,
    // Hung under the bar's item the level belongs to, as a slider module of
    // the Control Center's.
    BarItem,
};

struct OsdStyle : ComponentStyle
{
    OsdPosition position = OsdPosition::Top;

    bool operator==(const OsdStyle &) const = default;
};

// The compositor-drawn shell components' styles; an unset value keeps the
// built-in one.
struct ShellStyle
{
    DockStyle dock;
    ComponentStyle dockTooltip;
    ComponentStyle menubarPanel;
    ComponentStyle controlCenter;
    OsdStyle osd;

    bool operator==(const ShellStyle &) const = default;
};

// What the active look pack chose; an absent, unknown or out of range value
// keeps the built-in look.
struct Look
{
    ShellStyle style;

    bool operator==(const Look &) const = default;
};

// id is "<owner>/<repo>" as the Appearance service gives it; empty is the
// built-in look.
Look readLook(const std::string &id);

Look readLookFile(const std::string &path);

} // namespace cutefish

#endif // CUTEFISH_CORE_LOOK_H_
