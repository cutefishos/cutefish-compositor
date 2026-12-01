// SPDX-License-Identifier: BSD-3-Clause
#include "schema.h"
#include "base/dbus.h"
#include "ui/application.h"
#include "ui/window.h"
#include "ui/window_header.h"
#include "ui/layout.h"
#include "ui/scroll_view.h"
#include "ui/label.h"
#include "ui/slider.h"
#include "ui/switch.h"
#include "ui/button.h"
#include "ui/text_field.h"
#include <sstream>
#include <map>
#include <cmath>

using namespace cutefish;
using namespace cutefish::crystal;
int main(int argc, char **argv) {
    ui::Application app(argc, argv);
    app.setApplicationId("org.cutefish.CrystalGlass.Settings");
    ui::Window window;
    window.setTitle("Crystal Glass Settings");
    window.resize({660, 780}); window.setMinimumSize({520, 420});
    window.onCloseRequested = [&] { app.quit(); };
    auto root = std::make_unique<ui::Column>();
    auto header = root->addChild<ui::WindowHeader>();
    // WindowHeader's size hint has zero width; its buttons need a hit-testable area.
    header->setLayoutHints({.fillWidth = true});
    header->setContent<ui::Label>("Crystal Glass Settings");
    auto scroll = root->addChild<ui::ScrollView>();
    scroll->setLayoutHints({.fillWidth = true, .fillHeight = true});
    auto content = scroll->setContent<ui::Column>();
    content->setSpacing(10); content->setMargins({24, 16, 24, 24});
    auto status = content->addChild<ui::Label>();
    status->setWrap(true); status->setLayoutHints({.fillWidth = true});
    auto enabled = content->addChild<ui::Switch>("Activar efectos");
    auto material = content->addChild<ui::Switch>("Material Crystal Glass");
    auto backgroundOnly = content->addChild<ui::Switch>("Fondos grises y negros; proteger contenido (aproximado)");
    backgroundOnly->setToolTip("Vuelve translúcidos los fondos grises y negros. Protege los colores, el detalle y los vídeos recibidos por separado; las zonas grises lisas de imágenes pueden verse afectadas.");
    auto presets = content->addChild<ui::Row>(); presets->setSpacing(8);
    auto bus = base::dbus::Connection::session();
    auto call = [&](const std::string &method, const std::string *json = nullptr) {
        if (!bus) return base::dbus::Reply({}, {"Disconnected", "No hay bus de sesión"});
        auto message = bus->newMethodCall(serviceName, objectPath, serviceName, method);
        if (json) message.append(*json);
        return bus->call(message, std::chrono::seconds(2));
    };
    std::map<std::string, std::pair<ui::Slider *, ui::Label *>> sliders;
    for (const auto &p : parameters) {
        auto row = content->addChild<ui::Row>();
        row->setLayoutHints({.fillWidth = true}); row->setSpacing(12);
        row->addChild<ui::Label>(p.label)->setLayoutHints({.preferredWidth = 210});
        auto slider = row->addChild<ui::Slider>();
        slider->setRange(0, 100); slider->setStepSize(1);
        slider->setLayoutHints({.fillWidth = true});
        slider->setValueToolTip([](double v) { return std::to_string(int(std::lround(v))) + " %"; });
        auto value = row->addChild<ui::Label>(); value->setLayoutHints({.preferredWidth = 48});
        sliders[p.key] = {slider, value};
    }
    content->addChild<ui::Label>("Excluir application IDs (separados por espacios)");
    auto excluded = content->addChild<ui::TextField>();
    excluded->setLayoutHints({.fillWidth = true});
    excluded->setPlaceholder("org.example.App chromium");
    auto apply = content->addChild<ui::Button>("Guardar exclusiones");
    auto reset = content->addChild<ui::Button>("Restaurar valores predeterminados");
    auto retry = content->addChild<ui::Button>("Volver a conectar / actualizar");
    auto refresh = [&] {
        auto reply = call("GetSettings");
        auto text = reply.value<std::string>();
        auto values = text ? Value::parse(*text) : std::nullopt;
        if (!values || !valid(*values)) {
            status->setText("No se puede conectar a Crystal Glass. Comprueba que el compositor compatible está en esta sesión.");
            enabled->setEnabled(false); material->setEnabled(false); backgroundOnly->setEnabled(false); presets->setEnabled(false);
            for (auto &[key, controls] : sliders) controls.first->setEnabled(false);
            apply->setEnabled(false); reset->setEnabled(false);
            return;
        }
        status->setText("Los cambios se aplican y guardan inmediatamente.");
        enabled->setEnabled(true); material->setEnabled(true); backgroundOnly->setEnabled(true); presets->setEnabled(true);
        apply->setEnabled(true); reset->setEnabled(true);
        enabled->setChecked((*values)["enabled"].toBool());
        material->setChecked((*values)["material"].toBool());
        backgroundOnly->setChecked((*values)["backgroundOnly"].toBool());
        for (auto &[key, controls] : sliders) {
            controls.first->setEnabled(true);
            double v = (*values)[key].toDouble();
            controls.first->setValue(v); controls.second->setText(std::to_string(int(std::lround(v))) + " %");
        }
        std::string ids;
        for (const auto &id : (*values)["excludedApplications"].toArray()) {
            if (!ids.empty()) ids += " "; ids += id.toString();
        }
        // Keep an unfinished application-ID edit while external settings change.
        if (!excluded->hasFocus()) excluded->setText(ids);
    };
    auto update = [&](Value value) {
        auto json = value.serialize(); auto reply = call("UpdateSettings", &json);
        bool success = reply.value<bool>().value_or(false);
        if (success) refresh();
        else status->setText("No se pudo guardar: datos inválidos, servicio desconectado o configuración no escribible.");
    };
    enabled->onToggled = [&](bool v) { update(Value::object({{"enabled", v}})); };
    material->onToggled = [&](bool v) { update(Value::object({{"material", v}})); };
    backgroundOnly->onToggled = [&](bool v) { update(Value::object({{"backgroundOnly", v}})); };
    for (const auto &p : parameters) {
        std::string key = p.key;
        sliders[key].first->onMoved = [&, key](double v) { update(Value::object({{key, std::round(v)}})); };
    }
    for (std::string name : {"Crystal", "Soft", "Prism"})
        presets->addChild<ui::Button>(name)->onClicked = [&, name] {
            // Profiles adjust only visual values, preserving exclusions and switches.
            auto visual = Value::object(); auto values = profile(name);
            for (const auto &p : parameters) visual.insert(p.key, values[p.key]);
            update(visual);
        };
    apply->onClicked = [&] {
        std::istringstream stream(excluded->text()); std::string id; Value::Array ids;
        while (stream >> id) ids.emplace_back(id);
        update(Value::object({{"excludedApplications", Value(std::move(ids))}}));
    };
    reset->onClicked = [&] {
        if (call("Reset").value<bool>().value_or(false)) { excluded->setText(""); refresh(); }
        else status->setText("No se pudieron restaurar los valores predeterminados.");
    };
    retry->onClicked = refresh;
    base::dbus::Match subscription;
    if (bus) subscription = bus->subscribe({.sender = serviceName, .path = objectPath,
        .interface = serviceName, .member = "SettingsChanged"}, [&](const auto &) { refresh(); });
    refresh();
    window.setContentView(std::move(root)); window.show();
    return app.run();
}
