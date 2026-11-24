# Windows cross-compilation with llvm-mingw (clang + libc++ + lld targeting
# *-w64-mingw32), as installed in /opt/llvm-mingw.
#
# Parameters (environment, so nested try_compile projects see them too):
#   BAOL_LLVM_MINGW_ROOT  default /opt/llvm-mingw
#   BAOL_MINGW_TRIPLE     default x86_64-w64-mingw32 (also i686/aarch64)

set(CMAKE_SYSTEM_NAME Windows)

if(DEFINED ENV{BAOL_LLVM_MINGW_ROOT})
    set(BAOL_LLVM_MINGW_ROOT "$ENV{BAOL_LLVM_MINGW_ROOT}")
elseif(NOT BAOL_LLVM_MINGW_ROOT)
    set(BAOL_LLVM_MINGW_ROOT "/opt/llvm-mingw")
endif()

if(DEFINED ENV{BAOL_MINGW_TRIPLE})
    set(BAOL_MINGW_TRIPLE "$ENV{BAOL_MINGW_TRIPLE}")
elseif(NOT BAOL_MINGW_TRIPLE)
    set(BAOL_MINGW_TRIPLE "x86_64-w64-mingw32")
endif()

if(BAOL_MINGW_TRIPLE MATCHES "^i686")
    set(CMAKE_SYSTEM_PROCESSOR x86)
elseif(BAOL_MINGW_TRIPLE MATCHES "^aarch64")
    set(CMAKE_SYSTEM_PROCESSOR arm64)
else()
    set(CMAKE_SYSTEM_PROCESSOR x86_64)
endif()

set(ENV{BAOL_MINGW_TRIPLE} "${BAOL_MINGW_TRIPLE}")
set(ENV{BAOL_LLVM_MINGW_ROOT} "${BAOL_LLVM_MINGW_ROOT}")

set(CMAKE_C_COMPILER "${BAOL_LLVM_MINGW_ROOT}/bin/${BAOL_MINGW_TRIPLE}-clang")
set(CMAKE_CXX_COMPILER "${BAOL_LLVM_MINGW_ROOT}/bin/${BAOL_MINGW_TRIPLE}-clang++")
set(CMAKE_AR "${BAOL_LLVM_MINGW_ROOT}/bin/${BAOL_MINGW_TRIPLE}-ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${BAOL_LLVM_MINGW_ROOT}/bin/${BAOL_MINGW_TRIPLE}-ranlib" CACHE FILEPATH "" FORCE)
set(CMAKE_RC_COMPILER "${BAOL_LLVM_MINGW_ROOT}/bin/${BAOL_MINGW_TRIPLE}-windres" CACHE FILEPATH "" FORCE)
set(CMAKE_DLLTOOL "${BAOL_LLVM_MINGW_ROOT}/bin/${BAOL_MINGW_TRIPLE}-dlltool" CACHE FILEPATH "" FORCE)

if(NOT EXISTS "${CMAKE_C_COMPILER}")
    message(FATAL_ERROR "llvm-mingw compiler not found: ${CMAKE_C_COMPILER}")
endif()

# Search the target sysroot for libraries, the host for build tools.
set(CMAKE_FIND_ROOT_PATH "${BAOL_LLVM_MINGW_ROOT}/${BAOL_MINGW_TRIPLE}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
