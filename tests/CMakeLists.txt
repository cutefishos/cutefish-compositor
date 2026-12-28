find_package(GTest)
if(NOT GTest_FOUND)
    message(FATAL_ERROR "BUILD_TESTING=ON needs GoogleTest (Debian: libgtest-dev)")
endif()
pkg_check_modules(WaylandClient REQUIRED IMPORTED_TARGET wayland-client)

add_library(cutefish-test-loop STATIC loop_test_util.cpp)
target_link_libraries(cutefish-test-loop PUBLIC cutefish-core)

# cutefish_add_test(name libraries...)
function(cutefish_add_test name)
    add_executable(${name} ${name}.cpp gtest_toolkit_main.cpp)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${name} PRIVATE GTest::gtest cutefish-core cutefish-test-loop
        ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
endfunction()

cutefish_add_test(main_loop_test cutefish-toolkit-host)
cutefish_add_test(core_test)
target_sources(core_test PRIVATE ${PROJECT_SOURCE_DIR}/src/core/compositor_options.cpp)
target_compile_definitions(core_test PRIVATE
    CUTEFISH_PORTAL_BACKEND="${CMAKE_INSTALL_FULL_LIBEXECDIR}/xdg-desktop-portal-cutefish"
    CUTEFISH_SCREEN_RECORDER="${CMAKE_INSTALL_FULL_LIBEXECDIR}/cutefish-screenrecorder"
    CUTEFISH_BINDIR="${CMAKE_INSTALL_FULL_BINDIR}")

cutefish_add_test(image_capture_test cutefish-compositor-core cutefish-session PkgConfig::WaylandClient)
cutefish_add_test(serial_tracker_test cutefish-wayland)
cutefish_add_test(client_tracker_test cutefish-wayland)
cutefish_add_test(wayland_server_test cutefish-wayland PkgConfig::WaylandClient)
cutefish_add_test(scene_test cutefish-scene)
cutefish_add_test(fifo_barrier_test)
cutefish_add_test(shm_pool_test cutefish-compositor-core)
cutefish_add_test(buffer_test cutefish-compositor-core)
cutefish_add_test(surface_test cutefish-compositor-core)
cutefish_add_test(wayland_protocol_test cutefish-compositor-core cutefish-wayland-dmabuf
    PkgConfig::WaylandClient)
cutefish_add_test(xkb_tracker_test cutefish-input)
cutefish_add_test(key_translator_test cutefish-input)
cutefish_add_test(keyboard_modifier_layout_test cutefish-input)
cutefish_add_test(input_test cutefish-input)
cutefish_add_test(vt_switch_test cutefish-input)
cutefish_add_test(computer_control_test cutefish-computer-control)
cutefish_add_test(remembered_apps_test cutefish-computer-control)
cutefish_add_test(touch_test cutefish-input)
foreach(test pointer_acceleration_test touchpad_click_test)
    add_executable(${test} ${test}.cpp)
    target_link_libraries(${test} PRIVATE cutefish-mouse-settings GTest::gtest_main)
    add_test(NAME ${test} COMMAND ${test})
