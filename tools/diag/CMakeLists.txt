# dq8-diag tests -- the session log's parts, tested without a game, a window or
# the PS2 runtime. Each test is its own executable and compiles only the sources
# it needs:
#
#   cmake -S tools/diag -B build/diag -G Ninja
#   cmake --build build/diag
#   ctest --test-dir build/diag --output-on-failure

cmake_minimum_required(VERSION 3.24)
project(dq8_diag_tests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

get_filename_component(DQ8_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
include("${DQ8_ROOT}/cmake/Dq8MsvcEnglishOutput.cmake")
dq8_use_english_msvc_output()
set(DQ8_DIAG_SRC "${DQ8_ROOT}/src/diag")

find_package(Threads REQUIRED)

enable_testing()

add_executable(dq8-diag-redact-tests redact_tests.cpp)
target_include_directories(dq8-diag-redact-tests PRIVATE "${DQ8_ROOT}/src")
add_test(NAME diag-redact COMMAND dq8-diag-redact-tests)
set_tests_properties(diag-redact PROPERTIES TIMEOUT 60)

add_executable(dq8-diag-frame-tests frame_meter_tests.cpp)
target_include_directories(dq8-diag-frame-tests PRIVATE "${DQ8_ROOT}/src")
add_test(NAME diag-frame COMMAND dq8-diag-frame-tests)
set_tests_properties(diag-frame PROPERTIES TIMEOUT 60)

add_executable(dq8-diag-host-tests host_info_tests.cpp "${DQ8_DIAG_SRC}/host_info.cpp")
target_include_directories(dq8-diag-host-tests PRIVATE "${DQ8_ROOT}/src")
target_link_libraries(dq8-diag-host-tests PRIVATE Threads::Threads)
add_test(NAME diag-host COMMAND dq8-diag-host-tests)
set_tests_properties(diag-host PROPERTIES TIMEOUT 60)

add_executable(dq8-diag-process-tests process_sampler_tests.cpp "${DQ8_DIAG_SRC}/process_sampler.cpp")
target_include_directories(dq8-diag-process-tests PRIVATE "${DQ8_ROOT}/src")
target_link_libraries(dq8-diag-process-tests PRIVATE Threads::Threads)
add_test(NAME diag-process COMMAND dq8-diag-process-tests)
set_tests_properties(diag-process PROPERTIES TIMEOUT 60)

add_executable(dq8-diag-session-tests session_log_tests.cpp "${DQ8_DIAG_SRC}/session_log.cpp")
target_include_directories(dq8-diag-session-tests PRIVATE "${DQ8_ROOT}/src")
target_link_libraries(dq8-diag-session-tests PRIVATE Threads::Threads)
add_test(NAME diag-session COMMAND dq8-diag-session-tests)
set_tests_properties(diag-session PROPERTIES TIMEOUT 60)
