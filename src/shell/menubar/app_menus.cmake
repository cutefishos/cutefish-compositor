find_package(CutefishClients REQUIRED COMPONENTS accounts)

add_library(cutefish-shell-app-menus STATIC
    src/shell/menubar/about_dialog.cpp
    src/shell/menubar/about_dialog.h
    src/shell/menubar/app_menus_model.cpp
    src/shell/menubar/app_menus_model.h
    src/shell/menubar/app_menus_view.cpp
    src/shell/menubar/app_menus_view.h
    src/shell/menubar/computer_info.cpp
    src/shell/menubar/computer_info.h
)
target_link_libraries(cutefish-shell-app-menus PUBLIC cutefish-shell cutefish-shell-menubar
    cutefish-shell-menubar-view Cutefish::AccountsClient)
target_link_libraries(cutefish-compositor PRIVATE cutefish-shell-app-menus)
