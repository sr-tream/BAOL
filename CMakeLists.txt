cmake_minimum_required(VERSION 3.21)

# BAOL - BASS Audio Open Library: an open (MIT) BASS 2.4 implementation on top
# of OpenAL-Soft, meant as a drop-in replacement for the proprietary libbass.
project(BAOL
    VERSION 0.1.0
    DESCRIPTION "BASS Audio Open Library - open BASS 2.4 API implementation on top of OpenAL-Soft"
    LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(BAOL_BUILD_TESTS "Build the test executables" ON)
option(BAOL_BUILD_TOOLS "Build the command line tools (pcm_dump)" OFF)
option(BAOL_BUILD_SHARED "Build BAOL as a shared library" OFF)
option(BAOL_USE_SYSTEM_OPENAL "Use an installed OpenAL instead of building OpenAL-Soft" OFF)
if(CMAKE_CROSSCOMPILING)
    set(_baol_system_curl_default OFF)
else()
    set(_baol_system_curl_default ON)
endif()
option(BAOL_USE_SYSTEM_CURL "Use the installed libcurl instead of CPR's built-in copy" ${_baol_system_curl_default})

if(BAOL_BUILD_SHARED)
    # The dependencies are static archives: they must be PIC to be linked into
    # libBAOL.so (OpenAL-Soft uses thread-local storage internally).
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

# Warning-free dependency build: several dependencies still use pre-3.5 CMake
# policies and enable "-Werror"-like developer warning sets.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

if(WIN32)
    # MinGW's headers default to an older Windows target, which hides APIs the
    # dependencies use (SHGetKnownFolderPath in OpenAL-Soft, for example).
    add_compile_definitions(_WIN32_WINNT=0x0601 WINVER=0x0601 NTDDI_VERSION=0x06010000)
endif()

if(MSVC)
    # OpenAL-Soft, cpr and curl must agree on the CRT with BAOL and its tests.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "" FORCE)
    add_compile_options(/utf-8 /W4 /permissive-)
else()
    add_compile_options(-Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# CPM
# ---------------------------------------------------------------------------
include(${CMAKE_CURRENT_LIST_DIR}/cmake/BootstrapCPM.cmake)

if(NOT DEFINED CPM_SOURCE_CACHE AND DEFINED ENV{CPM_SOURCE_CACHE})
    set(CPM_SOURCE_CACHE "$ENV{CPM_SOURCE_CACHE}")
endif()

# ---------------------------------------------------------------------------
# OpenAL-Soft
# ---------------------------------------------------------------------------
if(BAOL_USE_SYSTEM_OPENAL)
    find_package(OpenAL REQUIRED)
    add_library(BAOL::openal INTERFACE IMPORTED)
    target_link_libraries(BAOL::openal INTERFACE OpenAL::OpenAL)
else()
    set(LIBTYPE STATIC CACHE STRING "" FORCE)
    set(ALSOFT_UTILS OFF CACHE BOOL "" FORCE)
    set(ALSOFT_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ALSOFT_TESTS OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL_CONFIG OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL_HRTF_DATA OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL_AMBDEC_PRESETS OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL_UTILS OFF CACHE BOOL "" FORCE)
    set(ALSOFT_UPDATE_BUILD_VERSION OFF CACHE BOOL "" FORCE)
    set(ALSOFT_NO_CONFIG_UTIL ON CACHE BOOL "" FORCE)
    set(ALSOFT_WERROR OFF CACHE BOOL "" FORCE)
    set(ALSOFT_EAX OFF CACHE BOOL "" FORCE)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Keep the dependency lean on Linux: ALSA/PulseAudio/PipeWire are enough.
        set(ALSOFT_BACKEND_OSS OFF CACHE BOOL "" FORCE)
        set(ALSOFT_BACKEND_SOLARIS OFF CACHE BOOL "" FORCE)
        set(ALSOFT_BACKEND_SNDIO OFF CACHE BOOL "" FORCE)
        set(ALSOFT_BACKEND_WAVE OFF CACHE BOOL "" FORCE)
    else()
        # Cross-compiling: without this, OpenAL-Soft's pkg-config probes find the
        # *host* Linux PipeWire/PulseAudio/ALSA headers and fail to compile them
        # for the target.
        set(ALSOFT_RTKIT OFF CACHE BOOL "" FORCE)
        set(ALSOFT_REQUIRE_RTKIT OFF CACHE BOOL "" FORCE)
        foreach(_baol_linux_backend PIPEWIRE PULSEAUDIO ALSA OSS SOLARIS SNDIO WAVE)
            set(ALSOFT_BACKEND_${_baol_linux_backend} OFF CACHE BOOL "" FORCE)
            set(ALSOFT_REQUIRE_${_baol_linux_backend} OFF CACHE BOOL "" FORCE)
        endforeach()
    endif()

    CPMAddPackage(
        NAME openal-soft
        GITHUB_REPOSITORY kcat/openal-soft
        GIT_TAG 1.24.2
        EXCLUDE_FROM_ALL YES
        OPTIONS
            "LIBTYPE STATIC"
            "ALSOFT_UTILS OFF"
            "ALSOFT_EXAMPLES OFF"
            "ALSOFT_TESTS OFF"
            "ALSOFT_INSTALL OFF")

    # fmt 11.1.1, vendored by OpenAL-Soft, uses malloc/free without including
    # <cstdlib>; libc++ (llvm-mingw) and newer libstdc++ do not get it
    # transitively. Force the header in for the dependency only.
    if(NOT MSVC)
        # clang-cl builds against the MSVC STL, which is unaffected (and rejects
        # -include in this form), so this is limited to libc++/libstdc++ targets.
        foreach(_baol_alsoft_target IN ITEMS alsoft.fmt alsoft.common OpenAL)
            if(TARGET ${_baol_alsoft_target})
                target_compile_options(${_baol_alsoft_target} PRIVATE
                    "$<$<COMPILE_LANG_AND_ID:CXX,Clang,GNU,AppleClang>:-include;cstdlib>")
            endif()
        endforeach()
    endif()

    add_library(BAOL::openal INTERFACE IMPORTED)
    if(TARGET OpenAL::OpenAL)
        target_link_libraries(BAOL::openal INTERFACE OpenAL::OpenAL)
    else()
        target_link_libraries(BAOL::openal INTERFACE OpenAL)
    endif()
endif()

# ---------------------------------------------------------------------------
# CPR (curl wrapper)
# ---------------------------------------------------------------------------
set(CPR_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CPR_USE_SYSTEM_CURL ${BAOL_USE_SYSTEM_CURL} CACHE BOOL "" FORCE)
set(CPR_CURL_NOSIGNAL ON CACHE BOOL "" FORCE)
set(CPR_ENABLE_LINTING OFF CACHE BOOL "" FORCE)
set(CPR_ENABLE_CPPCHECK OFF CACHE BOOL "" FORCE)
set(CPR_ENABLE_CURL_HTTP_ONLY ON CACHE BOOL "" FORCE)
if(APPLE)
    set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
    set(USE_APPLE_IDN ON CACHE BOOL "" FORCE)
    set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
    set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
    set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
    set(CPR_FORCE_DARWINSSL_BACKEND ON CACHE BOOL "" FORCE)
endif()

CPMAddPackage(
    NAME cpr
    GITHUB_REPOSITORY libcpr/cpr
    GIT_TAG 1.11.1
    EXCLUDE_FROM_ALL YES
    OPTIONS
        "CPR_BUILD_TESTS OFF"
        "CPR_USE_SYSTEM_CURL ${BAOL_USE_SYSTEM_CURL}"
        "CPR_ENABLE_CURL_HTTP_ONLY ON")

# cpr (and the curl it may build) append -Werror to CMAKE_CXX_FLAGS for every
# non-MSVC compiler. That is fine for cpr's own CI, but a newer clang emits
# warnings cpr has never seen (e.g. -Wlifetime-safety-*), so embedded builds have
# to downgrade the error. -Wno-error comes after -Werror on the command line.
foreach(_baol_dependency IN ITEMS cpr libcurl_object libcurl_static libcurl)
    if(TARGET ${_baol_dependency})
        target_compile_options(${_baol_dependency} PRIVATE
            "$<$<COMPILE_LANG_AND_ID:C,Clang,GNU,AppleClang>:-Wno-error>"
            "$<$<COMPILE_LANG_AND_ID:CXX,Clang,GNU,AppleClang>:-Wno-error>")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# miniaudio (decoding: WAV / FLAC / MP3 / Vorbis)
# ---------------------------------------------------------------------------
CPMAddPackage(
    NAME miniaudio
    GITHUB_REPOSITORY mackron/miniaudio
    GIT_TAG 0.11.22
    DOWNLOAD_ONLY YES)

add_library(baol_miniaudio STATIC "${CMAKE_CURRENT_LIST_DIR}/src/third_party/miniaudio_impl.c")
target_include_directories(baol_miniaudio PUBLIC "${miniaudio_SOURCE_DIR}")
set_target_properties(baol_miniaudio PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ---------------------------------------------------------------------------
# BAOL library
# ---------------------------------------------------------------------------
set(BAOL_SOURCES
    src/core.cpp
    src/io.cpp
    src/decoder.cpp
    src/fx.cpp
    src/channel.cpp
    src/channel_api.cpp
    src/stream.cpp
    src/device.cpp
    src/record.cpp)

if(BAOL_BUILD_SHARED)
    add_library(BAOL SHARED ${BAOL_SOURCES})
else()
    add_library(BAOL STATIC ${BAOL_SOURCES})
endif()

add_library(BAOL::BAOL ALIAS BAOL)

target_include_directories(BAOL
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/include>"
        "$<INSTALL_INTERFACE:include>"
    PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/src")

target_link_libraries(BAOL
    PUBLIC BAOL::openal
    PRIVATE cpr::cpr baol_miniaudio)

if(WIN32)
    # cpr includes windows.h before bass.h can define this.
    target_compile_definitions(BAOL PRIVATE NOMINMAX)
    target_link_libraries(BAOL PRIVATE winmm ole32 uuid)
endif()
if(APPLE)
    # ALC capture / CoreAudio frameworks come with the OpenAL-Soft build; the
    # system OpenAL path needs them explicitly.
    if(BAOL_USE_SYSTEM_OPENAL)
        target_link_libraries(BAOL PRIVATE "-framework CoreAudio" "-framework AudioToolbox")
    endif()
endif()

set_target_properties(BAOL PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(BAOL_BUILD_SHARED)
    # The public headers decorate the BASS entry points with the import/export
    # macro when BAOL_SHARED is defined. On ELF/Mach-O the whole library is
    # exported (a position-sensitive visibility attribute would attach to the
    # return type of pointer-returning entry points).
    target_compile_definitions(BAOL PUBLIC BAOL_SHARED)
    if(WIN32)
        target_compile_definitions(BAOL PRIVATE BAOL_BUILDING_LIBRARY)
    endif()
endif()

if(MSVC)
    target_compile_options(BAOL PRIVATE /W4)
else()
    target_compile_options(BAOL PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# Tools
# ---------------------------------------------------------------------------
if(BAOL_BUILD_TOOLS)
    add_executable(baol_pcm_dump tools/pcm_dump.cpp)
    target_link_libraries(baol_pcm_dump PRIVATE BAOL)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(BAOL_BUILD_TESTS)
    target_compile_definitions(BAOL PRIVATE BAOL_TEST_PROBES)
    enable_testing()

    CPMAddPackage(
        NAME Catch2
        GITHUB_REPOSITORY catchorg/Catch2
        GIT_TAG v3.8.1
        EXCLUDE_FROM_ALL YES
        OPTIONS
            "BUILD_SHARED_LIBS OFF"
            "CATCH_BUILD_TESTING OFF"
            "CATCH_BUILD_EXAMPLES OFF"
            "CATCH_BUILD_EXTRA_TESTS OFF"
            "CATCH_INSTALL_DOCS OFF"
            "CATCH_INSTALL_EXTRAS OFF")

    add_subdirectory(tests)
endif()
