cmake_minimum_required(VERSION 3.20)
project(hft_platform LANGUAGES C CXX)

# Emit compile_commands.json for clang-tidy / clangd / include-cleaner. This is
# a prerequisite for serious dead-code audits (F6) and symbol navigation; it has
# no effect on the produced binaries.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        add_compile_options(/O2 /W4 /permissive-)
    else()
        add_compile_options(/W4 /permissive-)
    endif()
else()
    add_compile_options(-O3 -Wall -Wextra -Wpedantic)
endif()

# DPDK transport backend is Linux-only and off by default (Phase-2 work).
option(HFT_ENABLE_DPDK "Enable DPDK transport backend (Linux only)" OFF)
option(HFT_SANITIZE "Build with AddressSanitizer + UBSan (GCC/Clang)" OFF)
option(HFT_COVERAGE "Build with gcov coverage instrumentation (GCC/Clang)" OFF)
option(HFT_ENABLE_FUZZ "Build libFuzzer targets (Clang)" OFF)
option(HFT_ENABLE_ONNX "Link ONNX Runtime when found (ML backend)" OFF)
if(HFT_SANITIZE AND NOT MSVC)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()
if(HFT_COVERAGE AND NOT MSVC)
    add_compile_options(--coverage -O0 -g)
    add_link_options(--coverage)
endif()

# ONNX Runtime detection. The target (hft_core) is defined further below, so
# only DETECT here and store the result; the HFT_HAS_ONNX define / include /
# link are applied right after add_library(hft_core ...) below. Applying them
# here would fail configure ("target hft_core is not built by this project").
set(HFT_ONNX_FOUND FALSE)
if(HFT_ENABLE_ONNX)
    find_path(ONNX_INCLUDE_DIR onnxruntime_cxx_api.h)
    find_library(ONNX_LIBRARY NAMES onnxruntime)
    if(ONNX_INCLUDE_DIR AND ONNX_LIBRARY)
        set(HFT_ONNX_FOUND TRUE)
        message(STATUS "ONNX Runtime: ${ONNX_LIBRARY}")
    else()
        message(WARNING "HFT_ENABLE_ONNX set but onnxruntime not found - JSON only")
    endif()
endif()

if(HFT_ENABLE_DPDK)
    if(NOT UNIX)
        message(FATAL_ERROR "HFT_ENABLE_DPDK requires Linux")
    endif()
    add_compile_definitions(HFT_ENABLE_DPDK)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(DPDK REQUIRED libdpdk)
endif()

