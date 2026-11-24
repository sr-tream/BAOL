# macOS cross-compilation from Linux.
#
# Two modes, selected by BAOL_MACOS_CROSS_MODE:
#
#   "sdk"     (default) plain clang with -target/-isysroot against a macOS SDK,
#             Mach-O links through ld64.lld.
#   "osxcross" use the osxcross compiler wrappers, which already carry the
#             -target/-isysroot/libc++ flags.
#
# Parameters (environment, re-read by try_compile scratch projects):
#   BAOL_MACOS_ARCH         arm64 (default) or x86_64
#   BAOL_MACOS_SDK_ROOT     macOS SDK; default: the osxcross SDK if present,
#                           otherwise <source>/build/macos-sdk/MacOSX.sdk
#   BAOL_MACOS_CROSS_MODE   sdk | osxcross
#   BAOL_OSXCROSS_ROOT      default $HOME/.local/opt/osxcross/target
#   BAOL_OSXCROSS_HOST      default <arch>-apple-darwin<latest in bin/>

set(CMAKE_SYSTEM_NAME Darwin)
set(CMAKE_SYSTEM_VERSION 1)

if(DEFINED ENV{BAOL_MACOS_ARCH})
    set(BAOL_MACOS_ARCH "$ENV{BAOL_MACOS_ARCH}")
elseif(NOT BAOL_MACOS_ARCH)
    set(BAOL_MACOS_ARCH "arm64")
endif()
if(NOT BAOL_MACOS_ARCH MATCHES "^(arm64|x86_64)$")
    message(FATAL_ERROR "BAOL_MACOS_ARCH must be arm64 or x86_64, got '${BAOL_MACOS_ARCH}'")
endif()
set(CMAKE_SYSTEM_PROCESSOR "${BAOL_MACOS_ARCH}")
set(CMAKE_OSX_ARCHITECTURES "${BAOL_MACOS_ARCH}" CACHE STRING "" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "")

if(DEFINED ENV{BAOL_MACOS_CROSS_MODE})
    set(BAOL_MACOS_CROSS_MODE "$ENV{BAOL_MACOS_CROSS_MODE}")
elseif(NOT BAOL_MACOS_CROSS_MODE)
    set(BAOL_MACOS_CROSS_MODE "sdk")
endif()

if(DEFINED ENV{BAOL_OSXCROSS_ROOT})
    set(BAOL_OSXCROSS_ROOT "$ENV{BAOL_OSXCROSS_ROOT}")
elseif(NOT BAOL_OSXCROSS_ROOT)
    set(BAOL_OSXCROSS_ROOT "$ENV{HOME}/.local/opt/osxcross/target")
endif()

set(ENV{BAOL_MACOS_ARCH} "${BAOL_MACOS_ARCH}")
set(ENV{BAOL_MACOS_CROSS_MODE} "${BAOL_MACOS_CROSS_MODE}")
set(ENV{BAOL_OSXCROSS_ROOT} "${BAOL_OSXCROSS_ROOT}")

if(BAOL_MACOS_CROSS_MODE STREQUAL "osxcross")
    if(DEFINED ENV{BAOL_OSXCROSS_HOST})
        set(BAOL_OSXCROSS_HOST "$ENV{BAOL_OSXCROSS_HOST}")
    elseif(NOT BAOL_OSXCROSS_HOST)
        file(GLOB _osxcross_hosts "${BAOL_OSXCROSS_ROOT}/bin/${BAOL_MACOS_ARCH}-apple-darwin*-clang")
        if(NOT _osxcross_hosts)
            message(FATAL_ERROR "osxcross compiler for ${BAOL_MACOS_ARCH} not found in ${BAOL_OSXCROSS_ROOT}/bin")
        endif()
        list(GET _osxcross_hosts 0 _osxcross_clang)
        get_filename_component(_osxcross_clang "${_osxcross_clang}" NAME)
        string(REGEX REPLACE "-clang$" "" BAOL_OSXCROSS_HOST "${_osxcross_clang}")
    endif()
    set(ENV{BAOL_OSXCROSS_HOST} "${BAOL_OSXCROSS_HOST}")

    set(CMAKE_C_COMPILER "${BAOL_OSXCROSS_ROOT}/bin/${BAOL_OSXCROSS_HOST}-clang")
    set(CMAKE_CXX_COMPILER "${BAOL_OSXCROSS_ROOT}/bin/${BAOL_OSXCROSS_HOST}-clang++")
    set(CMAKE_OBJC_COMPILER "${CMAKE_C_COMPILER}")
    set(CMAKE_OBJCXX_COMPILER "${CMAKE_CXX_COMPILER}")
    set(CMAKE_AR "${BAOL_OSXCROSS_ROOT}/bin/${BAOL_OSXCROSS_HOST}-ar" CACHE FILEPATH "" FORCE)
    set(CMAKE_RANLIB "${BAOL_OSXCROSS_ROOT}/bin/${BAOL_OSXCROSS_HOST}-ranlib" CACHE FILEPATH "" FORCE)
    set(CMAKE_INSTALL_NAME_TOOL "${BAOL_OSXCROSS_ROOT}/bin/${BAOL_OSXCROSS_HOST}-install_name_tool"
        CACHE FILEPATH "" FORCE)

    set(CMAKE_FIND_ROOT_PATH "${BAOL_OSXCROSS_ROOT}/SDK")
    set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
    set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
    set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
    set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
    return()
