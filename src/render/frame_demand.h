// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

namespace cutefish::render {

// Work owed by an output at its next scheduled frame opportunity.
enum class FrameDemand {
    None,
    CallbacksOnly, // Complete committed frame callbacks without drawing or presenting.
    Draw,          // Content, presentation feedback, or a forced display update.
};

} // namespace cutefish::render
