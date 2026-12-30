# Version of a source tree, for DQ8_VERSION.
#
# The root CMakeLists.txt includes this module. The tests run it through
# cmake -P (tools/tests/test_version_cmake.py), so it does not touch the
# configure-time dependencies; the caller adds the VERSION file to them.

# dq8_read_version(<out> <source>)
# The first line of <source>/VERSION when it is one plain version token
# (letters, digits, '.', '_', '+', '-'). Otherwise `git describe --tags --always
# --dirty` in <source>. Otherwise 0.0.0-dev. The result is set in <out> of the
# caller's scope.
function(dq8_read_version out source)
    set(dq8_result "")

    if(EXISTS "${source}/VERSION")
        file(READ "${source}/VERSION" dq8_version_text)
        # `+`, not `*`: CMake fails when a MATCH is empty, and an empty first line is invalid anyway.
        string(REGEX MATCH "^[^\r\n]+" dq8_version_line "${dq8_version_text}")
        if(dq8_version_line MATCHES "^[A-Za-z0-9._+-]+$")
            set(dq8_result "${dq8_version_line}")
        endif()
    endif()

    if(dq8_result STREQUAL "")
        find_package(Git QUIET)
        if(Git_FOUND)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${source}"
                        describe --tags --always --dirty
                OUTPUT_VARIABLE dq8_git_describe
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                RESULT_VARIABLE dq8_git_describe_result)
            if(dq8_git_describe_result EQUAL 0 AND NOT dq8_git_describe STREQUAL "")
                set(dq8_result "${dq8_git_describe}")
            endif()
        endif()
    endif()

    if(dq8_result STREQUAL "")
        set(dq8_result "0.0.0-dev")
    endif()
    set(${out} "${dq8_result}" PARENT_SCOPE)
endfunction()
