cmake_minimum_required(VERSION 3.20)

project(dayo VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)

# dayo 0.1.0 targets wlroots 0.20 (the API used by core/server.cpp).
pkg_check_modules(WLROOTS REQUIRED wlroots-0.20)
pkg_check_modules(WAYLAND_SERVER REQUIRED wayland-server)
pkg_check_modules(XKB REQUIRED xkbcommon)
pkg_check_modules(LIBINPUT REQUIRED libinput)
pkg_check_modules(PIXMAN REQUIRED pixman-1)

option(DAYO_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(DAYO_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# Pure libraries (no wlroots dependency): config parser, tiling geometry,
# window-manager core + IPC protocol, rendering helpers.
add_library(dayo_config STATIC core/config.cpp)
target_include_directories(dayo_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(dayo_config PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_library(dayo_layout STATIC layout/layout.cpp)
target_link_libraries(dayo_layout PUBLIC dayo_config)
target_compile_options(dayo_layout PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_library(dayo_core STATIC core/wm.cpp core/ipc.cpp)
target_link_libraries(dayo_core PUBLIC dayo_config dayo_layout)
target_compile_options(dayo_core PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_library(dayo_render STATIC render/render.cpp)
target_link_libraries(dayo_render PUBLIC dayo_config dayo_layout)
target_compile_options(dayo_render PRIVATE -Wall -Wextra -Wpedantic -Werror)

# Some wlroots installs omit the generated protocol headers that their
# public headers include ("wlr-layer-shell-unstable-v1-protocol.h").
# Generate the one dayo needs from the vendored protocol XML.
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(WL_PROTOCOL_DIR ${CMAKE_CURRENT_BINARY_DIR}/wl_protocols)
file(MAKE_DIRECTORY ${WL_PROTOCOL_DIR})
execute_process(
    COMMAND ${WAYLAND_SCANNER} server-header
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/protocols/wlr-layer-shell-unstable-v1.xml
            ${WL_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-protocol.h
    RESULT_VARIABLE _wl_scanner_result)
if(NOT _wl_scanner_result EQUAL 0)
    message(FATAL_ERROR "wayland-scanner failed for wlr-layer-shell-unstable-v1.xml")
endif()

# wlroots' C headers are not valid C++ as-is in a few places: C99
# `[static N]` array bounds in prototypes, and struct fields named with
# C++ keywords (`namespace`, `class`). Copy the headers into the build
# tree and apply mechanical renames; layouts and ABIs are unchanged.
set(WL_PATCHED_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/wlroots_include)
file(REMOVE_RECURSE ${WL_PATCHED_INCLUDE})
list(GET WLROOTS_INCLUDE_DIRS 0 _wlroots_first_include)
file(COPY ${_wlroots_first_include}/wlr DESTINATION ${WL_PATCHED_INCLUDE})
file(GLOB_RECURSE _wlroots_headers ${WL_PATCHED_INCLUDE}/wlr/*.h)
foreach(_header IN LISTS _wlroots_headers)
    file(READ ${_header} _content)
    string(REPLACE "[static " "[" _content "${_content}")
    string(REPLACE "char *namespace;" "char *namespace_;" _content "${_content}")
    string(REPLACE "char *class;" "char *class_;" _content "${_content}")
    file(WRITE ${_header} "${_content}")
endforeach()
file(READ ${WL_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-protocol.h _proto)
string(REPLACE "const char *namespace" "const char *namespace_" _proto "${_proto}")
file(WRITE ${WL_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-protocol.h "${_proto}")

# The compositor.
add_executable(dayo core/main.cpp core/server.cpp
    ${WL_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-protocol.h)
target_include_directories(dayo PRIVATE ${WL_PATCHED_INCLUDE} ${WL_PROTOCOL_DIR})
target_link_libraries(dayo PRIVATE dayo_core dayo_render dayo_config
    ${WLROOTS_LIBRARIES} ${WAYLAND_SERVER_LIBRARIES} ${XKB_LIBRARIES} ${LIBINPUT_LIBRARIES})
target_include_directories(dayo PRIVATE
    ${WLROOTS_INCLUDE_DIRS} ${WAYLAND_SERVER_INCLUDE_DIRS} ${XKB_INCLUDE_DIRS}
    ${LIBINPUT_INCLUDE_DIRS} ${PIXMAN_INCLUDE_DIRS})
target_link_directories(dayo PRIVATE ${WLROOTS_LIBRARY_DIRS} ${WAYLAND_SERVER_LIBRARY_DIRS}
    ${XKB_LIBRARY_DIRS} ${LIBINPUT_LIBRARY_DIRS})
target_compile_definitions(dayo PRIVATE WLR_USE_UNSTABLE=1)
target_compile_options(dayo PRIVATE -Wall -Wextra -Wpedantic)

# IPC command-line client.
add_executable(dayoctl ctl/dayoctl.cpp)
target_link_libraries(dayoctl PRIVATE dayo_core)
target_compile_options(dayoctl PRIVATE -Wall -Wextra -Wpedantic -Werror)

install(TARGETS dayo dayoctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES dayo.conf DESTINATION ${CMAKE_INSTALL_DATADIR}/dayo RENAME dayo.conf.example)

# Tests ---------------------------------------------------------------------
option(DAYO_BUILD_TESTS "Build the dayo test suites" ON)
if(DAYO_BUILD_TESTS)
    enable_testing()

    add_executable(config_tests tests/config_tests.cpp)
    target_link_libraries(config_tests PRIVATE dayo_config)
    target_compile_options(config_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME config_tests COMMAND config_tests)

    add_executable(layout_tests tests/layout_tests.cpp)
    target_link_libraries(layout_tests PRIVATE dayo_layout)
    target_compile_options(layout_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME layout_tests COMMAND layout_tests)

    add_executable(wm_tests tests/wm_tests.cpp)
    target_link_libraries(wm_tests PRIVATE dayo_core)
    target_compile_options(wm_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME wm_tests COMMAND wm_tests)

    add_executable(ipc_tests tests/ipc_tests.cpp)
    target_link_libraries(ipc_tests PRIVATE dayo_core dayo_render ${WAYLAND_SERVER_LIBRARIES})
    target_include_directories(ipc_tests PRIVATE ${WAYLAND_SERVER_INCLUDE_DIRS})
    target_link_directories(ipc_tests PRIVATE ${WAYLAND_SERVER_LIBRARY_DIRS})
    target_compile_options(ipc_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME ipc_tests COMMAND ipc_tests)

    # Fake Wayland client used by the integration test. It speaks xdg-shell,
    # wlr-layer-shell and virtual-keyboard; the latter two protocol XMLs are
    # vendored under tests/protocols/ (not part of wayland-protocols).
    pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
    pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
    if(NOT WAYLAND_PROTOCOLS_DIR)
        set(WAYLAND_PROTOCOLS_DIR "/usr/share/wayland-protocols")
    endif()
    set(FAKE_CLIENT_PROTOCOL_DIR ${CMAKE_CURRENT_BINARY_DIR}/fake_client_protocol)
    file(MAKE_DIRECTORY ${FAKE_CLIENT_PROTOCOL_DIR})
    set(FAKE_CLIENT_XMLS
        ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/protocols/wlr-layer-shell-unstable-v1.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/protocols/virtual-keyboard-unstable-v1.xml)
    set(FAKE_CLIENT_SOURCES tests/fake_client.c)
    foreach(xml ${FAKE_CLIENT_XMLS})
        get_filename_component(xml_base ${xml} NAME_WE)
        set(header ${FAKE_CLIENT_PROTOCOL_DIR}/${xml_base}-protocol.h)
        set(code ${FAKE_CLIENT_PROTOCOL_DIR}/${xml_base}-protocol.c)
        add_custom_command(
            OUTPUT ${header}
            COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${header}
            DEPENDS ${xml}
            COMMENT "wayland-scanner client-header ${xml_base}")
        add_custom_command(
            OUTPUT ${code}
            COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${code}
            DEPENDS ${xml}
            COMMENT "wayland-scanner private-code ${xml_base}")
        list(APPEND FAKE_CLIENT_SOURCES ${header} ${code})
    endforeach()
    add_executable(fake_client ${FAKE_CLIENT_SOURCES})
    target_include_directories(fake_client PRIVATE ${FAKE_CLIENT_PROTOCOL_DIR}
        ${WAYLAND_CLIENT_INCLUDE_DIRS} ${XKB_INCLUDE_DIRS})
    target_link_libraries(fake_client PRIVATE ${WAYLAND_CLIENT_LIBRARIES} ${XKB_LIBRARIES})
    target_link_directories(fake_client PRIVATE ${WAYLAND_CLIENT_LIBRARY_DIRS} ${XKB_LIBRARY_DIRS})
    target_compile_options(fake_client PRIVATE -Wall -Wextra -Wpedantic)

    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_test(NAME integration
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration_test.py
                --dayo $<TARGET_FILE:dayo>
                --ctl $<TARGET_FILE:dayoctl>
                --fake $<TARGET_FILE:fake_client>
                --config ${CMAKE_CURRENT_SOURCE_DIR}/dayo.conf
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(integration PROPERTIES TIMEOUT 180)
    endif()
endif()
