cmake_minimum_required(VERSION 3.24)

project(kage VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
include(GNUInstallDirs)

# ---------------------------------------------------------------------------
# Find the Ark (Kerfuffle) headers.
#
# Ark does not install its plugin headers, so they have to come from the
# matching source tree.  The version is detected from the installed ark
# binary, and the matching release tarball is fetched with FetchContent.
# Nothing is copied into this repository.
# ---------------------------------------------------------------------------
find_program(ARK_EXECUTABLE NAMES ark)
set(KAGE_ARK_VERSION "" CACHE STRING "Ark version to build the plugin against")

if(NOT KAGE_ARK_VERSION AND ARK_EXECUTABLE)
    execute_process(
        COMMAND "${ARK_EXECUTABLE}" --version
        OUTPUT_VARIABLE _kage_ark_version_output
        ERROR_QUIET)
    string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+"
        KAGE_ARK_VERSION "${_kage_ark_version_output}")
endif()

if(NOT KAGE_ARK_VERSION)
    message(FATAL_ERROR
        "Could not detect the installed Ark version. Pass -DKAGE_ARK_VERSION=x.y.z")
endif()

set(KAGE_ARK_SOURCE_DIR "" CACHE PATH
    "Existing Ark source tree containing the kerfuffle/ headers")

