cmake_minimum_required(VERSION 3.16)
project(layout_carousel_host_tests LANGUAGES C CXX)

option(HOST_DEMO_MISSING_PAGE "Hide the deterministic weather page" OFF)

# The ESP-IDF lives once per workspace, in a versioned directory, and is
# resolved here exactly the way scripts/idf.sh resolves it - through the Git
# common directory, so a linked worktree finds the same toolchain its parent
# checkout does. Only cJSON is needed: the host tests parse the same JSON the
# firmware does, against the same copy of the parser.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../.idf-version" IDF_VERSION)
list(LENGTH IDF_VERSION IDF_VERSION_LINE_COUNT)
if(NOT IDF_VERSION_LINE_COUNT EQUAL 1 OR
   NOT IDF_VERSION MATCHES "^v[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR ".idf-version must contain one vMAJOR.MINOR.PATCH line")
endif()

get_filename_component(_project_dir "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
execute_process(
    COMMAND git -C "${_project_dir}" rev-parse --git-common-dir
    RESULT_VARIABLE _common_dir_result
    OUTPUT_VARIABLE _common_dir
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_VARIABLE _common_dir_error)
if(NOT _common_dir_result EQUAL 0)
    message(FATAL_ERROR
        "cannot resolve Git common directory for ${_project_dir}: ${_common_dir_error}")
endif()
if(NOT IS_ABSOLUTE "${_common_dir}")
    set(_common_dir "${_project_dir}/${_common_dir}")
endif()
get_filename_component(_main_checkout_dir "${_common_dir}/.." ABSOLUTE)
get_filename_component(_workspace_dir "${_main_checkout_dir}/.." ABSOLUTE)
set(_candidate
    "${_workspace_dir}/.tools/esp-idf-${IDF_VERSION}/components/json/cJSON")
if(EXISTS "${_candidate}/cJSON.c")
    set(CJSON_DIR "${_candidate}")
else()
    message(FATAL_ERROR
        "cJSON for ${IDF_VERSION} not found at ${_candidate}; "
        "run ./scripts/bootstrap-idf.sh")
endif()


set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(host_tests
    test_main.cpp
    test_page_registry.cpp
    test_card_contract.cpp
    test_media_registry.cpp
    test_now_playing.cpp
    test_carousel.cpp
    test_button_filter.cpp
    test_ui_theme.cpp
    test_ui_data.cpp
    test_tray_layout.cpp
    test_setup_page.cpp
    test_wifi_config.cpp
    test_battery.cpp
    test_net_time.cpp
    test_clock_source.cpp
    test_link_policy.cpp
    test_i2c_shtc3.cpp
    test_weather.cpp
    test_market.cpp
    test_net_log.cpp
    test_ota.cpp
    test_ota_quiesce.cpp
    test_settings_menu.cpp
    test_confirm_gate.cpp
    test_history.cpp
    test_audio_drain.cpp
    test_artwork.cpp
    ../../components/app_core/app_snapshot.cpp
    ../../components/app_core/history.cpp
    ../../components/app_core/page_registry.cpp
    ../../components/app_core/carousel_controller.cpp
    ../../components/app_core/tray_registry.cpp
    ../../components/app_core/media_registry.cpp
    ../../components/wifi_config/wifi_config.cpp
    ../../components/net_time/net_time_convert.cpp
    ../../components/net_time/clock_source.cpp
    ../../components/connectivity/link_policy.cpp
    ../../components/weather/weather_parse.cpp
    ../../components/market/market_parse.cpp
    ../../components/market/market_schedule.cpp
    ../../components/net_log/net_log_ring.cpp
    ../../components/ota/ota_image.cpp
    ../../components/ota/ota_quiesce.cpp
    ../../components/ota/ota_prefix.cpp
    ../../components/ota/ota_version.cpp
    ../../components/ota/ota_release_trust.cpp
    ../../components/ui/ui_strings.cpp
    ../../components/ui/settings_menu.cpp
    ../../modules/airplay/artwork.cpp
    ../../modules/airplay/tjpgd/tjpgd.c
    ${CJSON_DIR}/cJSON.c
)
target_compile_definitions(host_tests PRIVATE
    GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden")

target_include_directories(host_tests PRIVATE
    ../../components/app_core/include
    ../../components/board_rlcd/include
    ../../components/ui/include
    ../../components/wifi_config/include
    ../../components/net_time/include
    ../../components/connectivity/include
    ../../components/weather/include
    ../../components/market/include
    ../../components/net_log/include
    ../../components/ota/include
    ../../modules/audio/include
    ../../modules/airplay
    ../../modules/airplay/tjpgd
    # ESP-IDF headers artwork.cpp includes unconditionally, stubbed for host.
    # See tests/host/esp_stubs/esp_heap_caps.h for why a shim and not an #ifdef.
    esp_stubs
    ${CJSON_DIR}
)
if(HOST_DEMO_MISSING_PAGE)
    target_compile_definitions(host_tests PRIVATE APP_CORE_DEMO_MISSING_PAGE=1)
endif()

enable_testing()
add_test(NAME host_tests COMMAND host_tests)

# OTA engine harness: drives the real ota_session / ota_pull / ota_release /
# ota_offer translation units against a fully fake ESP-IDF layer
# (tests/host/stubs + stub_esp.cpp), so cross-task ownership, redirect and
# offer sequencing can be tested on the host with synthetic responses.
# Provision harness: drives the real wifi_provision / wifi_manager /
# nvs_store entry points (toggle_setup, link_up/link_down, credentials
# saved, Wi-Fi/IP events) against the fake ESP-IDF layer in stub_esp.cpp,
# with the real connectivity Policy behind the hold stubs and a monotonic
# fake clock whose timers fire on advance. Portal HTTP handlers are not
# linked; their user-activity entry renew_setup_demand() is called directly,
# and portal_start/stop are stubbed in the test file.
add_executable(test_provision
    test_main.cpp
    test_provision.cpp
    test_push_reply.cpp
    stub_esp.cpp
    ../../components/wifi_provision/wifi_provision.cpp
    ../../components/wifi_provision/wifi_manager.cpp
    ../../components/wifi_provision/nvs_store.cpp
    ../../components/wifi_provision/peer_alive.cpp
    ../../components/wifi_provision/push_reply.cpp
    ../../components/wifi_config/wifi_config.cpp
    ../../components/connectivity/link_policy.cpp
)
target_compile_definitions(test_provision PRIVATE
    HOST_TEST_LIBRARY_ONLY
    UI_THEME_GEOMETRY_ONLY
    GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden")
target_include_directories(test_provision PRIVATE
    stubs
    ../../components/app_core/include
    ../../components/board_rlcd/include
    ../../components/ui/include
    ../../components/wifi_config/include
    ../../components/wifi_provision/include
    ../../components/wifi_provision
    ../../components/connectivity/include
    ../../components/ota/include
    ${CJSON_DIR}
)
add_test(NAME provision COMMAND test_provision)

# Connectivity shell harness: steps the real connectivity_task iteration
# (shell_step) against a scripted fake LinkDriver. Links the real
# connectivity.cpp, so stub_esp.cpp's connectivity stubs are compiled out
# for this target only (HOST_NO_STUB_CONNECTIVITY).
add_executable(test_connectivity_shell
    test_main.cpp
    test_connectivity_shell.cpp
    stub_esp.cpp
    ../../components/connectivity/connectivity.cpp
    ../../components/connectivity/link_policy.cpp
    # The push's own link demand, so "the reply is out" and "the radio may go"
    # are tested against the shell that actually switches the radio off.
    ../../components/ota/ota_session.cpp
    ../../components/ota/ota_device_profile.cpp
    ../../components/ota/ota_image.cpp
    ../../components/ota/ota_prefix.cpp
    ../../components/ota/ota_quiesce.cpp
    ../../components/ota/ota_version.cpp
    ../../components/ota/ota_release_trust.cpp
)
target_compile_definitions(test_connectivity_shell PRIVATE
    HOST_NO_STUB_CONNECTIVITY
    HOST_TEST_LIBRARY_ONLY
)
target_include_directories(test_connectivity_shell PRIVATE
    stubs
    ../../components/connectivity
    ../../components/connectivity/include
    ../../components/wifi_config/include
    ../../components/ota/include
    ../../components/app_core/include
    ${CJSON_DIR}
)
target_compile_options(test_connectivity_shell PRIVATE -include sdkconfig.h)
add_test(NAME connectivity_shell COMMAND test_connectivity_shell)

add_executable(test_ota_engine
    test_ota_engine.cpp
    stub_esp.cpp
    ../../components/connectivity/link_policy.cpp
    ../../components/ota/ota_session.cpp
    ../../components/ota/ota_confirm.cpp
    ../../components/ota/ota_push_outcome.cpp
    ../../components/ota/ota_pull.cpp
    ../../components/ota/ota_release.cpp
    ../../components/ota/ota_offer.cpp
    ../../components/ota/ota_device_profile.cpp
    ../../components/ota/ota_image.cpp
    ../../components/ota/ota_prefix.cpp
    ../../components/ota/ota_version.cpp
    ../../components/ota/ota_release_trust.cpp
    ../../components/ota/ota_quiesce.cpp
    ${CJSON_DIR}/cJSON.c
)
target_include_directories(test_ota_engine PRIVATE
    stubs
    ../../components/ota/include
    ../../components/app_core/include
    ../../components/connectivity/include
    ${CJSON_DIR}
)
add_test(NAME ota_engine COMMAND test_ota_engine)
# Device TUs read CONFIG_* macros from sdkconfig.h, force-included by the
# IDF build; mirror that here so the same sources compile unchanged.
target_compile_options(test_ota_engine PRIVATE -include sdkconfig.h)

# Regression coverage for bind_i1_canvas()'s background-opacity parameter
# (components/ui/ui_theme.cpp). host_tests above deliberately never links
# real LVGL - ui_theme.hpp's UI_THEME_GEOMETRY_ONLY guard exists precisely so
# the rest of this suite can stay LVGL-free - but the bug this target checks
# for is that bind_i1_canvas() never forwards `background`/`background_opa`
# onto the canvas object's own style at all, which cannot be observed
# without a real lv_obj_t to read the style back from. Off by default so
# neither the shared `host_tests` baseline nor the other worktree's build
# picks up an LVGL build unasked; enable explicitly with
# -DUI_THEME_LVGL_TESTS=ON in a private build dir.
option(UI_THEME_LVGL_TESTS "Build the real-LVGL bind_i1_canvas regression test" OFF)
if(UI_THEME_LVGL_TESTS)
    set(LV_BUILD_CONF_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH "" FORCE)
    set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
    set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
    add_subdirectory(../../managed_components/lvgl__lvgl lvgl_build)

    add_executable(ui_theme_lvgl_tests
        test_main.cpp
        test_ui_theme_lvgl.cpp
        ../../components/ui/ui_theme.cpp
        ../../components/ui/ui_fonts.cpp
        ../../components/ui/ui_strings.cpp
        ../../components/ui/settings_menu.cpp
        ../../components/ui/fonts/rlcd_cjk_14.c
        ../../components/ui/fonts/rlcd_cjk_20.c
        ../../components/ui/fonts/rlcd_cjk_28.c
        ../../components/ui/fonts/rlcd_digits_128.c
    )
    target_include_directories(ui_theme_lvgl_tests PRIVATE
        ../../components/app_core/include
        ../../components/board_rlcd/include
        ../../components/ui/include
        ../../components/wifi_config/include
    )
    # NDEBUG: ui_theme.cpp's only ESP-IDF-specific dependency (<esp_log.h>,
    # for a debug-only text-truncation warning) is compiled out by the same
    # #ifndef NDEBUG guard release firmware builds already use to drop it -
    # not a host-only carve-out, and irrelevant to the property under test.
    target_compile_definitions(ui_theme_lvgl_tests PRIVATE NDEBUG)
    target_link_libraries(ui_theme_lvgl_tests PRIVATE lvgl::lvgl)
    add_test(NAME ui_theme_lvgl_tests COMMAND ui_theme_lvgl_tests)
endif()
