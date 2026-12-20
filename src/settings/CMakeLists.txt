# The Ounce2NX settings app (homebrew NRO) on borealis, and a desktop build of
# the same screens for scripted screenshots.
#
#   scripts/build-settings.sh switch    -> build/Ounce2NX.nro (make does this)
#   scripts/build-settings.sh desktop   -> build/settings-desktop/o2n-settings
#
# borealis (xfangfang's fork) is cloned to external/borealis by
# scripts/bootstrap.sh at a fixed commit.
cmake_minimum_required(VERSION 3.20)

get_filename_component(O2N_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(BOREALIS_DIR "${O2N_ROOT}/external/borealis" CACHE PATH "borealis checkout")
set(BOREALIS_LIBRARY "${BOREALIS_DIR}/library")
if(NOT EXISTS "${BOREALIS_LIBRARY}/CMakeLists.txt")
    message(FATAL_ERROR "No borealis at ${BOREALIS_DIR}: run ./scripts/bootstrap.sh")
endif()

if(NOT PLATFORM_DESKTOP AND NOT PLATFORM_SWITCH)
    set(PLATFORM_SWITCH ON CACHE BOOL "build for switch" FORCE)
endif()
if(PLATFORM_SWITCH)
    set(USE_DEKO3D ON CACHE BOOL "Using deko3d instead of OpenGL." FORCE)
else()
    set(USE_SDL2 ON CACHE BOOL "using sdl2" FORCE)
    # The system's SDL2 on Linux; borealis's own copy elsewhere (fetched by
    # scripts/build-settings.sh desktop).
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
        set(USE_SYSTEM_SDL2 ON CACHE BOOL "system SDL2" FORCE)
    else()
        set(USE_SYSTEM_SDL2 OFF CACHE BOOL "system SDL2" FORCE)
    endif()
    # macOS: an explicit oldest version. borealis links CoreWLAN (which its
    # desktop code uses) only when one is set.
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
        set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "oldest macOS")
    endif()
endif()
set(USE_SYSTEM_FMT OFF CACHE BOOL "")
set(USE_SYSTEM_TINYXML2 OFF CACHE BOOL "")
set(USE_SYSTEM_TWEENY OFF CACHE BOOL "")
include(CMakeDependentOption)
include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)
include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

project(o2n_settings C CXX)

if(PLATFORM_SWITCH)
    # borealis's toolchain file sets CMAKE_C_FLAGS / CMAKE_CXX_FLAGS as plain
    # variables (two include paths), which hide devkitPro's cached flags:
    # -march, -D__SWITCH__ and -mtp=soft.
    set(CMAKE_C_FLAGS "$CACHE{CMAKE_C_FLAGS} ${CMAKE_C_FLAGS}")
    set(CMAKE_CXX_FLAGS "$CACHE{CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS}")
    # borealis's deko3d renderer includes glm from devkitPro's portlibs: a
    # glm installed for the host does not reach the Switch compiler.
    if(NOT EXISTS "${DEVKITPRO}/portlibs/switch/include/glm/vec2.hpp")
        message(FATAL_ERROR "glm not found under ${DEVKITPRO}/portlibs/switch: "
            "install the devkitPro package switch-glm")
    endif()
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Read at configure time: a change of version.h configures the build again,
# so an old build folder does not keep the old version.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${O2N_ROOT}/include/o2n/version.h")
file(STRINGS "${O2N_ROOT}/include/o2n/version.h" O2N_VERSION_LINE REGEX "O2N_VERSION")
string(REGEX MATCH "\"([^\"]+)\"" _ "${O2N_VERSION_LINE}")
set(O2N_VERSION "${CMAKE_MATCH_1}")

# --- borealis ---------------------------------------------------------------
if(PLATFORM_DESKTOP)
    set(BRLS_RESOURCES_DIR "${CMAKE_BINARY_DIR}")
endif()
add_subdirectory("${BOREALIS_LIBRARY}" borealis EXCLUDE_FROM_ALL)
# Our notification manager in place of borealis's GPL-3.0 one.
include("${O2N_ROOT}/src/borealis_notify/notification_manager.cmake")

