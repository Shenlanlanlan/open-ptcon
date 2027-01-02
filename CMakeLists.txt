cmake_minimum_required(VERSION 3.20)
project(opendof_bridge VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(Threads REQUIRED)

# Platform isolation layer
if(APPLE)
    set(OPENDOF_PLATFORM_SRC
        src/platform/macos/platform_macos.cpp
        src/platform/macos/midi_coremidi.cpp
    )
elseif(WIN32)
    set(OPENDOF_PLATFORM_SRC
        src/platform/win_stub/platform_win_stub.cpp
        src/platform/win_stub/midi_win_stub.cpp
    )
else()
    set(OPENDOF_PLATFORM_SRC
        src/platform/macos/platform_macos.cpp
        src/platform/win_stub/midi_win_stub.cpp
    )
endif()

add_library(opendof_platform STATIC ${OPENDOF_PLATFORM_SRC})
target_include_directories(opendof_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(opendof_platform PUBLIC Threads::Threads)
if(APPLE)
    target_link_libraries(opendof_platform PUBLIC "-framework CoreMIDI" "-framework CoreFoundation")
endif()

# Core EuDOF / EUBM protocol engine (zero knowledge of OSC/Web/hardware)
add_library(opendof_core STATIC
    src/core/wire.cpp
    src/core/slot_allocator.cpp
    src/core/ordered_send_queue.cpp
    src/core/topology_subscription.cpp
    src/core/meter_engine.cpp
    src/core/metrics.cpp
    src/core/engine.cpp
    src/core/engine_panner.cpp
    src/core/engine_plugins_io.cpp
)
target_include_directories(opendof_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(opendof_core PUBLIC opendof_platform Threads::Threads)

# Control-surface bridge, declarative Tier-1 profiles & adapters
add_library(opendof_bridge_lib STATIC
    src/bridge/surface_bridge.cpp
    src/profiles/mini_json.cpp
    src/profiles/profile_registry.cpp
    src/adapters/osc_codec.cpp
    src/adapters/osc_udp_adapter.cpp
    src/adapters/mcu_codec.cpp
    src/adapters/midi_mcu_adapter.cpp
    src/adapters/web_ws_adapter.cpp
    src/adapters/web_api_router.cpp
)
target_include_directories(opendof_bridge_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(opendof_bridge_lib PUBLIC opendof_core Threads::Threads)

# Main single-daemon binary
add_executable(opendof-bridge src/app/main.cpp)
target_link_libraries(opendof-bridge PRIVATE opendof_bridge_lib)

# Offline C++20 test suite (CTest)
enable_testing()

function(add_opendof_test target_name source_file)
    add_executable(${target_name} ${source_file})
    target_link_libraries(${target_name} PRIVATE opendof_bridge_lib)
    add_test(NAME ${target_name} COMMAND ${target_name})
endfunction()

add_opendof_test(test_wire tests/cpp/test_wire.cpp)
add_opendof_test(test_p0_1_topology tests/cpp/test_p0_1_topology.cpp)
add_opendof_test(test_p0_2_metering tests/cpp/test_p0_2_metering.cpp)
add_opendof_test(test_p0_3_write_guard tests/cpp/test_p0_3_write_guard.cpp)
add_opendof_test(test_bridge_osc tests/cpp/test_bridge_osc.cpp)
add_opendof_test(test_m3_profiles_multidevice tests/cpp/test_m3_profiles_multidevice.cpp)
target_compile_definitions(test_m3_profiles_multidevice PRIVATE OPENDOF_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_opendof_test(test_mcu_adapter tests/cpp/test_mcu_adapter.cpp)
target_compile_definitions(test_mcu_adapter PRIVATE OPENDOF_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
