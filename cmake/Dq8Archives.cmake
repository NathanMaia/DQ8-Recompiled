# Source archives of the fetched dependencies, from thirdparty/archives.
#
# index.json lists one package per archive: the FetchContent name, the file,
# its SHA-256, and the git repository and tag the same dependency has upstream.
# An archive present in DQ8_ARCHIVES_DIR is unpacked from it, and must match
# its hash. A package with no archive is cloned from git at its tag, as before.
# Declaring a package downloads nothing: that happens when
# FetchContent_MakeAvailable or FetchContent_Populate runs for it. A
# FETCHCONTENT_SOURCE_DIR_<NAME> set by the caller still takes precedence.
#
# FetchContent keeps the first declaration of a name and ignores the others, so
# this file must be included before any other declaration of these names. Its
# own include guard makes a second include do nothing.

include_guard(GLOBAL)
include(FetchContent)

get_filename_component(_dq8_archives_default
    "${CMAKE_CURRENT_LIST_DIR}/../thirdparty/archives" ABSOLUTE)
set(DQ8_ARCHIVES_DIR "${_dq8_archives_default}" CACHE PATH
    "Folder with the third-party source archives and their index.json")
file(TO_CMAKE_PATH "${DQ8_ARCHIVES_DIR}" _dq8_archives_dir)

set(_dq8_index "${_dq8_archives_dir}/index.json")
if(NOT EXISTS "${_dq8_index}")
    message(FATAL_ERROR "DQ8 archives: no index.json in ${_dq8_archives_dir}")
endif()
file(READ "${_dq8_index}" _dq8_index_json)
string(JSON _dq8_count LENGTH "${_dq8_index_json}" packages)
math(EXPR _dq8_last "${_dq8_count} - 1")

foreach(_dq8_i RANGE ${_dq8_last})
    string(JSON _dq8_name GET "${_dq8_index_json}" packages ${_dq8_i} name)
    # payload.py builds SDL3 from its archive; CMake only looks for it.
    if(_dq8_name STREQUAL "sdl3")
        continue()
    endif()
    string(JSON _dq8_file GET "${_dq8_index_json}" packages ${_dq8_i} file)
    string(JSON _dq8_sha256 GET "${_dq8_index_json}" packages ${_dq8_i} sha256)
    string(JSON _dq8_git GET "${_dq8_index_json}" packages ${_dq8_i} git)
    string(JSON _dq8_tag GET "${_dq8_index_json}" packages ${_dq8_i} tag)

    if(EXISTS "${_dq8_archives_dir}/${_dq8_file}")
        message(STATUS "DQ8 archives: ${_dq8_name} from ${_dq8_file}")
        FetchContent_Declare(${_dq8_name}
            URL "${_dq8_archives_dir}/${_dq8_file}"
            URL_HASH SHA256=${_dq8_sha256}
            DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
    elseif(_dq8_name STREQUAL "toml11")
        # Its tests and docs carry submodules whose paths run past Windows' 260
        # characters. The recompiler needs the library alone.
        message(STATUS "DQ8 archives: ${_dq8_name} not in the archives; git ${_dq8_tag} is the fallback")
        FetchContent_Declare(${_dq8_name}
            GIT_REPOSITORY ${_dq8_git}
            GIT_TAG ${_dq8_tag}
            GIT_SHALLOW TRUE
            GIT_SUBMODULES "")
    else()
        message(STATUS "DQ8 archives: ${_dq8_name} not in the archives; git ${_dq8_tag} is the fallback")
        FetchContent_Declare(${_dq8_name}
            GIT_REPOSITORY ${_dq8_git}
            GIT_TAG ${_dq8_tag}
            GIT_SHALLOW TRUE)
    endif()
endforeach()

unset(_dq8_index)
unset(_dq8_index_json)
unset(_dq8_count)
unset(_dq8_last)
unset(_dq8_i)
unset(_dq8_name)
unset(_dq8_file)
unset(_dq8_sha256)
unset(_dq8_git)
unset(_dq8_tag)
