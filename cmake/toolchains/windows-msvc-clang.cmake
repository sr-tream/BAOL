# Windows cross-compilation with clang-cl against the MSVC toolchain + Windows SDK
# installed under /opt/msvc (xwin / msvc-wine style layout).
#
# Requirements:
#   * MSVC toolchain at ${BAOL_MSVC_ROOT}/vc/tools/msvc/<version>
#   * Windows SDK at ${BAOL_MSVC_ROOT}/kits/10/{include,lib}/<sdk version>
#   * clang-cl, lld-link, llvm-lib, llvm-rc, llvm-mt in PATH
#
# try_compile re-reads this file in a scratch project without the parent cache, so
# every parameter is resolved from the environment (or defaults) here.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(DEFINED ENV{BAOL_MSVC_ROOT})
    set(BAOL_MSVC_ROOT "$ENV{BAOL_MSVC_ROOT}")
elseif(NOT BAOL_MSVC_ROOT)
    set(BAOL_MSVC_ROOT "/opt/msvc")
endif()
set(BAOL_MSVC_ARCH x64)

set(CMAKE_C_COMPILER clang-cl)
set(CMAKE_CXX_COMPILER clang-cl)
# Pin the target: clang-cl otherwise probes as the host platform (Linux), which
# makes CMake record MSVC_CXX_ARCHITECTURE_ID=x64 and injects the wrong machine.
set(CMAKE_C_COMPILER_TARGET x86_64-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET x86_64-windows-msvc)

# Native LLVM COFF tools: no Wine-hosted link.exe/lib.exe/rc.exe is required.
find_program(BAOL_LLD_LINK lld-link REQUIRED)
find_program(BAOL_LLVM_LIB llvm-lib REQUIRED)
find_program(BAOL_LLVM_RC llvm-rc REQUIRED)
find_program(BAOL_LLVM_MT llvm-mt REQUIRED)
set(CMAKE_AR "${BAOL_LLVM_LIB}" CACHE FILEPATH "LLVM COFF librarian" FORCE)
set(CMAKE_LINKER "${BAOL_LLD_LINK}" CACHE FILEPATH "LLVM COFF linker" FORCE)
set(CMAKE_MT "${BAOL_LLVM_MT}" CACHE FILEPATH "LLVM manifest tool" FORCE)
set(CMAKE_RC_COMPILER "${BAOL_LLVM_RC}" CACHE FILEPATH "LLVM resource compiler" FORCE)
set(CMAKE_C_COMPILER_LINKER "${BAOL_LLD_LINK}" CACHE FILEPATH "" FORCE)
set(CMAKE_CXX_COMPILER_LINKER "${BAOL_LLD_LINK}" CACHE FILEPATH "" FORCE)

# The MSVC assembler wrappers live outside PATH in this layout.
set(CMAKE_ASM_MASM_COMPILER "${BAOL_MSVC_ROOT}/bin/x64/ml64" CACHE FILEPATH "" FORCE)

add_link_options(/machine:x64)

# Locate the newest MSVC tools and Windows SDK present in the root.
file(GLOB _baol_msvc_versions "${BAOL_MSVC_ROOT}/vc/tools/msvc/*" "${BAOL_MSVC_ROOT}/VC/Tools/MSVC/*")
list(SORT _baol_msvc_versions)
list(GET _baol_msvc_versions -1 BAOL_MSVC_TOOLS)
file(GLOB _baol_sdk_versions "${BAOL_MSVC_ROOT}/kits/10/include/10.*")
list(SORT _baol_sdk_versions)
list(GET _baol_sdk_versions -1 BAOL_WINDOWS_SDK_INCLUDE)
get_filename_component(BAOL_WINDOWS_SDK_VERSION "${BAOL_WINDOWS_SDK_INCLUDE}" NAME)

if(NOT BAOL_MSVC_TOOLS OR NOT BAOL_WINDOWS_SDK_VERSION)
    message(FATAL_ERROR
        "MSVC toolchain not found under ${BAOL_MSVC_ROOT} "
        "(looked for vc/tools/msvc/* and kits/10/include/10.*)")
endif()

message(STATUS "BAOL: MSVC tools  ${BAOL_MSVC_TOOLS}")
message(STATUS "BAOL: Windows SDK ${BAOL_WINDOWS_SDK_VERSION}")

# Exported so nested try_compile projects resolve the same paths.
set(ENV{BAOL_MSVC_ROOT} "${BAOL_MSVC_ROOT}")

set(CMAKE_FIND_ROOT_PATH "${BAOL_MSVC_ROOT}/cmake/find_root/x64")
if(NOT EXISTS "${CMAKE_FIND_ROOT_PATH}")
    set(CMAKE_FIND_ROOT_PATH "${BAOL_MSVC_ROOT}")
endif()
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

include_directories(BEFORE SYSTEM
    "${BAOL_MSVC_TOOLS}/include"
    "${BAOL_MSVC_ROOT}/kits/10/include/${BAOL_WINDOWS_SDK_VERSION}/shared"
    "${BAOL_MSVC_ROOT}/kits/10/include/${BAOL_WINDOWS_SDK_VERSION}/ucrt"
    "${BAOL_MSVC_ROOT}/kits/10/include/${BAOL_WINDOWS_SDK_VERSION}/um"
    "${BAOL_MSVC_ROOT}/kits/10/include/${BAOL_WINDOWS_SDK_VERSION}/winrt")
link_directories(BEFORE
    "${BAOL_MSVC_TOOLS}/lib/x64"
    "${BAOL_MSVC_ROOT}/kits/10/lib/${BAOL_WINDOWS_SDK_VERSION}/ucrt/x64"
    "${BAOL_MSVC_ROOT}/kits/10/lib/${BAOL_WINDOWS_SDK_VERSION}/um/x64")

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "" FORCE)
