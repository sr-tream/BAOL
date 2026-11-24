# CPM.cmake bootstrap.
#
# The module is vendored in cmake/CPM.cmake (0.40.1) so that a fresh checkout
# configures offline. If the vendored copy is missing, it is downloaded once into
# the build tree and verified against the pinned hash.
#
# Offline dependency reuse: set CPM_SOURCE_CACHE (e.g. ~/.cache/CPM) and CPM
# reuses already downloaded dependency sources.

set(CPM_VERSION "0.40.1" CACHE STRING "CPM.cmake release to use")
set(CPM_SHA256 "117cbf2711572f113bab262933eb5187b08cfc06dce0714a1ee94f2183ddc3ec")

set(_cpm_vendored "${CMAKE_CURRENT_LIST_DIR}/CPM.cmake")
set(_cpm_cached "${CMAKE_BINARY_DIR}/cmake/CPM_${CPM_VERSION}.cmake")

if(EXISTS "${_cpm_vendored}")
    include("${_cpm_vendored}")
elseif(EXISTS "${_cpm_cached}")
    include("${_cpm_cached}")
else()
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/cmake")
    message(STATUS "BAOL: downloading CPM.cmake ${CPM_VERSION}")
    file(DOWNLOAD
        "https://github.com/cpm-cmake/CPM.cmake/releases/download/v${CPM_VERSION}/CPM.cmake"
        "${_cpm_cached}"
        EXPECTED_HASH "SHA256=${CPM_SHA256}"
        TIMEOUT 120
        INACTIVITY_TIMEOUT 60
        TLS_VERIFY ON
        STATUS _cpm_status)
    list(GET _cpm_status 0 _cpm_status_code)
    if(NOT _cpm_status_code EQUAL 0)
        list(GET _cpm_status 1 _cpm_status_message)
        file(REMOVE "${_cpm_cached}")
        message(FATAL_ERROR
            "BAOL: failed to download CPM.cmake ${CPM_VERSION}: ${_cpm_status_message}\n"
            "Restore ${_cpm_vendored} or place the file at ${_cpm_cached}.")
    endif()
    include("${_cpm_cached}")
endif()
