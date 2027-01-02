# Shared by the standalone GS dump harness and the game, so paths are
# relative to this file rather than either caller.

get_filename_component(DQ8_GFX_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(DQ8_GFX_PS2X_RUNTIME "${DQ8_GFX_ROOT}/thirdparty/PS2Recomp/ps2xRuntime")
include("${DQ8_GFX_ROOT}/cmake/Dq8HostSimd.cmake")

if(NOT EXISTS "${DQ8_GFX_PS2X_RUNTIME}/src/lib/gs/gs_frontend.cpp")
    message(FATAL_ERROR
        "ps2xRuntime GS sources not found under ${DQ8_GFX_PS2X_RUNTIME}. "
        "Run: git submodule update --init --recursive")
endif()

# ---------------------------------------------------------------------------
# dq8_gfx_gs -- backend-neutral GS support: local memory, swizzled pixel
# access, page tracking and the transfer engine. No graphics API here, so it
# can be unit-tested against GSCpuBackend with no device present.
# ---------------------------------------------------------------------------
set(DQ8_GFX_GS_SOURCES
    gs/gs_vram.cpp
    gs/gs_transfer.cpp
    gs/gs_state.cpp
    gs/gs_sprite_map.cpp
    gs/gs_video_detect.cpp
    gs/gs_button_icons.cpp
    gs/gs_hd_font.cpp
    gs/gs_hd_hud.cpp
    gs/gs_texture_pack.cpp
)
# GsVram's pixel accessors are backed by ps2xRuntime's swizzle tables. In the
# standalone dump-harness build nothing else compiles them, so they come in
# here; in the main build ps2_runtime already provides them and compiling them
# again would duplicate every GSMem symbol at the final link.
if(NOT TARGET ps2_runtime)
    list(APPEND DQ8_GFX_GS_SOURCES
        "${DQ8_GFX_PS2X_RUNTIME}/src/lib/gs/ps2_gs_memory.cpp")
endif()

# Linux has no %SystemRoot%\Fonts, so the HD text and HUD fall back to two
# Liberation fonts (SIL OFL 1.1, see thirdparty/liberation-fonts), compiled in
# here. DQ8_HD_EMBEDDED_FONTS switches that fallback on in gs_hd_font.cpp.
set(DQ8_GFX_GS_BUNDLED_FONTS OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(DQ8_GFX_FONT_DIR "${DQ8_GFX_ROOT}/thirdparty/liberation-fonts")
    set(DQ8_GFX_FONT_SERIF_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/hd_font_serif_bold.cpp")
    set(DQ8_GFX_FONT_SANS_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/hd_font_sans_bold.cpp")
    add_custom_command(
        OUTPUT "${DQ8_GFX_FONT_SERIF_SOURCE}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${DQ8_GFX_FONT_DIR}/LiberationSerif-Bold.ttf"
                "-DOUTPUT=${DQ8_GFX_FONT_SERIF_SOURCE}" -DSYMBOL=kHdFontSerifBoldData
                -P "${DQ8_GFX_ROOT}/cmake/Dq8EmbedBinary.cmake"
        DEPENDS "${DQ8_GFX_FONT_DIR}/LiberationSerif-Bold.ttf"
                "${DQ8_GFX_ROOT}/cmake/Dq8EmbedBinary.cmake"
        COMMENT "Embedding Liberation Serif Bold"
        VERBATIM)
    add_custom_command(
        OUTPUT "${DQ8_GFX_FONT_SANS_SOURCE}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${DQ8_GFX_FONT_DIR}/LiberationSans-Bold.ttf"
                "-DOUTPUT=${DQ8_GFX_FONT_SANS_SOURCE}" -DSYMBOL=kHdFontSansBoldData
                -P "${DQ8_GFX_ROOT}/cmake/Dq8EmbedBinary.cmake"
        DEPENDS "${DQ8_GFX_FONT_DIR}/LiberationSans-Bold.ttf"
                "${DQ8_GFX_ROOT}/cmake/Dq8EmbedBinary.cmake"
        COMMENT "Embedding Liberation Sans Bold"
        VERBATIM)
    list(APPEND DQ8_GFX_GS_SOURCES "${DQ8_GFX_FONT_SERIF_SOURCE}" "${DQ8_GFX_FONT_SANS_SOURCE}")
    set(DQ8_GFX_GS_BUNDLED_FONTS ON)
endif()

add_library(dq8_gfx_gs STATIC ${DQ8_GFX_GS_SOURCES})
target_link_libraries(dq8_gfx_gs PUBLIC dq8_host_simd)
if(DQ8_GFX_GS_BUNDLED_FONTS)
    target_compile_definitions(dq8_gfx_gs PRIVATE DQ8_HD_EMBEDDED_FONTS=1)
endif()
if(MSVC AND DQ8_HOST_OPTIMIZATIONS)
    target_compile_options(dq8_gfx_gs PRIVATE
        $<$<CONFIG:Release>:/Oi /Gy /Gw /GF /Zc:inline /fp:fast /arch:AVX2 /GS- /Qspectre->)
endif()

target_include_directories(dq8_gfx_gs PUBLIC "${DQ8_GFX_ROOT}/src")
# Private to the GS library: gs_hd_font.cpp rasterises with Dear ImGui's copy
# of stb_truetype. The check mirrors src/ui/CMakeLists.txt. The implementation
# is compiled into that file with STBTT_STATIC, so no symbol is exported.
set(DQ8_GFX_STB_DIR "${DQ8_GFX_ROOT}/thirdparty/imgui")
if(NOT EXISTS "${DQ8_GFX_STB_DIR}/imstb_truetype.h")
    message(FATAL_ERROR
        "Dear ImGui's imstb_truetype.h not found under ${DQ8_GFX_STB_DIR}. "
        "Run: git submodule update --init thirdparty/imgui")
endif()
target_include_directories(dq8_gfx_gs PRIVATE "${DQ8_GFX_STB_DIR}")

target_include_directories(dq8_gfx_gs SYSTEM PUBLIC
    "${DQ8_GFX_PS2X_RUNTIME}/include"
    "${DQ8_GFX_PS2X_RUNTIME}/include/runtime"
)
if(NOT TARGET ps2_runtime)
    set_source_files_properties(
        "${DQ8_GFX_PS2X_RUNTIME}/src/lib/gs/ps2_gs_memory.cpp"
        PROPERTIES COMPILE_OPTIONS "-w")
endif()

# ---------------------------------------------------------------------------
# dq8_gfx_sdlgpu -- the SDL3 GPU backend. Optional: without SDL3 the rest of
# the graphics tree, including the dump harness and the software backend,
# still builds.
# ---------------------------------------------------------------------------
option(DQ8_GFX_ENABLE_SDLGPU "Build the SDL3 GPU hardware GS backend" ON)

set(DQ8_GFX_SDL_TARGET "")
if(DQ8_GFX_ENABLE_SDLGPU)
    find_package(SDL3 3.2 CONFIG QUIET)
    if(TARGET SDL3::SDL3)
        set(DQ8_GFX_SDL_TARGET SDL3::SDL3)
    else()
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(DQ8_GFX_SDL3 QUIET IMPORTED_TARGET sdl3>=3.2)
            if(TARGET PkgConfig::DQ8_GFX_SDL3)
                set(DQ8_GFX_SDL_TARGET PkgConfig::DQ8_GFX_SDL3)
            endif()
        endif()
    endif()
endif()

if(DQ8_GFX_SDL_TARGET)
    include("${DQ8_GFX_ROOT}/cmake/Dq8Shaders.cmake")

    add_library(dq8_gfx_sdlgpu STATIC
        backends/sdlgpu/sdlgpu_backend.cpp
        backends/sdlgpu/sdlgpu_crt.cpp
        backends/sdlgpu/sdlgpu_device.cpp
        backends/sdlgpu/sdlgpu_display.cpp
        backends/sdlgpu/sdlgpu_input.cpp
        backends/sdlgpu/sdlgpu_scalefx.cpp
        backends/sdlgpu/sdlgpu_hdfont.cpp
        backends/sdlgpu/sdlgpu_hdicons.cpp
        backends/sdlgpu/sdlgpu_texpack.cpp
        backends/sdlgpu/sdlgpu_targets.cpp
        backends/sdlgpu/sdlgpu_textures.cpp
        backends/sdlgpu/sdlgpu_video.cpp
        backends/sdlgpu/sdlgpu_window_icon.cpp
    )
    target_link_libraries(dq8_gfx_sdlgpu PUBLIC dq8_gfx_gs ${DQ8_GFX_SDL_TARGET})
    if(MSVC AND DQ8_HOST_OPTIMIZATIONS)
        target_compile_options(dq8_gfx_sdlgpu PRIVATE
            $<$<CONFIG:Release>:/Oi /Gy /Gw /GF /Zc:inline /fp:fast /arch:AVX2 /GS- /Qspectre->)
    endif()
    include("${DQ8_GFX_ROOT}/cmake/Dq8Icon.cmake")
    dq8_embed_window_icon(dq8_gfx_sdlgpu)

    dq8_add_shader(dq8_gfx_sdlgpu
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_draw.vert"
        STAGE vert SYMBOL kGsDrawVertSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_draw.frag"
        STAGE frag SYMBOL kGsDrawFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu SMOOTH_2D
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_draw.frag"
        STAGE frag SYMBOL kGsDrawSmooth2dFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu ANISOTROPIC
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_draw.frag"
        STAGE frag SYMBOL kGsDrawAnisoFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_reinterpret.vert"
        STAGE vert SYMBOL kGsReinterpretVertSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_reinterpret.frag"
        STAGE frag SYMBOL kGsReinterpretFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_display.frag"
        STAGE frag SYMBOL kGsDisplayFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_resample.frag"
        STAGE frag SYMBOL kGsResampleFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_video.frag"
        STAGE frag SYMBOL kGsVideoFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_video_restore.frag"
        STAGE frag SYMBOL kGsVideoRestoreFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_video_upscale.frag"
        STAGE frag SYMBOL kGsVideoUpscaleFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_index8.frag"
        STAGE frag SYMBOL kGsIndex8FragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_index4.frag"
        STAGE frag SYMBOL kGsIndex4FragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_local_copy.frag"
        STAGE frag SYMBOL kGsLocalCopyFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_feedback_blur.frag"
        STAGE frag SYMBOL kGsFeedbackBlurFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_scalefx.frag"
        STAGE frag SYMBOL kGsScaleFxFragSpirv)
    # The CRT filters share crt_common.glsl, which DEPENDS makes rebuild them.
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/crt_common.glsl"
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_crt_scanlines.frag"
        STAGE frag SYMBOL kGsCrtScanlinesFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/crt_common.glsl"
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_crt_blur.frag"
        STAGE frag SYMBOL kGsCrtBlurFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/crt_common.glsl"
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_crt_mattias.frag"
        STAGE frag SYMBOL kGsCrtMattiasFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/crt_common.glsl"
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_crt_hyllian.frag"
        STAGE frag SYMBOL kGsCrtHyllianFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/crt_common.glsl"
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_crt_newpixie.frag"
        STAGE frag SYMBOL kGsCrtNewPixieFragSpirv)
    dq8_add_shader(dq8_gfx_sdlgpu MSL_DECORATION_BINDING
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/crt_common.glsl"
        SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_crt_consumer.frag"
        STAGE frag SYMBOL kGsCrtConsumerFragSpirv)
    if(APPLE)
        dq8_add_shader(dq8_gfx_sdlgpu FRAMEBUFFER_FETCH
            SOURCE "${CMAKE_CURRENT_LIST_DIR}/backends/sdlgpu/shaders/gs_draw.frag"
            STAGE frag SYMBOL kGsDrawFetchSpirv)
    endif()

    message(STATUS "dq8 gfx: SDL3 GPU backend enabled")
elseif(DQ8_GFX_ENABLE_SDLGPU)
    message(STATUS "dq8 gfx: SDL3 >= 3.2 not found -- hardware backend disabled")
endif()
# The menu (src/ui) links the same SDL.
set(DQ8_GFX_SDL_TARGET "${DQ8_GFX_SDL_TARGET}" PARENT_SCOPE)