# Vendored mbedTLS — the TLS backend (SChannel fails EncryptMessage when
# built with zig/mingw; tls_schannel.cpp is kept for MSVC builds only).
file(GLOB MBEDTLS_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/library/*.c)
add_library(mbedtls_vendored STATIC ${MBEDTLS_SOURCES})
target_include_directories(mbedtls_vendored PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/include)

add_library(hft_core
    src/market_data/tick_buffer.cpp
    src/market_data/fix_handler.cpp
    src/market_data/sources.cpp
    src/market_data/fix_session.cpp
    src/market_data/tls_mbedtls.cpp
    src/market_data/ctrader_session.cpp
    src/strategy/momentum_arbitrage.cpp
    src/strategy/gap_engine.cpp
    src/strategy/multileg_spread.cpp
    src/strategy/two_leg_spread.cpp
    src/strategy/breakout.cpp
    src/strategy/imbalance.cpp
    src/strategy/families.cpp
    src/strategy/ml_strategy.cpp
    src/strategy/ml_backend.cpp
    src/risk/risk_manager.cpp
    src/risk/position.cpp
    src/execution/fix_gateway.cpp
    src/execution/fix_order_session.cpp
    src/execution/ea_executor.cpp
    src/execution/execution_policy.cpp
    src/metrics/metrics.cpp
    src/persistence/tick_writer.cpp
    src/persistence/tick_crypto.cpp
    src/compliance/compliance.cpp
    src/compliance/anchor.cpp
    src/config/config.cpp
    src/config/provider_registry.cpp
    src/config/strategy_instance.cpp
    src/config/connection_catalogue.cpp
    src/config/connector_catalogue.cpp
    src/ui/ui_bridge.cpp
    src/ui/ui_bridge_v3.cpp
    src/ui/ui_meta.cpp
    src/ui/ui_schedule.cpp
    src/ui/ui_schedule_v2.cpp
    src/ui/ui_trades.cpp
    src/ui/ui_symbols.cpp
    src/execution/recovery.cpp
    src/ui/connections.cpp
    src/ui/connection_profiles.cpp
)
target_include_directories(hft_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hft_core PUBLIC mbedtls_vendored)
if(WIN32)
    target_link_libraries(hft_core PUBLIC crypt32) # DPAPI (connections passwords)
endif()
# ONNX Runtime applied here, after the target exists (see detection block above).
if(HFT_ONNX_FOUND)
    target_compile_definitions(hft_core PUBLIC HFT_HAS_ONNX)
    target_include_directories(hft_core PUBLIC ${ONNX_INCLUDE_DIR})
    target_link_libraries(hft_core PUBLIC ${ONNX_LIBRARY})
endif()

# ----------------------------------------------------------------------------
# hft_ui — desktop observer/control surface (Dear ImGui, Win32 + DX11).
# Runs the read-only UI bridge (shared-memory seqlock + audit ring): the
# trading engine is never blocked by the UI. Windows-only for now.
# ----------------------------------------------------------------------------
if(WIN32)
    set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)
    add_library(imgui STATIC
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/misc/cpp/imgui_stdlib.cpp
        ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
        ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
    )
    target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends
        ${IMGUI_DIR}/misc/cpp)
    add_executable(hft_ui WIN32 apps/ui/main_ui.cpp apps/ui/connections_ui.cpp
        apps/ui/schedule_ui.cpp)
    target_include_directories(hft_ui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/apps/ui)
    target_link_libraries(hft_ui PRIVATE hft_core imgui d3d11 dxgi iphlpapi
        windowscodecs)
    # The UI loads bundled fonts relative to its working directory.
    add_custom_command(TARGET hft_ui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/assets"
            "$<TARGET_FILE_DIR:hft_ui>/assets"
        COMMENT "hft_ui: copy assets (JetBrains Mono) next to the executable")
endif()

if(WIN32)
    target_link_libraries(hft_core PUBLIC ws2_32 bcrypt)
endif()

if(HFT_ENABLE_DPDK)
    target_include_directories(hft_core SYSTEM PUBLIC ${DPDK_INCLUDE_DIRS})
    target_link_libraries(hft_core PUBLIC ${DPDK_LIBRARIES})
    # DPDK headers (rte_memcpy et al.) use SSSE3 intrinsics — the TU that
    # includes them must enable the target feature, the rest of the binary
    # keeps the baseline ISA.
    set_source_files_properties(src/market_data/sources.cpp PROPERTIES
        COMPILE_OPTIONS "-mssse3")
endif()

add_executable(hft_mvp src/main.cpp)
target_link_libraries(hft_mvp PRIVATE hft_core)

add_executable(hft_tests tests/test_core.cpp)
target_link_libraries(hft_tests PRIVATE hft_core)

enable_testing()
add_test(NAME core COMMAND hft_tests WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(hft_tests_provider tests/test_provider_registry.cpp)
target_link_libraries(hft_tests_provider PRIVATE hft_core)
add_test(NAME provider_registry COMMAND hft_tests_provider
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(hft_tests_strategy_instance tests/test_strategy_instance.cpp)
target_link_libraries(hft_tests_strategy_instance PRIVATE hft_core)
add_test(NAME strategy_instance COMMAND hft_tests_strategy_instance
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(hft_tests_connection_catalogue tests/test_connection_catalogue.cpp)
target_link_libraries(hft_tests_connection_catalogue PRIVATE hft_core)
add_test(NAME connection_catalogue COMMAND hft_tests_connection_catalogue
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(hft_tests_connector_catalogue tests/test_connector_catalogue.cpp)
target_link_libraries(hft_tests_connector_catalogue PRIVATE hft_core)
add_test(NAME connector_catalogue COMMAND hft_tests_connector_catalogue
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(hft_tests_roadmap tests/test_roadmap.cpp)
target_link_libraries(hft_tests_roadmap PRIVATE hft_core)
add_test(NAME roadmap COMMAND hft_tests_roadmap WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

if(WIN32)
    # Acceptance: launch the real engine, push UiCmdEngineShutdown through the
    # v2 command ring, and require a graceful exit before max_runtime_sec.
    add_executable(hft_tests_stop tests/test_stop_acceptance.cpp)
    target_link_libraries(hft_tests_stop PRIVATE hft_core)
    add_test(NAME stop_acceptance COMMAND hft_tests_stop
             $<TARGET_FILE:hft_mvp> ${CMAKE_SOURCE_DIR}/config/chaos_replay.json
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(stop_acceptance PROPERTIES TIMEOUT 40)

    # Acceptance: one group START/STOP addressed to leg A must move both legs
    # of a TwoLeg pair (the OneLeg group-button contract).
    add_executable(hft_tests_pair_start tests/test_pair_start_acceptance.cpp)
    target_link_libraries(hft_tests_pair_start PRIVATE hft_core)
    add_test(NAME pair_start_acceptance COMMAND hft_tests_pair_start
             $<TARGET_FILE:hft_mvp> ${CMAKE_SOURCE_DIR}/config/twoleg_pair_test.json
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(pair_start_acceptance PROPERTIES TIMEOUT 60)
endif()

add_executable(hft_backtest apps/backtest/main.cpp)
target_link_libraries(hft_backtest PRIVATE hft_core)

add_executable(hft_compliance apps/compliance/main.cpp)
target_link_libraries(hft_compliance PRIVATE hft_core)

add_executable(hft_read_tfx tools/read_tfx.cpp)
target_link_libraries(hft_read_tfx PRIVATE hft_core)
add_executable(hft_tls_probe tools/tls_probe.cpp)
target_link_libraries(hft_tls_probe PRIVATE hft_core)

add_executable(hft_bench bench/hft_bench.cpp)
target_link_libraries(hft_bench PRIVATE hft_core)

if(HFT_ENABLE_FUZZ AND NOT MSVC)
    add_executable(hft_fuzz_fix fuzz/fuzz_fix.cpp)
    target_link_libraries(hft_fuzz_fix PRIVATE hft_core)
    target_compile_options(hft_fuzz_fix PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(hft_fuzz_fix PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
