// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_RENDER_EFFECT_LEVEL_H_
#define CUTEFISH_RENDER_EFFECT_LEVEL_H_

namespace cutefish::render {

// What the user asked of the desktop effects (Settings, Appearance, Desktop
// Effects): the numbers are what the settings store.
enum class EffectLevel
{
    // The quality governor decides: effects drop to their cheap forms when frames
    // run long and come back when they do not.
    Auto = 0,
    // Every effect at full quality whatever the frames cost.
    Full = 1,
    // The cheap forms always: half resolution for the blur at most, no halo around
    // the glass, one ray through its lens.
    Performance = 2,
};

inline EffectLevel &effectLevel()
{
    static EffectLevel level = EffectLevel::Auto;
    return level;
}

// What a stored number means; a number this knows nothing of is Auto.
inline EffectLevel effectLevelFromNumber(int value)
{
    return value == 1 ? EffectLevel::Full : value == 2 ? EffectLevel::Performance : EffectLevel::Auto;
}

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_EFFECT_LEVEL_H_
