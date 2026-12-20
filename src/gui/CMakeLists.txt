# The Ounce2NX desktop app (borealis on SDL2): Linux, Windows and macOS.
#
#   scripts/build-gui.sh            -> build/gui/ounce2nx-gui (+ resources/, engine/)
#
# It shares the settings app's look (src/settings/kit.*) and its desktop
# script driver (script.*). borealis comes from scripts/fetch-borealis.sh,
# the file pickers from scripts/fetch-pfd.sh, the typeface (IBM Plex) from
# scripts/fetch-fonts.sh. borealis's own fonts are the console's: they do
# not go into this app.
cmake_minimum_required(VERSION 3.20)

get_filename_component(O2N_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(BOREALIS_DIR "${O2N_ROOT}/external/borealis" CACHE PATH "borealis checkout")
set(BOREALIS_LIBRARY "${BOREALIS_DIR}/library")
set(PFD_DIR "${O2N_ROOT}/external/portable-file-dialogs" CACHE PATH "portable-file-dialogs")
if(NOT EXISTS "${BOREALIS_LIBRARY}/CMakeLists.txt")
    message(FATAL_ERROR "No borealis at ${BOREALIS_DIR}: run ./scripts/fetch-borealis.sh")
endif()
if(NOT EXISTS "${PFD_DIR}/portable-file-dialogs.h")
    message(FATAL_ERROR "No portable-file-dialogs at ${PFD_DIR}: run ./scripts/fetch-pfd.sh")
endif()
set(O2N_FONTS "${O2N_ROOT}/external/fonts" CACHE PATH "IBM Plex fonts")
if(NOT EXISTS "${O2N_FONTS}/IBMPlexSans-Regular.ttf")
    message(FATAL_ERROR "No fonts at ${O2N_FONTS}: run ./scripts/fetch-fonts.sh")
endif()

# The system's SDL2 on Linux; borealis's own copy elsewhere.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    set(O2N_GUI_SYSTEM_SDL2_DEFAULT ON)
else()
    set(O2N_GUI_SYSTEM_SDL2_DEFAULT OFF)
endif()
option(O2N_GUI_SYSTEM_SDL2 "use the system's SDL2" ${O2N_GUI_SYSTEM_SDL2_DEFAULT})
if(NOT O2N_GUI_SYSTEM_SDL2 AND NOT EXISTS "${BOREALIS_LIBRARY}/lib/extern/SDL/CMakeLists.txt")
    message(FATAL_ERROR "No SDL2 in borealis: run ./scripts/build-gui.sh, or "
        "git -C external/borealis submodule update --init --depth 1 library/lib/extern/SDL")
endif()
# macOS: an explicit oldest version, the one the prebuilt tools need (.NET
# 10). borealis links CoreWLAN (which its desktop code uses) only when one
# is set.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "oldest macOS")
endif()

set(PLATFORM_DESKTOP ON CACHE BOOL "desktop" FORCE)
set(USE_SDL2 ON CACHE BOOL "using sdl2" FORCE)
set(USE_SYSTEM_SDL2 ${O2N_GUI_SYSTEM_SDL2} CACHE BOOL "system SDL2" FORCE)
set(USE_SYSTEM_FMT OFF CACHE BOOL "")
set(USE_SYSTEM_TINYXML2 OFF CACHE BOOL "")
set(USE_SYSTEM_TWEENY OFF CACHE BOOL "")
# No console window behind the app on Windows.
set(WIN32_TERMINAL OFF CACHE BOOL "" FORCE)
include(CMakeDependentOption)
include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)
include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

