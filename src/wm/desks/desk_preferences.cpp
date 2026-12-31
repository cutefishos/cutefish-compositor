// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/wm/desks/desks_restore_util.cc
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#include "wm/desks/desk_preferences.h"

#include <algorithm>
#include <string>
#include <vector>

#include "base/auto_reset.h"
#include "base/json.h"
#include "core/main_loop.h"
#include "core/preferences.h"
#include "wm/desks/desk.h"
#include "wm/window_manager.h"

namespace cutefish::wm {

namespace {

const char kCount[] = "Desks/Count";
const char kActive[] = "Desks/Active";
// One entry per desk, empty for a desk with its default name.
const char kNames[] = "Desks/Names";
const char kIndependent[] = "Desks/Independent";
const char kOutputs[] = "Desks/Outputs";
const char kService[] = "org.cutefish.Desks1";
const char kPath[] = "/org/cutefish/Desks1";

using base::json::Value;

Value saveGroup(const std::vector<std::unique_ptr<Desk>> &desks, const Desk *active)
{
    Value::Array names;
    int index = 0;
    for (const auto &desk : desks) {
        if (desk.get() == active)
            index = int(names.size());
        names.emplace_back(desk->isNameSetByUser() ? desk->name() : std::string());
    }
    return Value::object({{"active", index}, {"names", std::move(names)}});
}

} // namespace

DeskPreferences::DeskPreferences(DesksController *desks)
    : DeskPreferences(desks, preferencesFile("compositor"))
{
    registerService();
}

DeskPreferences::DeskPreferences(DesksController *desks, const std::string &file)
    : m_desks(desks)
    , m_settings(file)
{
    restore();
    m_desks->addObserver(this);
}

DeskPreferences::~DeskPreferences()
{
    m_desks->removeObserver(this);
    if (m_service) {
        m_service.reset();
        if (auto *bus = base::dbus::Connection::session(core::mainLoop()))
            bus->releaseName(kService);
    }
}

void DeskPreferences::registerService()
{
    auto *bus = base::dbus::Connection::session(core::mainLoop());
    if (!bus)
        return;
    auto service = std::make_unique<base::dbus::Object>(bus, kPath, kService);
    service->addMethod("Independent", [this] { return m_desks->independent(); });
    service->addMethod("SetIndependent", [this](bool independent) {
        if (m_desks->windowManager()->allowsActivation())
            m_desks->setIndependent(independent);
        return m_desks->independent();
    });
    service->addSignal("IndependentChanged", "b", {"independent"});
    if (service->publish() && bus->requestName(kService))
        m_service = std::move(service);
}

void DeskPreferences::onDeskModeChanged()
{
    save();
    if (m_service)
        m_service->emitSignal("IndependentChanged", m_desks->independent());
}

void DeskPreferences::restore()
{
    const base::AutoReset restoring(m_restoring, true);
    const int count = std::clamp(int(m_settings.intValue(kCount, 1)), 1, DesksController::kMaxDesks);
    const std::vector<std::string> names = m_settings.stringListValue(kNames);
    while (int(m_desks->desks().size()) < count)
        m_desks->newDesk(DesksCreationRemovalSource::DesksRestore);
    for (int index = 0; index < count && index < int(names.size()); ++index) {
        if (!names[index].empty())
            m_desks->setDeskName(m_desks->deskAt(index), names[index]);
    }
    if (Desk *active = m_desks->deskAt(int(m_settings.intValue(kActive, 0))))
        m_desks->activateDesk(active, DesksSwitchSource::DeskRestored);

    const auto outputs = Value::parse(m_settings.stringValue(kOutputs));
    if (outputs) {
        for (const auto &[output, state] : outputs->toObject()) {
            if (output.empty())
                continue;
            const auto names = state["names"].toArray();
            const int count = std::min(int(names.size()), DesksController::kMaxDesks);
            if (!count)
                continue;
            auto &group = m_desks->m_outputGroups[output];
            for (int index = 0; index < count; ++index) {
                group.desks.push_back(std::make_unique<Desk>(m_desks, output));
                m_desks->setDeskName(group.desks.back().get(), names[index].toString());
            }
            const int active = std::clamp<int64_t>(state["active"].toInt(), 0, count - 1);
            group.active = group.desks[active].get();
            group.active->activate(false);
        }
    }
    m_desks->setIndependent(m_settings.boolValue(kIndependent));
}

void DeskPreferences::save()
{
    if (m_restoring)
        return;
    std::vector<std::string> names;
    for (const auto &desk : m_desks->m_shared.desks)
        names.push_back(desk->isNameSetByUser() ? desk->name() : std::string());
    m_settings.setValue(kCount, int(m_desks->m_shared.desks.size()));
    m_settings.setValue(kActive, m_desks->deskIndex(m_desks->m_shared.active));
    m_settings.setValue(kNames, names);
    m_settings.setValue(kIndependent, m_desks->independent());
    Value::Object outputs;
    for (const auto &[output, group] : m_desks->m_outputGroups)
        outputs.emplace_back(output, saveGroup(group.desks, group.active));
    m_settings.setValue(kOutputs, Value::object(std::move(outputs)).serialize());
    m_settings.sync();
}

} // namespace cutefish::wm
