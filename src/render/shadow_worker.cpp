// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/shadow_worker.h"

#include <cstdlib>
#include <cstring>

#include "base/thread_pool.h"
#include "render/renderer_choice.h"

namespace cutefish::render {

namespace {
constexpr size_t kKept = 96;
} // namespace

ShadowWorker &ShadowWorker::instance()
{
    static ShadowWorker worker;
    return worker;
}

bool ShadowWorker::enabled()
{
    static const bool on = [] {
        if (!hybridEnabled() || safeMode())
            return false;
        const char *choice = std::getenv("CUTEFISH_SHADOW");
        return !(choice && std::strcmp(choice, "gpu") == 0);
    }();
    return on;
}

std::optional<ui::Bitmap> ShadowWorker::find(const std::string &key)
{
    for (auto it = m_done.begin(); it != m_done.end(); ++it) {
        if (it->key != key)
            continue;
        m_done.splice(m_done.begin(), m_done, it);
        return m_done.front().bitmap;
    }
    return std::nullopt;
}

bool ShadowWorker::request(const std::string &key, const CpuShadowJob &job)
{
    if (m_running.count(key))
        return true;
    for (const Done &done : m_done) {
        if (done.key == key)
            return true;
    }
    // The result comes back to this thread's loop; with none, nothing can be
    // handed back and the caller draws the shadow itself.
    if (!base::EventLoop::current())
        return false;
    m_running.insert(key);
    base::ThreadPool::global()
            .run([job] { return renderCpuShadow(job); },
                 [this, key](ui::Bitmap bitmap) { finished(key, std::move(bitmap)); })
            .detach();
    return true;
}

void ShadowWorker::whenReady(const std::string &key, std::weak_ptr<void> owner,
                             std::function<void()> ready)
{
    if (!m_running.count(key))
        return;
    auto &waiters = m_waiters[key];
    // One call per owner is enough.
    for (const Waiter &waiter : waiters) {
        if (!waiter.owner.owner_before(owner) && !owner.owner_before(waiter.owner))
            return;
    }
    waiters.push_back({std::move(owner), std::move(ready)});
}

void ShadowWorker::finished(const std::string &key, ui::Bitmap bitmap)
{
    m_running.erase(key);
    if (!bitmap.isNull()) {
        m_done.push_front({key, std::move(bitmap)});
        while (m_done.size() > kKept)
            m_done.pop_back();
    }
    auto waiters = std::move(m_waiters[key]);
    m_waiters.erase(key);
    for (Waiter &waiter : waiters) {
        if (waiter.owner.lock())
            waiter.ready();
    }
}

} // namespace cutefish::render
