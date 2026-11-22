cmake_minimum_required(VERSION 3.20)
project(hft_platform LANGUAGES C CXX)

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
    src/market_data/truefx_source.cpp
    src/strategy/momentum_arbitrage.cpp
    src/strategy/two_leg_spread.cpp
    src/strategy/ml_strategy.cpp
    src/risk/risk_manager.cpp
    src/risk/position.cpp
    src/execution/fix_gateway.cpp
    src/execution/fix_order_session.cpp
    src/execution/ea_executor.cpp
    src/metrics/metrics.cpp
    src/persistence/tick_writer.cpp
    src/config/config.cpp
)
target_include_directories(hft_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hft_core PUBLIC mbedtls_vendored)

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
add_test(NAME core COMMAND hft_tests)
