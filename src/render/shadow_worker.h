// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "render/cpu_shadow.h"

namespace cutefish::render {

// Drop shadows drawn by a pool thread, so the GPU (and the frame) does not
// spend its time on them: a frame asks for a shadow, draws without it while
// the CPU makes it, and is repainted the moment it is there. The finished
// bitmaps are kept for every output's renderer to upload. Main thread only.
class ShadowWorker
{
public:
    static ShadowWorker &instance();

    // CUTEFISH_SHADOW=gpu, or CUTEFISH_HYBRID=off, keeps the GPU drawing them.
    static bool enabled();

    // A finished bitmap, without removing it.
    std::optional<ui::Bitmap> find(const std::string &key);

    // Starts `job` for `key` unless it is done or already running. False when
    // it cannot run (no event loop on this thread to hand the result back to).
    bool request(const std::string &key, const CpuShadowJob &job);

    // Calls `ready` when `key` is done, if `owner` is still alive by then.
    void whenReady(const std::string &key, std::weak_ptr<void> owner, std::function<void()> ready);

private:
    struct Done {
        std::string key;
        ui::Bitmap bitmap;
    };
    struct Waiter {
        std::weak_ptr<void> owner;
        std::function<void()> ready;
    };

    void finished(const std::string &key, ui::Bitmap bitmap);

    std::list<Done> m_done; // Most recently used first.
    std::set<std::string> m_running;
    std::map<std::string, std::vector<Waiter>> m_waiters;
};

} // namespace cutefish::render
