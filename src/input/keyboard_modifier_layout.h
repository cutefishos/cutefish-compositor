// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <string_view>

#include "input/types.h"

namespace cutefish::input {

struct KeyboardIdentity {
    unsigned vendor = 0;
    std::string_view name;
};

// kernelSwapsAppleModifiers: hid_apple's swap_opt_cmd already reports Command as Alt.
// appleHost: virtual keyboards come from a Mac host, which sends Command as Meta.
KeyboardModifierLayout keyboardModifierLayout(const KeyboardIdentity &keyboard,
                                              bool kernelSwapsAppleModifiers, bool appleHost);

// Virtual machines on arm64 run almost only on Apple silicon hosts.
constexpr bool kVirtualKeyboardsComeFromAppleHost =
#if defined(__aarch64__)
        true;
#else
        false;
#endif

} // namespace cutefish::input
