list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")

add_executable(baol_tests
    test_api.cpp
    test_push_stream.cpp
    test_file_stream.cpp
    test_fx.cpp
    test_network.cpp
    test_record.cpp
    test_3d.cpp
    test_cpp_facade.cpp
    test_client_scenarios.cpp)

target_link_libraries(baol_tests PRIVATE BAOL Catch2::Catch2WithMain)
if(WIN32)
    # The fixtures spin up a local HTTP server, which needs Winsock.
    target_link_libraries(baol_tests PRIVATE ws2_32)
endif()
target_include_directories(baol_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/support"
    "${CMAKE_CURRENT_SOURCE_DIR}/../include")
target_compile_definitions(baol_tests PRIVATE
    BAOL_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")

if(MSVC)
    target_compile_options(baol_tests PRIVATE /W4)
else()
    target_compile_options(baol_tests PRIVATE -Wall -Wextra)
endif()

include(Catch)
# A cross-compiled binary cannot be executed on the build host, so the test
# discovery step is skipped: the executable is built to be copied to the target
# machine (BAOL_TEST_DATA_DIR points it at the fixtures there).
if(NOT CMAKE_CROSSCOMPILING)
    catch_discover_tests(baol_tests
    PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "ALSOFT_LOGLEVEL=2")
endif()

if(UNIX AND NOT CMAKE_CROSSCOMPILING AND BAOL_BUILD_SHARED)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    find_program(BAOL_TEST_OPENSSL openssl)
    if(Python3_Interpreter_FOUND AND BAOL_TEST_OPENSSL)
        add_test(NAME baol_network_faults
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run_network_faults.py"
                "$<TARGET_FILE:BAOL>" --openssl "${BAOL_TEST_OPENSSL}")
        set_tests_properties(baol_network_faults PROPERTIES TIMEOUT 60)
    endif()
endif()
