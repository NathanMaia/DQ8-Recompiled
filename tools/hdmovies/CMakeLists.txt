# dq8-movie-cleaner -- temporal cleanup of the movie frames, run by the HD movies generator.
#
# Configured standalone:
#   cmake -S tools/hdmovies -B build/hdmovies -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/hdmovies --target dq8-movie-cleaner
#
# The game build adds this directory as well (root CMakeLists.txt). MSVC only: the code uses
# AVX2 intrinsics and the wide-character entry point wmain.

cmake_minimum_required(VERSION 3.24)
project(dq8_hdmovies LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "dq8-movie-cleaner is built with MSVC only.")
endif()

add_executable(dq8-movie-cleaner movie_cleaner.cpp)
set_target_properties(dq8-movie-cleaner PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)
target_compile_options(dq8-movie-cleaner PRIVATE /O2 /arch:AVX2 /fp:precise /EHsc)