project(o2n_gui C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Read at configure time: a change of version.h configures the build again,
# so an old build folder does not keep the old version.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${O2N_ROOT}/include/o2n/version.h")
file(STRINGS "${O2N_ROOT}/include/o2n/version.h" O2N_VERSION_LINE REGEX "O2N_VERSION")
string(REGEX MATCH "\"([^\"]+)\"" _ "${O2N_VERSION_LINE}")
set(O2N_VERSION "${CMAKE_MATCH_1}")

# Resources are read from ./resources/; the app changes to its own folder.
set(BRLS_RESOURCES_DIR ".")
add_subdirectory("${BOREALIS_LIBRARY}" borealis EXCLUDE_FROM_ALL)
# Our notification manager in place of borealis's GPL-3.0 one.
include("${O2N_ROOT}/src/borealis_notify/notification_manager.cmake")

# --- resources next to the executable ---------------------------------------
# macOS: in the app bundle's Contents/Resources (engine.cpp appDir()), where
# borealis changes to (SDL_GetBasePath()).
if(APPLE)
    set(O2N_APP_DIR "${CMAKE_BINARY_DIR}/Ounce2NX.app/Contents/Resources")
else()
    set(O2N_APP_DIR "${CMAKE_BINARY_DIR}")
endif()
set(O2N_RES "${O2N_APP_DIR}/resources")
set(O2N_RES_STAMP "${CMAKE_BINARY_DIR}/resources.stamp")
set(O2N_SETTINGS_SRC "${O2N_ROOT}/src/settings")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(GLOB O2N_LICENSE_TEXTS CONFIGURE_DEPENDS "${O2N_ROOT}/third_party/licenses/*.txt")
list(APPEND O2N_LICENSE_TEXTS "${O2N_ROOT}/scripts/collect-licenses.py")
add_custom_command(OUTPUT "${O2N_RES_STAMP}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/i18n/en-US" "${O2N_RES}/i18n/en-US"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/material" "${O2N_RES}/material"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${BOREALIS_DIR}/resources/img/sys" "${O2N_RES}/img/sys"
    # borealis loads font/font.ttf as its regular face; desk.cpp the others.
    COMMAND ${CMAKE_COMMAND} -E make_directory "${O2N_RES}/font"
    COMMAND ${CMAKE_COMMAND} -E copy "${O2N_FONTS}/IBMPlexSans-Regular.ttf" "${O2N_RES}/font/font.ttf"
    COMMAND ${CMAKE_COMMAND} -E copy "${O2N_FONTS}/IBMPlexSans-SemiBold.ttf" "${O2N_RES}/font/semibold.ttf"
    COMMAND ${CMAKE_COMMAND} -E copy "${O2N_FONTS}/IBMPlexMono-Regular.ttf" "${O2N_RES}/font/mono.ttf"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${O2N_SETTINGS_SRC}/res" "${O2N_RES}"
    # The licences of what the app contains, with their index
    # (scripts/collect-licenses.py, docs/licences.md). The AppImage adds
    # those of what it carries besides.
    COMMAND "${Python3_EXECUTABLE}" -I "${O2N_ROOT}/scripts/collect-licenses.py" gui
            --out "${O2N_RES}/licenses"
    COMMAND ${CMAKE_COMMAND} -E touch "${O2N_RES_STAMP}"
    DEPENDS "${O2N_SETTINGS_SRC}/res/img/o2n_icon.png" "${O2N_FONTS}/IBMPlexSans-Regular.ttf"
            ${O2N_LICENSE_TEXTS}
    COMMENT "Assembling the desktop app's resources")
# The download helper: shipped with the app, never taken from a checkout.
set(O2N_FETCH "${O2N_APP_DIR}/engine/o2n_fetch.py")
add_custom_command(OUTPUT "${O2N_FETCH}"
    COMMAND ${CMAKE_COMMAND} -E copy "${O2N_ROOT}/tools/engine/o2n_fetch.py" "${O2N_FETCH}"
    DEPENDS "${O2N_ROOT}/tools/engine/o2n_fetch.py"
    COMMENT "Copying the download helper")
set(O2N_GUI_RESOURCE_FILES "${O2N_RES_STAMP}" "${O2N_FETCH}")
if(APPLE)
    # The app's icon (Contents/Resources/Ounce2NX.icns), from the settings
    # app's 256-pixel one with macOS's own sips and iconutil.
    set(O2N_ICONSET "${CMAKE_BINARY_DIR}/Ounce2NX.iconset")
    set(O2N_ICNS "${O2N_APP_DIR}/Ounce2NX.icns")
    set(O2N_ICON_STEPS)
    foreach(size 16 32 128 256)
        math(EXPR double "${size} * 2")
        list(APPEND O2N_ICON_STEPS
            COMMAND sips -s format png -z ${size} ${size} "${O2N_SETTINGS_SRC}/icon.jpg"
                    --out "${O2N_ICONSET}/icon_${size}x${size}.png" >/dev/null)
        if(double LESS_EQUAL 256)
            list(APPEND O2N_ICON_STEPS
                COMMAND sips -s format png -z ${double} ${double} "${O2N_SETTINGS_SRC}/icon.jpg"
                        --out "${O2N_ICONSET}/icon_${size}x${size}@2x.png" >/dev/null)
        endif()
    endforeach()
    add_custom_command(OUTPUT "${O2N_ICNS}"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${O2N_ICONSET}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${O2N_ICONSET}" "${O2N_APP_DIR}"
        ${O2N_ICON_STEPS}
        COMMAND iconutil -c icns -o "${O2N_ICNS}" "${O2N_ICONSET}"
        DEPENDS "${O2N_SETTINGS_SRC}/icon.jpg"
        COMMENT "Making the app's icon")
    list(APPEND O2N_GUI_RESOURCE_FILES "${O2N_ICNS}")
endif()
add_custom_target(o2n_gui_resources DEPENDS ${O2N_GUI_RESOURCE_FILES})

# --- the app ----------------------------------------------------------------
add_executable(ounce2nx-gui
    main.cpp
    app.cpp
    engine.cpp
    json.cpp
    paths.cpp
    pick.cpp
    proc.cpp
    tasks.cpp
    widgets.cpp
    desk.cpp
    setup_tab.cpp
    games_tab.cpp
    icon.cpp
    console_tab.cpp
    log_tab.cpp
    settings_tab.cpp
    ${O2N_SETTINGS_SRC}/kit.cpp
    ${O2N_SETTINGS_SRC}/script.cpp)
add_dependencies(ounce2nx-gui o2n_gui_resources)
target_include_directories(ounce2nx-gui PRIVATE ${O2N_SETTINGS_SRC} ${PFD_DIR}
    ${O2N_ROOT}/third_party/stb)
target_compile_definitions(ounce2nx-gui PRIVATE O2N_UI_DESKTOP=1 O2N_UI_VERSION="${O2N_VERSION}")
if(MSVC)
    target_compile_options(ounce2nx-gui PRIVATE /W3 /utf-8)
else()
    target_compile_options(ounce2nx-gui PRIVATE -Wall -Wno-unused-parameter)
endif()
target_link_libraries(ounce2nx-gui PRIVATE borealis)
if(WIN32)
    target_link_libraries(ounce2nx-gui PRIVATE ole32 shell32 uuid)
endif()
if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(ounce2nx-gui PRIVATE Threads::Threads)
endif()
if(APPLE)
    # An app bundle, build/gui/Ounce2NX.app. borealis changes to
    # SDL_GetBasePath() at its start: a bundle's Contents/Resources, but for
    # a bare executable a folder named Resources beside it if there is one
    # (resources/, on a disk that ignores case).
    set_target_properties(ounce2nx-gui PROPERTIES
        MACOSX_BUNDLE ON
        OUTPUT_NAME Ounce2NX
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME Ounce2NX
        MACOSX_BUNDLE_BUNDLE_VERSION "${O2N_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${O2N_VERSION}"
        MACOSX_BUNDLE_GUI_IDENTIFIER io.github.traumzip.ounce2nx
        MACOSX_BUNDLE_ICON_FILE Ounce2NX.icns)
endif()
