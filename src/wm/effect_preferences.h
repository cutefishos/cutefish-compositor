// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_WM_EFFECT_PREFERENCES_H_
#define CUTEFISH_WM_EFFECT_PREFERENCES_H_

namespace cutefish::wm {

// compositor.conf's [Effects].
struct EffectPreferences {
    double genieDurationMs = 490;
    double genieGridResolution = 30;
};

// Read again only when the file has changed since.
const EffectPreferences &effectPreferences();

} // namespace cutefish::wm

#endif // CUTEFISH_WM_EFFECT_PREFERENCES_H_