# --- the shared C code (settings, game.ini, dump discovery) ----------------
add_library(o2n_common STATIC
    ${O2N_ROOT}/src/common/config.c
    ${O2N_ROOT}/src/common/settings_model.c
    ${O2N_ROOT}/src/common/pgate.c
    ${O2N_ROOT}/src/common/upscale.c
    ${O2N_ROOT}/src/common/util.c
    ${O2N_ROOT}/src/common/log.c
    ${O2N_ROOT}/src/common/patch.c
    ${O2N_ROOT}/src/common/peek.c
    ${O2N_ROOT}/src/common/bisect.c
    ${O2N_ROOT}/src/common/dump.c
    ${O2N_ROOT}/src/common/npdm.c
    ${O2N_ROOT}/src/common/remove.c
    ${O2N_ROOT}/src/common/dlc.c
    ${O2N_ROOT}/src/common/content.c)
target_include_directories(o2n_common PUBLIC ${O2N_ROOT}/include)
target_compile_definitions(o2n_common PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(o2n_common PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

# --- resources: romfs on the console, build/resources on the desktop -------
if(PLATFORM_SWITCH)
    set(O2N_RES "${CMAKE_BINARY_DIR}/romfs")
else()
    set(O2N_RES "${CMAKE_BINARY_DIR}/resources")
endif()
set(O2N_RES_STAMP "${CMAKE_BINARY_DIR}/resources.stamp")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(GLOB O2N_LICENSE_TEXTS CONFIGURE_DEPENDS "${O2N_ROOT}/third_party/licenses/*.txt")
list(APPEND O2N_LICENSE_TEXTS "${O2N_ROOT}/scripts/collect-licenses.py")
set(O2N_RES_COMMANDS
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/i18n/en-US" "${O2N_RES}/i18n/en-US"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/material" "${O2N_RES}/material"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/img/sys" "${O2N_RES}/img/sys"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/res" "${O2N_RES}"
    # The licences of what the NRO contains, with their index
    # (scripts/collect-licenses.py, docs/licences.md).
    COMMAND "${Python3_EXECUTABLE}" -I "${O2N_ROOT}/scripts/collect-licenses.py" settings
            --out "${O2N_RES}/licenses")
file(GLOB_RECURSE O2N_OWN_RES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/res/*")
if(PLATFORM_DESKTOP)
    # The console draws with its system fonts; the desktop build ships
    # borealis's.
    list(APPEND O2N_RES_COMMANDS
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/font" "${O2N_RES}/font")
endif()
add_custom_command(OUTPUT "${O2N_RES_STAMP}"
    ${O2N_RES_COMMANDS}
    COMMAND ${CMAKE_COMMAND} -E touch "${O2N_RES_STAMP}"
    DEPENDS ${O2N_OWN_RES} ${O2N_LICENSE_TEXTS}
    COMMENT "Assembling the settings app's resources")
add_custom_target(o2n_settings_resources DEPENDS "${O2N_RES_STAMP}")
if(PLATFORM_SWITCH)
    gen_dksh("${O2N_RES}/shaders")
endif()

# --- the app ----------------------------------------------------------------
set(O2N_UI_SOURCES
    main.cpp
    kit.cpp
    games.cpp
    game_tab.cpp
    console_tab.cpp
    remove_page.cpp
    script.cpp)
if(PLATFORM_SWITCH)
    list(APPEND O2N_UI_SOURCES platform_switch.c
        "${BOREALIS_LIBRARY}/lib/platforms/switch/switch_wrapper.c")
else()
    list(APPEND O2N_UI_SOURCES platform_desktop.c)
endif()
add_executable(o2n-settings ${O2N_UI_SOURCES})
add_dependencies(o2n-settings o2n_settings_resources)
target_compile_definitions(o2n-settings PRIVATE O2N_UI_VERSION="${O2N_VERSION}")
target_compile_options(o2n-settings PRIVATE -ffunction-sections -fdata-sections -Wall
    -Wno-unused-parameter)
target_link_libraries(o2n-settings PRIVATE borealis o2n_common)
if(PLATFORM_DESKTOP)
    target_compile_definitions(o2n-settings PRIVATE O2N_UI_DESKTOP=1)
else()
    set(O2N_ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg")
    add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/Ounce2NX.nro"
        COMMAND ${NX_NACPTOOL_EXE} --create "Ounce2NX settings" "Ounce2NX contributors"
                "${O2N_VERSION}" o2n-settings.nacp
        COMMAND ${NX_ELF2NRO_EXE} o2n-settings.elf Ounce2NX.nro --icon=${O2N_ICON}
                --nacp=o2n-settings.nacp --romfsdir=${O2N_RES}
        DEPENDS o2n-settings "${O2N_RES_STAMP}" "${O2N_ICON}"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        COMMENT "Building Ounce2NX.nro")
    add_custom_target(o2n_settings_nro ALL DEPENDS "${CMAKE_BINARY_DIR}/Ounce2NX.nro")
endif()
