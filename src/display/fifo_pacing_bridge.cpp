// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/fifo_pacing_bridge.h"

#include "backend/drm/drm_output.h"
#include "base/auto_reset.h"
#include "compositor/compositor.h"

namespace cutefish::display {

struct FifoPacingBridge::Binding {
    std::vector<base::Subscription> subscriptions;
    std::optional<Route> route;
    std::string incarnation;
    uint64_t serial = 0;
    uint64_t lastCaptured = 0;
    std::map<uint64_t, compositor::Compositor::FifoOpportunity> tickets;

    bool capture(compositor::Compositor &compositor, uint64_t generation,
                 compositor::Compositor::FifoOpportunityKind kind)
    {
        if (incarnation.empty() || !generation || generation <= lastCaptured
            || !compositor.hasFifoBarriers())
            return false;
        lastCaptured = generation;
        auto ticket = compositor.captureFifoOpportunity(incarnation, generation, kind);
        if (ticket.empty())
            return false;
        return tickets.emplace(generation, std::move(ticket)).second;
    }

    bool settle(compositor::Compositor &compositor, uint64_t generation, bool latched)
    {
        if (auto ticket = tickets.extract(generation)) {
            compositor.completeFifoOpportunity(ticket.mapped(), incarnation, generation, latched);
            return true;
        }
        return false;
    }

    void discardTickets(compositor::Compositor &compositor)
    {
        while (!tickets.empty())
            settle(compositor, tickets.begin()->first, false);
    }

    void withdraw(compositor::Compositor &compositor)
    {
        discardTickets(compositor);
        incarnation.clear();
        serial = 0;
    }
};

FifoPacingBridge::FifoPacingBridge(compositor::Compositor &compositor)
    : m_compositor(compositor)
{
    m_requested = compositor.fifoOpportunityNeeded.connect([this](const std::string &owner) {
        if (m_publishing)
            return;
        for (const auto &[output, binding] : m_bindings) {
            if (binding->serial && binding->incarnation == owner) {
                output->requestFifoOpportunity();
                break;
            }
        }
    });
}

FifoPacingBridge::~FifoPacingBridge()
{
    m_requested.reset();
    publish({});
}

void FifoPacingBridge::bind(Output &output)
{
    auto [it, inserted] = m_bindings.try_emplace(&output);
    if (!inserted)
        return;
    auto &b = *(it->second = std::make_unique<Binding>());
    b.subscriptions.push_back(output.destroyed.connect([this, &output] {
        auto old = m_bindings.extract(&output);
        if (!old.empty())
            old.mapped()->withdraw(m_compositor);
        refresh();
    }));
    b.subscriptions.push_back(output.fifoPacingAvailabilityChanged.connect([this] { refresh(); }));
    b.subscriptions.push_back(output.fifoIdleOpportunity.connect([this, &output, &b](uint64_t g) {
        if (!m_publishing && b.serial && output.fifoSelectionAvailable(g)
            && b.capture(m_compositor, g, compositor::Compositor::FifoOpportunityKind::Idle))
            b.settle(m_compositor, g, true);
    }));
    b.subscriptions.push_back(output.fifoImageAccepted.connect([this, &output, &b](uint64_t g) {
        b.settle(m_compositor, g, !m_publishing && output.fifoPacingAvailable());
    }));
    b.subscriptions.push_back(output.frameDiscarded.connect([this, &output](uint64_t g) {
        discard(output, g);
    }));
    b.subscriptions.push_back(output.framePresented.connect([this, &output](uint32_t, uint64_t g) {
        // Never promote a missing acceptance into a latch on presentation.
        discard(output, g);
    }));
}

void FifoPacingBridge::discard(Output &output, uint64_t generation)
{
    auto &b = *m_bindings.at(&output);
    if (b.settle(m_compositor, generation, false) && !m_publishing
        && m_compositor.needsFifoOpportunity(b.incarnation))
        output.requestFifoOpportunity();
}

void FifoPacingBridge::publish(const Routes &routes)
{
    publishAfter([&] { return routes; });
}

void FifoPacingBridge::publishAfter(const std::function<Routes()> &install)
{
    const auto revision = ++m_publicationSerial;
    {
        const bool outer = !m_publishing;
        base::AutoReset<bool> transaction(m_publishing, true);
        if (outer) {
            m_compositor.pauseFifoPacing();
            for (auto &[output, b] : m_bindings) {
                b->discardTickets(m_compositor);
                output->setFifoRouteSerial(0);
            }
        }
        // Do not publish an empty set here: a logical-only republish is not
        // loss of every output, and must not clear committed surface barriers.
        auto routes = install();
        if (revision == m_publicationSerial)
            m_pendingRoutes = std::move(routes);
    }
    if (!m_publishing)
        installRoutes(std::exchange(m_pendingRoutes, {}));
}

void FifoPacingBridge::installRoutes(Routes routes)
{
    for (auto &[output, b] : m_bindings) {
        std::optional<Route> route;
        if (const auto found = routes.find(output); found != routes.end())
            route = found->second;
        if (b->route != route) {
            b->withdraw(m_compositor);
            output->setFifoRouteSerial(0);
            b->route = std::move(route);
        }
    }
    refresh(); // Reconcile every barrier once, against the complete new owner set.
    // A nested real flip or idle slot may have consumed an old request during
    // mapping publication. Re-arm only owners that still have a live barrier.
    if (m_compositor.hasFifoBarriers()) {
        for (const auto &[output, b] : m_bindings)
            if (b->serial && m_compositor.needsFifoOpportunity(b->incarnation))
                output->requestFifoOpportunity();
    }
}

void FifoPacingBridge::setBlocked(bool blocked)
{
    if (m_blocked != blocked) {
        m_blocked = blocked;
        refresh();
    }
}

void FifoPacingBridge::refresh()
{
    std::vector<compositor::Compositor::FifoPacingOutput> routes;
    for (auto &[output, b] : m_bindings) {
        if (m_blocked || !b->route || !output->fifoPacingAvailable()) {
            b->withdraw(m_compositor);
            output->setFifoRouteSerial(0);
            continue;
        }
        if (m_publishing)
            continue; // keep the old owner set until the new mapping is complete
        if (!b->serial) {
            b->serial = ++m_serial;
            b->incarnation = b->route->destination + ':' + std::to_string(b->serial);
        }
        output->setFifoRouteSerial(b->serial);
        routes.push_back({b->incarnation, b->route->bounds});
    }
    if (!m_publishing)
        m_compositor.setFifoPacingOutputs(std::move(routes));
}

uint64_t FifoPacingBridge::imageLease(Output &output, uint64_t generation) const
{
    if (m_publishing || !m_compositor.hasFifoBarriers() || !output.fifoSelectionAvailable(generation))
        return 0;
    return m_bindings.at(&output)->serial;
}

void FifoPacingBridge::imagePrepared(Output &output, uint64_t generation, uint64_t lease)
{
    if (!lease || m_publishing || !output.fifoSelectionAvailable(generation))
        return;
    auto &b = *m_bindings.at(&output);
    if (b.serial == lease
        && b.capture(m_compositor, generation, compositor::Compositor::FifoOpportunityKind::Image)
        && !output.noteFifoSelection(generation))
        discard(output, generation);
}

} // namespace cutefish::display
