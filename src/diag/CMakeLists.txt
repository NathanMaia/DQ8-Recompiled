# dq8_diag -- the session log and its probes: host facts, the process's CPU and
# memory, frame pacing and redaction. Plain C++ with no SDL, renderer or PS2
# runtime, so tools/diag builds and tests it on its own.

find_package(Threads REQUIRED)

add_library(dq8_diag STATIC
    host_info.cpp
    process_sampler.cpp
    session_log.cpp
    session_log_instance.cpp
)
# Includes are written as "diag/<header>.h", relative to src.
target_include_directories(dq8_diag PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(dq8_diag PUBLIC Threads::Threads)
