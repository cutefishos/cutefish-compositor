# On its own, because the login and lock screens write their date with it too.
add_library(cutefish-shell-clock-format STATIC clock_format.cpp clock_format.h)
target_link_libraries(cutefish-shell-clock-format PUBLIC cutefish-shell-common)

add_library(cutefish-shell-menubar STATIC
    app_menu_registrar.cpp
    app_menu_registrar.h
    application_menu.cpp
    application_menu.h
    battery.cpp
    battery.h
    brightness.cpp
    brightness.h
    dbus_menu.cpp
    dbus_menu.h
    gtk_menu.cpp
    gtk_menu.h
    gtk_settings.cpp
    gtk_settings.h
    mpris.cpp
    mpris.h
    power_actions.cpp
    power_actions.h
    menu_bar.cpp
    menu_bar.h
    status_notifier_item.cpp
    status_notifier_item.h
    status_notifier_watcher.cpp
    status_notifier_watcher.h
    system_tray_model.cpp
    system_tray_model.h
    vpn_notifier.cpp
    vpn_notifier.h
    wireless_status.cpp
    wireless_status.h
)
target_link_libraries(cutefish-shell-menubar PUBLIC cutefish-shell-clock-format cutefish-shell-common Cutefish::UPowerClient
    Cutefish::PowerProfilesClient Cutefish::NetworkManagerClient)
