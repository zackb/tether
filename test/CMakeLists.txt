add_executable(tether_test
    test_base64.cpp
    test_camera_frame.cpp
    test_clipboard.cpp
    test_airpods.cpp
    test_airpods_keys.cpp
    test_audio.cpp
    test_bluetooth_objects.cpp
    test_bluetooth_monitor.cpp
    test_bluetooth_pairing.cpp
    test_bluetooth_supervisor.cpp
    test_bmessage.cpp
    test_bmessage_build.cpp
    test_ancs_parser.cpp
    test_ancs_sequencer.cpp
    test_ancs_notifications.cpp
    test_groups.cpp
    test_bt_diagnostics.cpp
    test_telephony.cpp
    test_vcard.cpp
    test_journal.cpp
    test_removed_threads.cpp
    test_catch_up.cpp
    test_crypto.cpp
    test_secret_store.cpp
    secret_test_env.cpp
    test_discovery.cpp
    test_lan_info.cpp
    test_net_trust.cpp
    test_outbox.cpp
    test_event_loop.cpp
    test_display_width.cpp
    test_extension_host.cpp
    test_file_transfer.cpp
    test_log.cpp
    test_net.cpp
    test_otp.cpp
    test_app_icons.cpp
    test_paths.cpp
    test_session_bus_watcher.cpp
    test_obex_profile_ops.cpp
    test_message_format.cpp
    test_tui_util.cpp
    test_service.cpp
    test_gtk_autostart.cpp
    test_verbs.cpp
    test_cli_options.cpp
    ../src/gtk/autostart.cpp
    ../src/ui_common/message_format.cpp
    ../src/ui_common/ui_text.cpp
    ../src/tui/util.cpp
    ../src/cli/bt_commands.cpp
    ../src/cli/daemon_io.cpp
    ../src/cli/install_commands.cpp
    ../src/cli/native_host.cpp
    ../src/cli/network_commands.cpp
    ../src/cli/options.cpp
    ../src/cli/output.cpp
    ../src/cli/share_commands.cpp
    ../src/cli/verbs.cpp
)

target_include_directories(tether_test PRIVATE
    ../src/core/include
)

target_link_libraries(tether_test PRIVATE
    tether
    GTest::gtest_main
)
target_compile_definitions(tether_test PRIVATE
    TETHER_NOTIFICATION_ICONS_DIR="${CMAKE_SOURCE_DIR}/src/gtk/icons/notifications"
)

include(GoogleTest)
gtest_discover_tests(tether_test)

# These exercise the actual daemon/CLI in isolated homes, on the daemon's fixed port.
add_executable(tether_container_store_fixture fixtures/container_store.cpp)
target_link_libraries(tether_container_store_fixture PRIVATE tether)
add_library(tether_notify_unavailable SHARED fixtures/notify_unavailable.cpp)
add_executable(tether_headless_test test_headless_runtime.cpp)
target_link_libraries(tether_headless_test PRIVATE tether GTest::gtest_main)
target_compile_definitions(tether_headless_test PRIVATE
    TETHERD_TEST_PATH="$<TARGET_FILE:tetherd>"
    TETHER_CLI_TEST_PATH="$<TARGET_FILE:tether_cli>"
    TETHER_NOTIFY_FIXTURE="$<TARGET_FILE:tether_notify_unavailable>"
)
add_dependencies(tether_headless_test tetherd tether_cli tether_notify_unavailable)
gtest_discover_tests(tether_headless_test PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)

# The same gates the i18n workflow runs, so a missing translation fails here first.
find_program(MSGFMT_EXECUTABLE msgfmt)
if(MSGFMT_EXECUTABLE)
    add_test(NAME po_catalogs COMMAND "${CMAKE_SOURCE_DIR}/po/check-catalogs.sh")
endif()

find_program(XGETTEXT_EXECUTABLE xgettext)
if(XGETTEXT_EXECUTABLE)
    add_test(NAME po_template COMMAND "${CMAKE_SOURCE_DIR}/po/update-pot.sh" --check)
endif()

if(TETHER_X11)
    # Live tests run against $TETHER_TEST_X11_DISPLAY (Xvfb/Xephyr) and skip without it.
    target_sources(tether_test PRIVATE test_x11_clipboard.cpp)
    target_link_libraries(tether_test PRIVATE PkgConfig::X11)
endif()
