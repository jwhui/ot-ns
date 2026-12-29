#
#  Copyright (c) 2026, The OTNS Authors.
#  All rights reserved.
#
#  Redistribution and use in source and binary forms, with or without
#  modification, are permitted provided that the following conditions are met:
#  1. Redistributions of source code must retain the above copyright
#     notice, this list of conditions and the following disclaimer.
#  2. Redistributions in binary form must reproduce the above copyright
#     notice, this list of conditions and the following disclaimer in the
#     documentation and/or other materials provided with the distribution.
#  3. Neither the name of the copyright holder nor the
#     names of its contributors may be used to endorse or promote products
#     derived from this software without specific prior written permission.
#
#  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
#  AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
#  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
#  ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
#  LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
#  CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
#  SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
#  INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
#  CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
#  ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
#  POSSIBILITY OF SUCH DAMAGE.
#

cmake_minimum_required(VERSION 3.24)

project(ot-ns
    VERSION 3.0.0
    DESCRIPTION "OpenThread Network Simulator (OTNS v3)"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OTNS_BUILD_TESTS "Build OTNS v3 C++ unit and integration tests" ON)
option(OTNS_BUILD_RFSIM "Build ot-rfsim v3 platform library and standalone CLI node binary" ON)
option(OTNS_BUILD_WEB "Build and embed web visualizer assets (requires Node.js)" OFF)
option(OTNS_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(OTNS_WERROR "Treat compiler warnings as errors on OTNS targets" ON)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

# Common compiler warning / sanitizer / OpenThread C++ flags for OTNS-owned targets
add_library(otns_build_options INTERFACE)
target_compile_options(otns_build_options INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)
if(OTNS_WERROR)
    target_compile_options(otns_build_options INTERFACE -Werror)
endif()

if(OTNS_ENABLE_SANITIZERS)
    set(OTNS_SANITIZER_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_compile_options(otns_build_options INTERFACE ${OTNS_SANITIZER_FLAGS})
    target_link_options(otns_build_options INTERFACE ${OTNS_SANITIZER_FLAGS})
endif()

# Vendored header-only libraries (system include suppresses third-party warnings)
add_library(otns_nlohmann_json INTERFACE)
target_include_directories(otns_nlohmann_json SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
target_compile_definitions(otns_nlohmann_json INTERFACE JSON_NOEXCEPTION)

add_library(otns_doctest INTERFACE)
target_include_directories(otns_doctest SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
target_compile_definitions(otns_doctest INTERFACE DOCTEST_CONFIG_NO_EXCEPTIONS)

# -----------------------------------------------------------------------------
# 1. ot-rfsim v3 Binary/TLV Wire Protocol Codec (zero OS/OpenThread deps)
# -----------------------------------------------------------------------------
add_library(otns_protocol STATIC
    src/protocol/rfsim_v3_codec.cpp
)
target_include_directories(otns_protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(otns_protocol PRIVATE otns_build_options)

# -----------------------------------------------------------------------------
# 2. Embedded OpenThread Nexus Platform (ot-nexus-platform)
# -----------------------------------------------------------------------------
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OT_PLATFORM "nexus" CACHE STRING "" FORCE)
set(OT_THREAD_VERSION "1.4" CACHE STRING "" FORCE)
set(OT_APP_CLI OFF CACHE BOOL "" FORCE)
set(OT_APP_NCP OFF CACHE BOOL "" FORCE)
set(OT_APP_RCP OFF CACHE BOOL "" FORCE)
set(OT_BUILD_EXECUTABLES OFF CACHE BOOL "" FORCE)
set(OT_FTD ON CACHE BOOL "" FORCE)
set(OT_MTD OFF CACHE BOOL "" FORCE)
set(OT_RCP OFF CACHE BOOL "" FORCE)
set(OT_15_4 ON CACHE BOOL "" FORCE)
set(OT_PING_SENDER ON CACHE BOOL "" FORCE)
set(OT_BUILTIN_MBEDTLS ON CACHE BOOL "" FORCE)
set(OT_COMPILE_WARNING_AS_ERROR OFF CACHE BOOL "" FORCE)
set(OT_NEXUS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(OT_NEXUS_GRPC OFF CACHE BOOL "" FORCE)
set(OT_PROJECT_CONFIG "${CMAKE_CURRENT_SOURCE_DIR}/openthread/tests/nexus/openthread-core-nexus-config.h" CACHE STRING "" FORCE)

if(OTNS_ENABLE_SANITIZERS)
    add_compile_options(${OTNS_SANITIZER_FLAGS})
    add_link_options(${OTNS_SANITIZER_FLAGS})
endif()

add_subdirectory(openthread EXCLUDE_FROM_ALL)

# Mark OpenThread / Nexus interface include directories as SYSTEM so OTNS's
# stricter -Wconversion / -Wsign-conversion / -Wshadow warnings apply only to
# OTNS sources and not upstream OpenThread headers.
foreach(_ot_target ot-nexus-platform openthread-ftd openthread-cli-ftd ot-config ot-config-ftd)
    if(TARGET ${_ot_target})
        get_target_property(_ot_inc ${_ot_target} INTERFACE_INCLUDE_DIRECTORIES)
        if(_ot_inc)
            set_target_properties(${_ot_target} PROPERTIES
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_ot_inc}"
            )
        endif()
    endif()
endforeach()

# -----------------------------------------------------------------------------
# 3. Core Simulator Library (libotns) backed by ot-nexus-platform
# -----------------------------------------------------------------------------
add_library(otns_core STATIC
    src/core/kpi_tracker.cpp
    src/core/net_fabric.cpp
    src/core/path_security.cpp
    src/core/simulation.cpp
    src/core/topology.cpp
    src/core/wpan_dissector.cpp
    src/nodes/rfsim_node.cpp
    src/nodes/rfsim_server.cpp
)
target_include_directories(otns_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(otns_core
    PUBLIC
        otns_protocol
        otns_nlohmann_json
    PRIVATE
        ot-nexus-platform
        otns_build_options
)

# -----------------------------------------------------------------------------
# 4. Embedded HTTP/1.1 + WebSocket Server, VizPublisher, RPC, Replay & otns CLI
# -----------------------------------------------------------------------------
set(OTNS_GENERATED_WEB_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_web_assets.cpp")

if(OTNS_BUILD_WEB)
    find_program(NPM_EXECUTABLE npm REQUIRED)
    file(GLOB_RECURSE OTNS_WEB_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/web/index.html"
        "${CMAKE_CURRENT_SOURCE_DIR}/web/src/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/web/package.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/web/vite.config.ts"
    )
    add_custom_command(
        OUTPUT "${OTNS_GENERATED_WEB_CPP}"
        COMMAND "${NPM_EXECUTABLE}" run build
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/script/embed_web_assets.py"
                --dist "${CMAKE_CURRENT_SOURCE_DIR}/web/dist"
                --out "${OTNS_GENERATED_WEB_CPP}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/web"
        DEPENDS ${OTNS_WEB_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/script/embed_web_assets.py"
        COMMENT "Building Vite web visualizer and generating embedded C++ assets"
    )
else()
    add_custom_command(
        OUTPUT "${OTNS_GENERATED_WEB_CPP}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/script/embed_web_assets.py"
                --out "${OTNS_GENERATED_WEB_CPP}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/script/embed_web_assets.py"
        COMMENT "Generating headless fallback embedded web asset (OTNS_BUILD_WEB=OFF)"
    )
endif()

add_library(otns_server STATIC
    src/server/sha1_base64.cpp
    src/server/ws_server.cpp
    src/server/replay.cpp
    src/server/viz_publisher.cpp
    src/server/rpc_handler.cpp
    src/cli/repl.cpp
    "${OTNS_GENERATED_WEB_CPP}"
)
target_include_directories(otns_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(otns_server
    PUBLIC
        otns_core
    PRIVATE
        otns_build_options
)

add_executable(otns
    src/cli/main.cpp
)
target_link_libraries(otns PRIVATE otns_server otns_build_options)

# -----------------------------------------------------------------------------
# 5. ot-rfsim v3 External Node Platform Library & Standalone Binaries
#    Built as a decoupled standalone CMake project (OT_PLATFORM=external) so
#    root OTNS can link ot-nexus-platform without colliding with openthread-ftd.
# -----------------------------------------------------------------------------
if(OTNS_BUILD_RFSIM)
    include(ExternalProject)

    set(OTNS_RFSIM_BIN_DIR "${CMAKE_CURRENT_BINARY_DIR}/ot-rfsim")
    set(OTNS_RFSIM_CLI_PATH "${OTNS_RFSIM_BIN_DIR}/ot-cli-ftd-rfsim${CMAKE_EXECUTABLE_SUFFIX}")
    set(OTNS_RFSIM_RCP_PATH "${OTNS_RFSIM_BIN_DIR}/ot-rcp-rfsim${CMAKE_EXECUTABLE_SUFFIX}")
    set(OTNS_MOCK_MATTER_PATH "${OTNS_RFSIM_BIN_DIR}/mock_matter_node${CMAKE_EXECUTABLE_SUFFIX}")

    set(OTNS_RFSIM_BYPRODUCTS
        "${OTNS_RFSIM_CLI_PATH}"
        "${OTNS_RFSIM_RCP_PATH}"
    )
    if(OTNS_BUILD_TESTS)
        list(APPEND OTNS_RFSIM_BYPRODUCTS "${OTNS_MOCK_MATTER_PATH}")
    endif()

    set(OTNS_RFSIM_CMAKE_ARGS
        -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
        -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
        -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
        -DOT_DIR=${CMAKE_CURRENT_SOURCE_DIR}/openthread
        -DOTNS_ENABLE_SANITIZERS=${OTNS_ENABLE_SANITIZERS}
        -DOTNS_WERROR=${OTNS_WERROR}
        -DOT_RFSIM_BUILD_MOCK_MATTER=${OTNS_BUILD_TESTS}
    )

    ExternalProject_Add(ot_rfsim_standalone
        SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ot-rfsim"
        BINARY_DIR "${OTNS_RFSIM_BIN_DIR}"
        CMAKE_GENERATOR "${CMAKE_GENERATOR}"
        CMAKE_ARGS ${OTNS_RFSIM_CMAKE_ARGS}
        BUILD_ALWAYS TRUE
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS ${OTNS_RFSIM_BYPRODUCTS}
        USES_TERMINAL_BUILD TRUE
    )

    add_custom_target(ot-cli-ftd-rfsim DEPENDS ot_rfsim_standalone)
    add_custom_target(ot-rcp-rfsim DEPENDS ot_rfsim_standalone)
    if(OTNS_BUILD_TESTS)
        add_custom_target(mock_matter_node DEPENDS ot_rfsim_standalone)
    endif()
endif()

# -----------------------------------------------------------------------------
# 6. Tests (CTest + doctest)
# -----------------------------------------------------------------------------
if(OTNS_BUILD_TESTS)
    enable_testing()

    add_executable(test_protocol
        tests/test_main.cpp
        tests/test_protocol.cpp
    )
    target_link_libraries(test_protocol PRIVATE otns_protocol otns_doctest otns_build_options)
    add_test(NAME test_protocol COMMAND test_protocol)

    add_executable(test_simulation
        tests/test_main.cpp
        tests/test_simulation.cpp
    )
    target_link_libraries(test_simulation PRIVATE otns_core otns_doctest otns_build_options)
    add_test(NAME test_simulation COMMAND test_simulation)

    add_executable(test_core_features
        tests/test_main.cpp
        tests/test_core_features.cpp
    )
    target_link_libraries(test_core_features PRIVATE otns_core otns_doctest otns_build_options)
    add_test(NAME test_core_features COMMAND test_core_features)

    add_executable(test_server_rpc
        tests/test_main.cpp
        tests/test_server_rpc.cpp
    )
    target_link_libraries(test_server_rpc PRIVATE otns_server otns_doctest otns_build_options)
    if(OTNS_BUILD_RFSIM)
        target_compile_definitions(test_server_rpc PRIVATE
            OTNS_RFSIM_CLI_BIN="${OTNS_RFSIM_CLI_PATH}"
        )
        add_dependencies(test_server_rpc ot_rfsim_standalone)
    endif()
    add_test(NAME test_server_rpc COMMAND test_server_rpc)

    if(OTNS_BUILD_RFSIM)
        add_executable(test_rfsim_hybrid
            tests/test_main.cpp
            tests/test_rfsim_hybrid.cpp
        )
        target_link_libraries(test_rfsim_hybrid PRIVATE otns_core otns_doctest otns_build_options)
        target_compile_definitions(test_rfsim_hybrid PRIVATE
            OTNS_RFSIM_CLI_BIN="${OTNS_RFSIM_CLI_PATH}"
            OTNS_MOCK_MATTER_BIN="${OTNS_MOCK_MATTER_PATH}"
        )
        add_dependencies(test_rfsim_hybrid ot_rfsim_standalone)
        add_test(NAME test_rfsim_hybrid COMMAND test_rfsim_hybrid)
    endif()

    add_executable(bench_scale
        tests/bench_scale.cpp
    )
    target_link_libraries(bench_scale PRIVATE otns_core otns_build_options)
    add_test(NAME test_scale_100_nodes COMMAND bench_scale 100 300)
endif()