endif()

# --- "sdk" mode ------------------------------------------------------------
if(DEFINED ENV{BAOL_MACOS_SDK_ROOT})
    set(BAOL_MACOS_SDK_ROOT "$ENV{BAOL_MACOS_SDK_ROOT}")
elseif(NOT BAOL_MACOS_SDK_ROOT)
    file(GLOB _osxcross_sdks "${BAOL_OSXCROSS_ROOT}/SDK/MacOSX*.sdk")
    if(_osxcross_sdks)
        list(SORT _osxcross_sdks)
        list(GET _osxcross_sdks -1 BAOL_MACOS_SDK_ROOT)
    else()
        get_filename_component(BAOL_MACOS_SDK_ROOT
            "${CMAKE_CURRENT_LIST_DIR}/../../build/macos-sdk/MacOSX.sdk" ABSOLUTE)
    endif()
endif()
if(NOT IS_DIRECTORY "${BAOL_MACOS_SDK_ROOT}")
    message(FATAL_ERROR
        "macOS SDK not found at ${BAOL_MACOS_SDK_ROOT}.\n"
        "Point BAOL_MACOS_SDK_ROOT at a MacOSX*.sdk directory.")
endif()
set(ENV{BAOL_MACOS_SDK_ROOT} "${BAOL_MACOS_SDK_ROOT}")
set(CMAKE_OSX_SYSROOT "${BAOL_MACOS_SDK_ROOT}" CACHE PATH "" FORCE)

find_program(BAOL_MACOS_CLANG NAMES clang REQUIRED)
find_program(BAOL_MACOS_CLANGXX NAMES clang++ REQUIRED)
set(CMAKE_C_COMPILER "${BAOL_MACOS_CLANG}")
set(CMAKE_CXX_COMPILER "${BAOL_MACOS_CLANGXX}")
set(CMAKE_OBJC_COMPILER "${BAOL_MACOS_CLANG}")
set(CMAKE_OBJCXX_COMPILER "${BAOL_MACOS_CLANGXX}")

# Full paths are required: a bare compiler name keeps shadowing the resolved
# cache entry once CMP0126 is NEW, and enable_language(OBJC/OBJCXX) then rejects
# it as "not a full path".
set(_baol_macos_target "${BAOL_MACOS_ARCH}-apple-macos${CMAKE_OSX_DEPLOYMENT_TARGET}")
set(CMAKE_C_COMPILER_TARGET "${_baol_macos_target}")
set(CMAKE_CXX_COMPILER_TARGET "${_baol_macos_target}")
set(CMAKE_OBJC_COMPILER_TARGET "${_baol_macos_target}")
set(CMAKE_OBJCXX_COMPILER_TARGET "${_baol_macos_target}")

# The host libc++ headers would otherwise leak in (and produce ABI the SDK's
# libc++.tbd does not export).
set(CMAKE_CXX_FLAGS_INIT "-nostdinc++ -isystem ${BAOL_MACOS_SDK_ROOT}/usr/include/c++/v1")
set(CMAKE_OBJCXX_FLAGS_INIT "-nostdinc++ -isystem ${BAOL_MACOS_SDK_ROOT}/usr/include/c++/v1")

find_program(BAOL_LLVM_AR llvm-ar REQUIRED)
find_program(BAOL_LLVM_RANLIB llvm-ranlib REQUIRED)
find_program(BAOL_LLVM_INSTALL_NAME_TOOL llvm-install-name-tool REQUIRED)
set(CMAKE_AR "${BAOL_LLVM_AR}" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${BAOL_LLVM_RANLIB}" CACHE FILEPATH "" FORCE)
set(CMAKE_INSTALL_NAME_TOOL "${BAOL_LLVM_INSTALL_NAME_TOOL}" CACHE FILEPATH "" FORCE)

# Apple's ld is not available on Linux; Mach-O links go through LLD.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")

set(CMAKE_FIND_ROOT_PATH "${BAOL_MACOS_SDK_ROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