endforeach()
add_executable(mouse_settings_test mouse_settings_test.cpp)
target_include_directories(mouse_settings_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mouse_settings_test PRIVATE cutefish-mouse-settings GTest::gtest_main)
add_test(NAME mouse_settings_test COMMAND mouse_settings_test)
add_executable(touchpad_settings_test touchpad_settings_test.cpp)
target_include_directories(touchpad_settings_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(touchpad_settings_test PRIVATE cutefish-mouse-settings GTest::gtest_main)
add_test(NAME touchpad_settings_test COMMAND touchpad_settings_test)
add_executable(touchscreen_settings_test touchscreen_settings_test.cpp)
target_include_directories(touchscreen_settings_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(touchscreen_settings_test PRIVATE cutefish-mouse-settings GTest::gtest_main)
add_test(NAME touchscreen_settings_test COMMAND touchscreen_settings_test)
add_executable(keyboard_settings_test keyboard_settings_test.cpp)
target_include_directories(keyboard_settings_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(keyboard_settings_test PRIVATE cutefish-keyboard-settings GTest::gtest_main)
add_test(NAME keyboard_settings_test COMMAND keyboard_settings_test)
cutefish_add_test(drm_selection_test cutefish-backend)
cutefish_add_test(drm_properties_test cutefish-backend)
add_executable(drm_flip_timestamp_test drm_flip_timestamp_test.cpp)
target_include_directories(drm_flip_timestamp_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(drm_flip_timestamp_test PRIVATE PkgConfig::Libdrm GTest::gtest_main)
add_test(NAME drm_flip_timestamp_test COMMAND drm_flip_timestamp_test)
add_executable(drm_vrr_faults_test drm_vrr_faults_test.cpp)
target_include_directories(drm_vrr_faults_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(drm_vrr_faults_test PRIVATE GTest::gtest_main)
add_test(NAME drm_vrr_faults_test COMMAND drm_vrr_faults_test)
cutefish_add_test(drm_configuration_planner_test cutefish-fake-drm)
cutefish_add_test(drm_multi_device_planner_test cutefish-backend)
cutefish_add_test(drm_hotplug_monitor_test cutefish-backend)
cutefish_add_test(amdgpu_boost_test cutefish-backend)
cutefish_add_test(gpu_boost_policy_test cutefish-backend)
cutefish_add_test(libseat_session_test cutefish-backend)

add_executable(cutefish-shm-demo manual/shm_client.cpp)
target_link_libraries(cutefish-shm-demo PRIVATE PkgConfig::WaylandClient)

cutefish_add_test(sub_surface_test cutefish-compositor-core)
cutefish_add_test(wm_test cutefish-wm)
cutefish_add_test(subsurface_output_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
cutefish_add_test(seat_protocol_test cutefish-wayland-input cutefish-wm
    PkgConfig::WaylandClient PkgConfig::Xkbcommon)
cutefish_add_test(xdg_positioner_test cutefish-wayland-shell)
cutefish_add_test(shell_surface_test cutefish-decoration)
cutefish_add_test(shell_surface_crossfade_test cutefish-decoration)
cutefish_add_test(shell_surface_multi_display_test cutefish-decoration)
cutefish_add_test(shell_surface_popup_test cutefish-decoration)
cutefish_add_test(shell_surface_shadow_test cutefish-decoration)
cutefish_add_test(decoration_test cutefish-decoration)
cutefish_add_test(decoration_look_test cutefish-decoration)
cutefish_add_test(text_test cutefish-decoration PkgConfig::TitleText)
cutefish_add_test(xdg_shell_protocol_test cutefish-wayland-shell cutefish-wayland-input
    cutefish-wayland-private-shell PkgConfig::WaylandClient)
cutefish_add_test(status_item_protocol_test cutefish-wayland-shell cutefish-wayland-input
    PkgConfig::WaylandClient)
cutefish_add_test(main_menu_protocol_test cutefish-wayland-shell cutefish-wayland-input
    PkgConfig::WaylandClient)
cutefish_add_test(gtk_shell_protocol_test cutefish-wayland-shell PkgConfig::WaylandClient)
cutefish_add_test(protocol_binding_test cutefish-wayland-globals PkgConfig::WaylandClient)
set_tests_properties(protocol_binding_test PROPERTIES TIMEOUT 60)
# CUTEFISH_LIBFUZZER needs clang.
option(CUTEFISH_LIBFUZZER "Build protocol_fuzzer for libFuzzer" OFF)
add_executable(protocol_fuzzer protocol_fuzzer.cpp)
target_include_directories(protocol_fuzzer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(protocol_fuzzer PRIVATE cutefish-wayland-globals PkgConfig::WaylandClient)
if(CUTEFISH_LIBFUZZER)
    target_compile_definitions(protocol_fuzzer PRIVATE CUTEFISH_LIBFUZZER)
    target_compile_options(protocol_fuzzer PRIVATE -fsanitize=fuzzer,address)
    target_link_options(protocol_fuzzer PRIVATE -fsanitize=fuzzer,address)
else()
    add_test(NAME protocol_fuzzer COMMAND protocol_fuzzer)
    set_tests_properties(protocol_fuzzer PROPERTIES TIMEOUT 300)
endif()
cutefish_add_test(xdg_foreign_protocol_test cutefish-wayland-shell cutefish-wayland-input
    PkgConfig::WaylandClient)
cutefish_add_test(xdg_toplevel_drag_protocol_test cutefish-wayland-shell cutefish-wayland-input
    PkgConfig::WaylandClient)
cutefish_add_test(foreign_toplevel_list_test cutefish-wayland-private-shell cutefish-input
    cutefish-compositor-core PkgConfig::WaylandClient)
cutefish_add_test(private_shell_protocol_test cutefish-wayland-private-shell
    cutefish-wayland-shell cutefish-wayland-input PkgConfig::WaylandClient)
cutefish_add_test(work_area_test cutefish-wm)
cutefish_add_test(dock_layout_test cutefish-wm)
cutefish_add_test(session_lock_test cutefish-session cutefish-wm cutefish-scene cutefish-decoration)
cutefish_add_test(lock_wallpaper_test cutefish-session cutefish-scene)
cutefish_add_test(accelerator_test cutefish-accelerators cutefish-session cutefish-wm
    cutefish-scene)
cutefish_add_test(accelerator_dispatch_test cutefish-accelerators cutefish-session cutefish-wm
    cutefish-scene)
cutefish_add_test(accelerator_switching_test cutefish-accelerators cutefish-session cutefish-wm
    cutefish-scene)
cutefish_add_test(xdg_decoration_protocol_test cutefish-wayland-shell cutefish-wayland-input
    cutefish-decoration PkgConfig::WaylandClient)
add_executable(cutefish-subsurface-demo manual/subsurface_client.cpp)
target_link_libraries(cutefish-subsurface-demo PRIVATE PkgConfig::WaylandClient)

add_executable(cutefish-xdg-demo manual/xdg_client.cpp)
target_link_libraries(cutefish-xdg-demo PRIVATE PkgConfig::WaylandClient cutefish-protocols)

add_executable(cutefish-decoration-demo manual/decoration_client.cpp)
target_link_libraries(cutefish-decoration-demo
    PRIVATE PkgConfig::WaylandClient cutefish-protocols)

add_executable(cutefish-shell-session-launcher manual/shell_session_launcher.cpp)

add_executable(cutefish-input-demo manual/input_client.cpp)
target_link_libraries(cutefish-input-demo PRIVATE PkgConfig::WaylandClient PkgConfig::Xkbcommon)
target_compile_definitions(subsurface_output_protocol_test PRIVATE
    SUBSURFACE_DEMO_PATH="$<TARGET_FILE:cutefish-subsurface-demo>")
add_dependencies(subsurface_output_protocol_test cutefish-subsurface-demo)

cutefish_add_test(output_scheduler_test cutefish-output-scheduler cutefish-compositor-core cutefish-decoration)
add_executable(frame_rate_cap_test frame_rate_cap_test.cpp)
target_link_libraries(frame_rate_cap_test PRIVATE cutefish-output-scheduler GTest::gtest_main)
add_test(NAME frame_rate_cap_test COMMAND frame_rate_cap_test)
add_executable(output_scheduler_metrics_test output_scheduler_metrics_test.cpp)
target_link_libraries(output_scheduler_metrics_test PRIVATE cutefish-output-scheduler GTest::gtest_main)
add_test(NAME output_scheduler_metrics_test COMMAND output_scheduler_metrics_test)
add_executable(adaptive_scheduler_test adaptive_scheduler_test.cpp)
target_link_libraries(adaptive_scheduler_test PRIVATE cutefish-output-scheduler GTest::gtest_main)
add_test(NAME adaptive_scheduler_test COMMAND adaptive_scheduler_test)

cutefish_add_test(clipboard_protocol_test cutefish-wayland-input PkgConfig::WaylandClient)
set_tests_properties(clipboard_protocol_test PROPERTIES TIMEOUT 30)

cutefish_add_test(selection_test cutefish-input)

cutefish_add_test(dmabuf_test cutefish-wayland-dmabuf cutefish-compositor-core
    PkgConfig::WaylandClient PkgConfig::Libdrm)

cutefish_add_test(shadow_test cutefish-decoration)
cutefish_add_test(shadow_controller_test cutefish-decoration)
cutefish_add_test(shadow_pixel_test cutefish-decoration cutefish-render)
set_tests_properties(shadow_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")

cutefish_add_test(motion_test cutefish-scene)
cutefish_add_test(window_animation_test cutefish-scene)
cutefish_add_test(genie_test cutefish-scene)
cutefish_add_test(effect_preferences_test cutefish-wm)
cutefish_add_test(screen_transition_node_test cutefish-scene)
cutefish_add_test(desk_switch_node_test cutefish-scene)
cutefish_add_test(desks_test cutefish-wm)
cutefish_add_test(overview_layout_test cutefish-wm)
cutefish_add_test(overview_node_test cutefish-scene)
cutefish_add_test(overview_test cutefish-wm)
cutefish_add_test(show_desktop_test cutefish-wm)
cutefish_add_test(hot_corner_test cutefish-accelerators)
cutefish_add_test(menu_shortcut_test cutefish-accelerators)

cutefish_add_test(cursor_test cutefish-cursor)
cutefish_add_test(output_cursor_router_test cutefish-cursor)

cutefish_add_test(overlay_candidate_test cutefish-scene)
cutefish_add_test(plane_assignment_test cutefish-backend PkgConfig::Libdrm)
cutefish_add_test(sync_fence_test cutefish-sync cutefish-compositor-core)
cutefish_add_test(commit_readiness_test cutefish-sync cutefish-compositor-core)

add_library(cutefish-fake-drm STATIC fake_drm_device.cpp fake_drm_device.h)
target_include_directories(cutefish-fake-drm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cutefish-fake-drm PUBLIC cutefish-backend PkgConfig::Libdrm)

cutefish_add_test(scanout_test cutefish-fake-drm cutefish-compositor-core)
cutefish_add_test(atomic_plane_set_test cutefish-fake-drm)
cutefish_add_test(hardware_cursor_test cutefish-fake-drm cutefish-cursor cutefish-session)
cutefish_add_test(atomic_cursor_test cutefish-fake-drm cutefish-cursor)

cutefish_add_test(window_hints_protocol_test cutefish-wayland-shell PkgConfig::WaylandClient)
cutefish_add_test(surface_blur_protocol_test cutefish-wayland-shell PkgConfig::WaylandClient)
cutefish_add_test(ext_background_effect_protocol_test cutefish-wayland-shell PkgConfig::WaylandClient)

cutefish_add_test(dnd_protocol_test cutefish-cursor cutefish-wayland-input
    cutefish-wayland-private-shell PkgConfig::WaylandClient)

cutefish_add_test(data_control_protocol_test cutefish-wayland-input cutefish-wayland-private-shell
    cutefish-wayland-shell PkgConfig::WaylandClient)

cutefish_add_test(dnd_toolkit_test cutefish-wayland-input cutefish-wayland-shell PkgConfig::WaylandClient)
target_compile_definitions(dnd_toolkit_test PRIVATE GTK_DND_CLIENT="${CMAKE_CURRENT_SOURCE_DIR}/dnd/gtk_client.py")
set_tests_properties(dnd_toolkit_test PROPERTIES TIMEOUT 70)

set_tests_properties(private_shell_protocol_test PROPERTIES TIMEOUT 60)

cutefish_add_test(viewporter_test cutefish-compositor-core)
cutefish_add_test(viewporter_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
set_tests_properties(viewporter_protocol_test PROPERTIES TIMEOUT 30)
cutefish_add_test(single_pixel_buffer_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
set_tests_properties(single_pixel_buffer_protocol_test PROPERTIES TIMEOUT 30)
cutefish_add_test(content_type_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
set_tests_properties(content_type_protocol_test PROPERTIES TIMEOUT 30)
cutefish_add_test(fifo_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
set_tests_properties(fifo_protocol_test PROPERTIES TIMEOUT 60)
cutefish_add_test(commit_timing_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
set_tests_properties(commit_timing_protocol_test PROPERTIES TIMEOUT 60)
cutefish_add_test(viewporter_pixel_test cutefish-compositor-core cutefish-input cutefish-render
    PkgConfig::Gbm PkgConfig::Libdrm)
set_tests_properties(viewporter_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")

cutefish_add_test(fractional_scale_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
set_tests_properties(fractional_scale_protocol_test PROPERTIES TIMEOUT 30)

cutefish_add_test(fractional_scale_pixel_test cutefish-compositor-core cutefish-render)
set_tests_properties(fractional_scale_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")

cutefish_add_test(output_scale_test cutefish-input)
cutefish_add_test(display_types_test cutefish-display)
cutefish_add_test(edid_test cutefish-display)
cutefish_add_test(display_preferences_test cutefish-display)
cutefish_add_test(startup_refresh_trial_test cutefish-display)
cutefish_add_test(look_test cutefish-core)
cutefish_add_test(recommended_scale_test cutefish-display)
cutefish_add_test(display_transform_test cutefish-display)
cutefish_add_test(mirror_transform_test cutefish-display)
cutefish_add_test(display_layout_test cutefish-display)
cutefish_add_test(chromeos_display_layout_test cutefish-display)
cutefish_add_test(display_configuration_validator_test cutefish-display)
cutefish_add_test(display_manager_test cutefish-display)
cutefish_add_test(idle_power_policy_test)
cutefish_add_test(native_display_delegate_test cutefish-display)
target_sources(native_display_delegate_test PRIVATE
    fake_native_display_delegate.cpp fake_native_display_delegate.h)
cutefish_add_test(display_configuration_controller_test cutefish-display)
target_sources(display_configuration_controller_test PRIVATE
    fake_native_display_delegate.cpp fake_native_display_delegate.h)
cutefish_add_test(night_light_test cutefish-display)
cutefish_add_test(display_config_service_test cutefish-display-ipc)
target_sources(display_config_service_test PRIVATE
    fake_native_display_delegate.cpp fake_native_display_delegate.h)

cutefish_add_test(presentation_test cutefish-compositor-core)
cutefish_add_test(presentation_protocol_test cutefish-compositor-core PkgConfig::WaylandClient)
add_executable(cutefish-presentation-client manual/presentation_client.cpp)
target_link_libraries(cutefish-presentation-client PRIVATE cutefish-protocols PkgConfig::WaylandClient)

cutefish_add_test(drm_output_test cutefish-display-runtime cutefish-fifo-pacing cutefish-backend cutefish-compositor-core PkgConfig::WaylandClient)
target_sources(drm_output_test PRIVATE fake_drm_device.cpp)
# This suite also exercises the private native route, each with a fresh EGL
# fixture and bounded nested event loops.
set_tests_properties(drm_output_test PROPERTIES TIMEOUT 180 ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")

cutefish_add_test(window_visual_test cutefish-decoration)
cutefish_add_test(window_visual_pixel_test cutefish-decoration cutefish-render)
set_tests_properties(window_visual_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
add_executable(toolkit-resize-client visuals/toolkit_client.cpp)
target_link_libraries(toolkit-resize-client PRIVATE Cutefish::Toolkit)
# The GTK clients activate portal and gvfs services on the session bus.
cutefish_add_test(window_visual_toolkit_test cutefish-wayland-input cutefish-wayland-shell
    cutefish-decoration cutefish-render PkgConfig::WaylandClient)
target_compile_definitions(window_visual_toolkit_test PRIVATE
    TOOLKIT_RESIZE_CLIENT="$<TARGET_FILE:toolkit-resize-client>"
    ELECTRON_VISUAL_CLIENT="${CMAKE_CURRENT_SOURCE_DIR}/visuals/electron_client.js")
add_dependencies(window_visual_toolkit_test toolkit-resize-client)
# Its GTK and Electron clients render in software too, and miss their resize
# deadlines while the other pixel tests share the CPU.
set_tests_properties(window_visual_toolkit_test PROPERTIES TIMEOUT 70 RUN_SERIAL TRUE
    ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")

if(CUTEFISH_ENABLE_XWAYLAND)
    cutefish_add_test(xwayland_runtime_test cutefish-xwayland)
    cutefish_add_test(window_icon_test cutefish-xwayland)
    cutefish_add_test(xwayland_test cutefish-xwayland cutefish-wayland-shell cutefish-wayland-input cutefish-render cutefish-decoration PkgConfig::WaylandClient)
    add_executable(xwayland-startup-fault manual/xwayland_startup_fault.cpp)
    target_compile_definitions(xwayland_test PRIVATE XWAYLAND_FAULT_PATH="$<TARGET_FILE:xwayland-startup-fault>")
    add_executable(x11-test-client xwayland/x11_client.cpp)
    target_link_libraries(x11-test-client PRIVATE PkgConfig::Xcb)
    target_compile_definitions(xwayland_test PRIVATE X11_TEST_CLIENT="$<TARGET_FILE:x11-test-client>"
        GTK_DND_CLIENT="${CMAKE_CURRENT_SOURCE_DIR}/dnd/gtk_client.py")
    add_dependencies(xwayland_test xwayland-startup-fault x11-test-client)
    set_tests_properties(xwayland_test PROPERTIES TIMEOUT 90 ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
endif()

cutefish_add_test(display_runtime_test cutefish-display-runtime cutefish-session
                  cutefish-wayland-input)
target_sources(display_runtime_test PRIVATE ${PROJECT_SOURCE_DIR}/src/core/idle_display_controller.cpp)

cutefish_add_test(capture_pixel_test cutefish-render)
cutefish_add_test(render_internals_test cutefish-render PkgConfig::Gbm PkgConfig::Libdrm)
set_tests_properties(render_internals_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(texture_grid_test cutefish-render)
set_tests_properties(texture_grid_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
set_tests_properties(capture_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(desk_switch_pixel_test cutefish-scene cutefish-render)
set_tests_properties(desk_switch_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(overview_pixel_test cutefish-scene cutefish-render)
set_tests_properties(overview_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(wallpaper_pixel_test cutefish-scene cutefish-render)
set_tests_properties(wallpaper_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
set_tests_properties(image_capture_test PROPERTIES TIMEOUT 15)


cutefish_add_test(damage_test cutefish-compositor-core)
cutefish_add_test(output_damage_region_test cutefish-render)
cutefish_add_test(output_damage_clip_test cutefish-render)
set_tests_properties(output_damage_clip_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(adaptive_glass_damage_test cutefish-scene cutefish-render)
cutefish_add_test(damage_history_test cutefish-scene cutefish-render)
cutefish_add_test(damage_pixel_test cutefish-scene cutefish-render)
# Verify retired starved targets never bind the old window surface again.
target_link_options(damage_pixel_test PRIVATE "LINKER:--wrap=eglMakeCurrent")
set_tests_properties(damage_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(kept_blur_pixel_test cutefish-scene cutefish-render)
set_tests_properties(kept_blur_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
# Exercise the real target with a deterministic native window boundary, without
# a physical GPU. Wrappers are private to this test binary.
cutefish_add_test(egl_discarded_frame_test cutefish-render PkgConfig::Gbm)
foreach(call eglQueryString eglGetProcAddress eglQuerySurface eglSwapBuffers glFlush
             gbm_surface_lock_front_buffer gbm_surface_release_buffer gbm_surface_has_free_buffers)
    target_link_options(egl_discarded_frame_test PRIVATE "LINKER:--wrap=${call}")
endforeach()
cutefish_add_test(damage_gbm_test cutefish-scene cutefish-render PkgConfig::Gbm)
cutefish_add_test(dmabuf_format_gbm_test cutefish-render PkgConfig::Gbm)
cutefish_add_test(capture_dmabuf_gbm_test cutefish-render PkgConfig::Gbm PkgConfig::Libdrm)

cutefish_add_test(idle_notify_protocol_test cutefish-wayland-input PkgConfig::WaylandClient)

cutefish_add_test(auth_controller_test cutefish-auth)
cutefish_add_test(switcher_view_test cutefish-switcher)
cutefish_add_test(shell_test cutefish-shell cutefish-computer-control cutefish-session
    cutefish-wayland-input)
target_sources(shell_test PRIVATE ${PROJECT_SOURCE_DIR}/src/core/computer_control_environment.cpp)
cutefish_add_test(shell_gpu_pixel_test cutefish-shell cutefish-render)
set_tests_properties(shell_gpu_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
add_executable(cutefish-shell-memory-bench manual/shell_memory_bench.cpp)
target_include_directories(cutefish-shell-memory-bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cutefish-shell-memory-bench PRIVATE cutefish-shell-osd cutefish-shell-dock-view
    cutefish-shell-wallpaper cutefish-shell-launchpad-view cutefish-shell-notification-view cutefish-shell-notification
    cutefish-shell-screenshot
    cutefish-decoration cutefish-render cutefish-test-loop)
cutefish_add_test(panel_gpu_pixel_test cutefish-auth cutefish-render)
target_include_directories(panel_gpu_pixel_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(panel_gpu_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(switcher_gpu_pixel_test cutefish-switcher cutefish-render)
set_tests_properties(switcher_gpu_pixel_test PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
cutefish_add_test(auth_ui_test cutefish-auth)
target_compile_definitions(auth_ui_test PRIVATE CUTEFISH_PO_DIR="${PROJECT_SOURCE_DIR}/po")
cutefish_add_test(greetd_backend_test cutefish-auth)
cutefish_add_test(screen_saver_service_test cutefish-session)
cutefish_add_test(applications_service_test cutefish-session)

cutefish_add_test(window_debug_service_test cutefish-session)

cutefish_add_test(sleep_lock_test cutefish-session)

cutefish_add_test(power_button_test cutefish-session)

cutefish_add_test(input_method_protocol_test cutefish-wayland-input PkgConfig::WaylandClient)
set_tests_properties(input_method_protocol_test PROPERTIES TIMEOUT 45)

add_executable(input_method_settings_test input_method_settings_test.cpp)
target_include_directories(input_method_settings_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(input_method_settings_test PRIVATE cutefish-input-method-settings
    GTest::gtest_main)
add_test(NAME input_method_settings_test COMMAND input_method_settings_test)

add_executable(input_method_launched_client input_method/launched_client.cpp)
target_link_libraries(input_method_launched_client PRIVATE PkgConfig::WaylandClient)
cutefish_add_test(input_method_launcher_test cutefish-wayland-input
    cutefish-wayland-private-shell PkgConfig::WaylandClient)
target_compile_definitions(input_method_launcher_test PRIVATE
    CUTEFISH_LAUNCHED_CLIENT="$<TARGET_FILE:input_method_launched_client>")
add_dependencies(input_method_launcher_test input_method_launched_client)
set_tests_properties(input_method_launcher_test PROPERTIES TIMEOUT 60)

# Sanitizer builds need a scale of about 5.
set(CUTEFISH_TEST_TIMEOUT_SCALE 1 CACHE STRING "Multiplier for every test's TIMEOUT")
if(NOT CUTEFISH_TEST_TIMEOUT_SCALE EQUAL 1)
    get_directory_property(cutefish_all_tests TESTS)
    foreach(test ${cutefish_all_tests})
        get_test_property(${test} TIMEOUT timeout)
        if(timeout AND NOT timeout STREQUAL "NOTFOUND")
            math(EXPR scaled "${timeout} * ${CUTEFISH_TEST_TIMEOUT_SCALE}")
            set_tests_properties(${test} PROPERTIES TIMEOUT ${scaled})
        endif()
    endforeach()
endif()

add_subdirectory(shell)

# The last test fails when a test left a process behind or ran outside the
# launcher; ctest runs it after every other test, also when only some are
# chosen.
add_test(NAME isolation-start COMMAND ${CUTEFISH_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/isolate.py
    --start ${CUTEFISH_TEST_RECORD})
add_test(NAME isolation-check
    COMMAND ${CUTEFISH_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/isolate.py --check ${CUTEFISH_TEST_RECORD}/writes.log
        --since ${CUTEFISH_TEST_RECORD}/since --ctest ${CMAKE_CTEST_COMMAND} ${CMAKE_BINARY_DIR})
set_tests_properties(isolation-start PROPERTIES FIXTURES_SETUP isolation)
set_tests_properties(isolation-check PROPERTIES FIXTURES_CLEANUP isolation)
foreach(directory ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/shell)
    get_property(tests DIRECTORY ${directory} PROPERTY TESTS)
    list(REMOVE_ITEM tests isolation-start isolation-check)
    set_property(TEST ${tests} DIRECTORY ${directory} APPEND PROPERTY FIXTURES_REQUIRED isolation)
endforeach()
