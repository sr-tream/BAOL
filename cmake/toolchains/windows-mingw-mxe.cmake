# Windows cross-compilation with the MXE toolchain installed in /mxe
# (i686-w64-mingw32.static.posix), used as the second mingw flavour.
#
# Parameters (environment):
#   BAOL_MXE_ROOT    default /mxe
#   BAOL_MXE_TARGET  default i686-w64-mingw32.static.posix

set(CMAKE_SYSTEM_NAME Windows)

if(DEFINED ENV{BAOL_MXE_ROOT})
    set(BAOL_MXE_ROOT "$ENV{BAOL_MXE_ROOT}")
elseif(NOT BAOL_MXE_ROOT)
    set(BAOL_MXE_ROOT "/mxe")
endif()

if(DEFINED ENV{BAOL_MXE_TARGET})
    set(BAOL_MXE_TARGET "$ENV{BAOL_MXE_TARGET}")
elseif(NOT BAOL_MXE_TARGET)
    set(BAOL_MXE_TARGET "i686-w64-mingw32.static.posix")
endif()

set(ENV{BAOL_MXE_ROOT} "${BAOL_MXE_ROOT}")
set(ENV{BAOL_MXE_TARGET} "${BAOL_MXE_TARGET}")

if(BAOL_MXE_TARGET MATCHES "^i686")
    set(CMAKE_SYSTEM_PROCESSOR x86)
elseif(BAOL_MXE_TARGET MATCHES "^aarch64")
    set(CMAKE_SYSTEM_PROCESSOR arm64)
else()
    set(CMAKE_SYSTEM_PROCESSOR x86_64)
endif()

set(CMAKE_C_COMPILER "${BAOL_MXE_ROOT}/usr/bin/${BAOL_MXE_TARGET}-gcc")
set(CMAKE_CXX_COMPILER "${BAOL_MXE_ROOT}/usr/bin/${BAOL_MXE_TARGET}-g++")
set(CMAKE_RC_COMPILER "${BAOL_MXE_ROOT}/usr/bin/${BAOL_MXE_TARGET}-windres" CACHE FILEPATH "" FORCE)

if(NOT EXISTS "${CMAKE_C_COMPILER}")
    message(FATAL_ERROR "MXE compiler not found: ${CMAKE_C_COMPILER}")
endif()

set(CMAKE_FIND_ROOT_PATH "${BAOL_MXE_ROOT}/usr/${BAOL_MXE_TARGET}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