if(NOT KAGE_ARK_SOURCE_DIR)
    include(FetchContent)
    FetchContent_Declare(ark_headers
        URL "https://download.kde.org/stable/release-service/${KAGE_ARK_VERSION}/src/ark-${KAGE_ARK_VERSION}.tar.xz"
        SOURCE_SUBDIR __kage_headers_only__
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(ark_headers)
    set(KAGE_ARK_SOURCE_DIR "${ark_headers_SOURCE_DIR}")
endif()

if(NOT EXISTS "${KAGE_ARK_SOURCE_DIR}/kerfuffle/archiveinterface.h")
    message(FATAL_ERROR
        "Kerfuffle headers not found under ${KAGE_ARK_SOURCE_DIR}/kerfuffle")
endif()

# Ark generates this header during its own build.  For an out-of-tree plugin
# it only has to provide the visibility macro; the symbols themselves are
# imported from libkerfuffle.
file(WRITE "${CMAKE_BINARY_DIR}/generated/kerfuffle_export.h"
"#pragma once
#if defined(_WIN32)
#  define KERFUFFLE_EXPORT __declspec(dllimport)
#else
#  define KERFUFFLE_EXPORT
#endif
")

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)
find_package(KF6CoreAddons REQUIRED)
find_package(KF6I18n REQUIRED)
find_package(KF6WidgetsAddons REQUIRED)
find_package(KF6FileMetaData REQUIRED)
find_package(KF6Pty REQUIRED)

find_path(ARCHIVE_INCLUDE_DIR NAMES archive.h REQUIRED)
find_library(ARCHIVE_LIBRARY NAMES archive REQUIRED)

set(KERFUFFLE_LIBRARY "" CACHE FILEPATH
    "Path to libkerfuffle.so (the versioned file is fine)")

if(NOT KERFUFFLE_LIBRARY AND ARK_EXECUTABLE)
    find_program(LDD_EXECUTABLE NAMES ldd)
    if(LDD_EXECUTABLE)
        execute_process(COMMAND "${LDD_EXECUTABLE}" "${ARK_EXECUTABLE}"
            OUTPUT_VARIABLE _kage_ldd_output
            ERROR_QUIET)
        string(REGEX MATCH "libkerfuffle\\.so[^ \t\r\n]* => ([^ \t\r\n]+)"
            _kage_kerfuffle_match "${_kage_ldd_output}")
        if(_kage_kerfuffle_match)
            set(KERFUFFLE_LIBRARY "${CMAKE_MATCH_1}")
        endif()
    endif()
endif()

if(NOT KERFUFFLE_LIBRARY)
    file(GLOB _kage_kerfuffle_candidates
        "/usr/lib/libkerfuffle.so.*"
        "/usr/lib64/libkerfuffle.so.*"
        "/usr/lib/*/libkerfuffle.so.*"
        "/usr/local/lib/libkerfuffle.so.*"
        "/usr/local/lib64/libkerfuffle.so.*")
    list(SORT _kage_kerfuffle_candidates COMPARE NATURAL ORDER DESCENDING)
    list(LENGTH _kage_kerfuffle_candidates _kage_kerfuffle_count)
    if(_kage_kerfuffle_count GREATER 0)
        list(GET _kage_kerfuffle_candidates 0 KERFUFFLE_LIBRARY)
    endif()
endif()

if(NOT KERFUFFLE_LIBRARY OR NOT EXISTS "${KERFUFFLE_LIBRARY}")
    message(FATAL_ERROR
        "Could not find libkerfuffle.so. Install Ark, or pass -DKERFUFFLE_LIBRARY=/path/to/libkerfuffle.so.26")
endif()

# ---------------------------------------------------------------------------
# Install location for Qt plugins
# ---------------------------------------------------------------------------
set(KAGE_PLUGIN_SUBDIR "" CACHE STRING
    "Plugin install subdirectory (relative to the install prefix)")

if(NOT KAGE_PLUGIN_SUBDIR)
    find_program(QTPATHS6 NAMES qtpaths6 qtpaths-qt6)
    if(QTPATHS6)
        execute_process(COMMAND "${QTPATHS6}" --query QT_INSTALL_PLUGINS
            OUTPUT_VARIABLE _kage_qt_plugins
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        execute_process(COMMAND "${QTPATHS6}" --query QT_INSTALL_PREFIX
            OUTPUT_VARIABLE _kage_qt_prefix
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
    endif()

    if(NOT _kage_qt_plugins)
        find_program(QMAKE6 NAMES qmake6 qmake-qt6)
        if(QMAKE6)
            execute_process(COMMAND "${QMAKE6}" -query QT_INSTALL_PLUGINS
                OUTPUT_VARIABLE _kage_qt_plugins
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
            execute_process(COMMAND "${QMAKE6}" -query QT_INSTALL_PREFIX
                OUTPUT_VARIABLE _kage_qt_prefix
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
        endif()
    endif()

    if(_kage_qt_plugins AND _kage_qt_prefix)
        file(RELATIVE_PATH _kage_qt_rel
            "${_kage_qt_prefix}" "${_kage_qt_plugins}")
        if(NOT IS_ABSOLUTE "${_kage_qt_rel}"
           AND NOT _kage_qt_rel MATCHES "^\\.\\.")
            set(KAGE_PLUGIN_SUBDIR "${_kage_qt_rel}")
        endif()
    endif()
endif()

if(NOT KAGE_PLUGIN_SUBDIR)
    set(KAGE_PLUGIN_SUBDIR "${CMAKE_INSTALL_LIBDIR}/qt6/plugins")
endif()

message(STATUS "kage: Ark headers     : ${KAGE_ARK_SOURCE_DIR}")
message(STATUS "kage: libkerfuffle    : ${KERFUFFLE_LIBRARY}")
message(STATUS "kage: plugin install  : ${KAGE_PLUGIN_SUBDIR}/kerfuffle")

# ---------------------------------------------------------------------------
# Plugin
# ---------------------------------------------------------------------------
add_library(kerfuffle_age MODULE
    src/ageplugin.cpp
    src/ageformat.cpp
    src/agebackend.cpp
    src/agearchive.cpp
    src/agequeries.cpp
)

target_include_directories(kerfuffle_age PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${KAGE_ARK_SOURCE_DIR}/kerfuffle"
    "${CMAKE_BINARY_DIR}/generated"
    "${ARCHIVE_INCLUDE_DIR}"
)

target_link_libraries(kerfuffle_age PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    KF6::CoreAddons
    KF6::I18n
    KF6::WidgetsAddons
    KF6::FileMetaData
    KF6::Pty
    "${KERFUFFLE_LIBRARY}"
    "${ARCHIVE_LIBRARY}"
)

set_target_properties(kerfuffle_age PROPERTIES
    PREFIX ""
    OUTPUT_NAME "kerfuffle_age"
)

target_compile_options(kerfuffle_age PRIVATE -Wall -Wextra)

install(TARGETS kerfuffle_age
    LIBRARY DESTINATION "${KAGE_PLUGIN_SUBDIR}/kerfuffle")

install(FILES mime/application-x-age.xml
    DESTINATION "${CMAKE_INSTALL_DATADIR}/mime/packages")
