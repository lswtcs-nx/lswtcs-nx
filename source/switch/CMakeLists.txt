# Nintendo Switch build (devkitA64 + libnx). Configure from the devkitPro MSYS2 shell:
#   /c/devkitPro/msys2/usr/bin/bash.exe -lc 'cd <repo>/switch && \
#       aarch64-none-elf-cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release && ninja -C build'
# (or switch/build.sh). Output: build/lswtcs.nro.
#
# Recompiled game code + the PC runtime (unchanged sources, Win32 subset from include/win32 +
# source/win32_switch.cpp) + Switch platform layer + OpenGL backend (M3 stage 1, gl_backend.cpp:
# clear + shader compile check) + null audio backend.
# Game data lives in sdmc:/lswtcs: the files of the disc (default.xex, game.DAT, game1.DAT, Movies/, audio/), plus env.txt
# for testers. Older cards with image.bin, pristine.bin and xex_header.bin instead of default.xex still load.
cmake_minimum_required(VERSION 3.20)
project(LSWTCSSwitch C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(LSW_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(RECOMP_OUTPUT "${LSW_ROOT}/Convert 360/LSWTCS/output" CACHE PATH "Generated guest code (output, or a copy from tools/make_nonvolatile_output.py)")

set(LSW_ARCH_FLAGS -march=armv8-a+crc+crypto -mtune=cortex-a57)
# SHELL: keeps each "-include <file>" pair together (CMake de-duplicates repeated options).
set(LSW_COMPAT "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/lsw_switch_compat.h")
set(LSW_WIN32 "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/win32/windows.h")

# ---- recompiled game code ------------------------------------------------------------------
# Hand-made unity batches (20 files by default). CMake's own UNITY_BUILD / precompiled headers write
# ABSOLUTE paths into generated sources; under devkitPro's MSYS2 cmake those are /home/... paths the
# native compiler cannot open. Relative #includes resolve identically in both path worlds.
file(GLOB GAME_SOURCES "${RECOMP_OUTPUT}/*.cpp")
list(SORT GAME_SOURCES)
set(LSW_GAME_UNITY_BATCH_SIZE 20 CACHE STRING "Generated game files per compiler batch")
if(NOT LSW_GAME_UNITY_BATCH_SIZE MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "LSW_GAME_UNITY_BATCH_SIZE must be a positive integer")
endif()
set(UNITY_DIR "${CMAKE_CURRENT_BINARY_DIR}/unity")
set(UNITY_SOURCES "")
set(_u 0)
set(_head "")
# LSW_GAME_INLINE (tools/make_game_units.py): units from game_units.txt, grouped along hot guest calls, and guest calls that GCC
# may inline within a unit (lsw_guest_linkage.h, -fno-semantic-interposition below). Files the list does not name, such as
# ppc_func_mapping.cpp, go into the ordinary batches after it.
# Run 64: no gain. Main-thread CPU per guest call 161 ns against 156-158 in runs 62-63 (cross-session spread about 3 %), the same
# top functions at the same shares: the time is inside large guest functions, not in calls. Off by default; the tooling stays.
option(LSW_GAME_INLINE "Group game units along hot calls and let guest calls inline" OFF)
set(GAME_UNITS_FILE "${CMAKE_CURRENT_SOURCE_DIR}/game_units.txt")
if(LSW_GAME_INLINE AND EXISTS "${GAME_UNITS_FILE}")
    file(RELATIVE_PATH _shared "${UNITY_DIR}" "${RECOMP_OUTPUT}/ppc_recomp_shared.h")
    file(RELATIVE_PATH _linkage "${UNITY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include/lsw_guest_linkage.h")
    set(_head "#include \"${_shared}\"\n#include \"${_linkage}\"\n")
    file(STRINGS "${GAME_UNITS_FILE}" _lines REGEX "^[0-9]")
    foreach(_line IN LISTS _lines)
        string(REPLACE " " ";" _nums "${_line}")
        set(_batch "${_head}")
        foreach(_k IN LISTS _nums)
            if(DEFINED _listed_${_k} OR NOT EXISTS "${RECOMP_OUTPUT}/ppc_recomp.${_k}.cpp")
                message(FATAL_ERROR "game_units.txt: ppc_recomp.${_k}.cpp is listed twice or missing; run tools/make_game_units.py")
            endif()
            set(_listed_${_k} 1)
            file(RELATIVE_PATH rel "${UNITY_DIR}" "${RECOMP_OUTPUT}/ppc_recomp.${_k}.cpp")
            string(APPEND _batch "#include \"${rel}\"\n")
        endforeach()
        file(CONFIGURE OUTPUT "${UNITY_DIR}/game_${_u}.cpp" CONTENT "${_batch}" @ONLY)
        list(APPEND UNITY_SOURCES "${UNITY_DIR}/game_${_u}.cpp")
        math(EXPR _u "${_u} + 1")
    endforeach()
    set(_rest "")
    foreach(src IN LISTS GAME_SOURCES)
        if(src MATCHES "/ppc_recomp\\.([0-9]+)\\.cpp$")
            if(DEFINED _listed_${CMAKE_MATCH_1})   # its own if: ${CMAKE_MATCH_1} expands before MATCHES runs
                continue()
            endif()
        endif()
        list(APPEND _rest "${src}")
    endforeach()
    set(GAME_SOURCES ${_rest})
endif()
set(_batch "${_head}")
set(_n 0)
foreach(src IN LISTS GAME_SOURCES)
    file(RELATIVE_PATH rel "${UNITY_DIR}" "${src}")
    string(APPEND _batch "#include \"${rel}\"\n")
    math(EXPR _n "${_n} + 1")
    if(_n EQUAL LSW_GAME_UNITY_BATCH_SIZE)
        file(CONFIGURE OUTPUT "${UNITY_DIR}/game_${_u}.cpp" CONTENT "${_batch}" @ONLY)
        list(APPEND UNITY_SOURCES "${UNITY_DIR}/game_${_u}.cpp")
        set(_batch "${_head}")
        set(_n 0)
        math(EXPR _u "${_u} + 1")
    endif()
endforeach()
if(_n GREATER 0)
    file(CONFIGURE OUTPUT "${UNITY_DIR}/game_${_u}.cpp" CONTENT "${_batch}" @ONLY)
    list(APPEND UNITY_SOURCES "${UNITY_DIR}/game_${_u}.cpp")
endif()
# log92: game code at -O3 (sa2-nx compiles its recompiled code at -O3; -O2 before). OFF = -O2 again.
option(LSW_GAME_O3 "Compile the generated game code at -O3" ON)
if(LSW_GAME_O3)
    set(LSW_GAME_OPT -O3)
else()
    set(LSW_GAME_OPT -O2)
endif()
add_library(GameCode OBJECT ${UNITY_SOURCES})
target_include_directories(GameCode PRIVATE
    "${RECOMP_OUTPUT}" "${LSW_ROOT}/LSWTCSRuntime/include" "${LSW_ROOT}/simde/simde")
option(LSW_GAME_PCH "Precompile shared game headers using include search paths" OFF)
set(LSW_GAME_COMPAT ${LSW_COMPAT})
if(LSW_GAME_PCH)
    # Angle-bracket entries avoid MSYS absolute paths inside cmake_pch.hxx.
    # Include compatibility declarations inside the PCH, before game headers.
    target_include_directories(GameCode PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_precompile_headers(GameCode PRIVATE <lsw_switch_compat.h> <ppc_recomp_shared.h>)
    set(LSW_GAME_COMPAT "")
endif()
target_compile_options(GameCode PRIVATE
    # -g1 (line tables only): full -g on 20-file unity units costs GCC several GB each.
    ${LSW_ARCH_FLAGS} ${LSW_GAME_COMPAT} ${LSW_GAME_OPT} -g1 -w -fno-exceptions -fno-rtti
    -ffunction-sections -fdata-sections)
if(LSW_GAME_INLINE AND EXISTS "${GAME_UNITS_FILE}")
    # Under -fPIC GCC treats every global function as replaceable and inlines none of them; nothing replaces symbols in the
    # static NRO. Small guest functions (accessors, wrappers) get the -O3 size limit for automatic inlining.
    target_compile_options(GameCode PRIVATE -fno-semantic-interposition --param=max-inline-insns-auto=30)
endif()
# log77 A/B: guest loads and stores without volatile, with a compiler barrier at every loop header and guest fence
# (tools/make_nonvolatile_output.py makes the copy RECOMP_OUTPUT must point at). Game code only: the runtime includes the same
# ppc_context.h and keeps volatile for its host loops over guest memory. Technique from mk9-nx / masseffect-nx (no code).
option(LSW_GUEST_NONVOLATILE "Guest loads/stores without volatile (RECOMP_OUTPUT from tools/make_nonvolatile_output.py)" OFF)
if(LSW_GUEST_NONVOLATILE)
    file(READ "${RECOMP_OUTPUT}/ppc_context.h" _ctx)
    string(FIND "${_ctx}" "LSW_GUEST_BARRIER" _has_barrier)
    if(_has_barrier EQUAL -1)
        message(FATAL_ERROR "LSW_GUEST_NONVOLATILE needs RECOMP_OUTPUT made by tools/make_nonvolatile_output.py")
    endif()
    target_compile_definitions(GameCode PRIVATE LSW_GUEST_NONVOLATILE=1)
    # log96: without volatile, GCC's type-based aliasing let a 32-bit store and a 16- or 64-bit load of the same guest address
    # pass each other (run 78: the camera drifting, audio pitch). The runtime has always been built this way.
    target_compile_options(GameCode PRIVATE -fno-strict-aliasing)
endif()

# ---- XMA audio decoding: FFmpeg subset (aarch64 files instead of x86) + Xenia XmaContextNew ----
set(XENIA_ROOT "${LSW_ROOT}/xenia-canary")
set(FFMPEG_ROOT "${XENIA_ROOT}/third_party/FFmpeg")
set(FFMPEG_CFG  "${XENIA_ROOT}/third_party/ffmpeg-xenia")
include("${LSW_ROOT}/LSWTCSRuntime/ffmpeg_sources.cmake")
list(FILTER FFMPEG_LIBAVUTIL_SOURCES EXCLUDE REGEX "/x86/")
list(FILTER FFMPEG_LIBAVCODEC_SOURCES EXCLUDE REGEX "/x86/")
# From xenia-canary/third_party/ffmpeg-xenia/lib*/premake5.lua (Android-ARM64 lists); files
# missing from this FFmpeg revision are skipped.
foreach(f libavutil/aarch64/cpu.c libavutil/aarch64/float_dsp_init.c libavutil/aarch64/tx_float_init.c
          libavutil/aarch64/float_dsp_neon.S libavutil/aarch64/tx_float_neon.S)
    if(EXISTS "${FFMPEG_ROOT}/${f}")
        list(APPEND FFMPEG_LIBAVUTIL_SOURCES "${FFMPEG_ROOT}/${f}")
    endif()
endforeach()
foreach(f libavcodec/aarch64/idctdsp_init_aarch64.c libavcodec/aarch64/mpegaudiodsp_init.c
          libavcodec/aarch64/fft_neon.S libavcodec/aarch64/simple_idct_neon.S
          libavcodec/aarch64/mdct_neon.S libavcodec/aarch64/mpegaudiodsp_neon.S)
    if(EXISTS "${FFMPEG_ROOT}/${f}")
        list(APPEND FFMPEG_LIBAVCODEC_SOURCES "${FFMPEG_ROOT}/${f}")
    endif()
endforeach()
# log129: the WMV3/VC-1 decoder for the movies (kernel_stubs.cpp, LSWTCS_MOVIEFF). The files FFmpeg 8's configure
# adds for "--disable-everything --enable-decoder=wmv3,vc1" on aarch64; components in include/ffmpeg/config.h.
foreach(f vc1.c vc1_block.c vc1_loopfilter.c vc1_mc.c vc1_pred.c vc1data.c vc1dec.c vc1dsp.c msmpeg4_vc1_data.c
          intrax8.c intrax8dsp.c wmv2data.c wmv2dsp.c blockdsp.c error_resilience.c mpeg_er.c h264chroma.c h264qpel.c
          hpeldsp.c qpeldsp.c me_cmp.c videodsp.c startcode.c mpeg12framerate.c mpegpicture.c mpegutils.c mpegvideo.c
          mpegvideo_dec.c mpegvideo_motion.c mpegvideo_unquantize.c mpegvideodata.c rl.c to_upper4.c
          neon/mpegvideo.c
          aarch64/vc1dsp_init_aarch64.c aarch64/vc1dsp_neon.S aarch64/h264chroma_init_aarch64.c aarch64/h264cmc_neon.S
          aarch64/h264qpel_init_aarch64.c aarch64/h264qpel_neon.S aarch64/hpeldsp_init_aarch64.c aarch64/hpeldsp_neon.S
          aarch64/idctdsp_neon.S aarch64/me_cmp_init_aarch64.c aarch64/me_cmp_neon.S aarch64/videodsp.S
          aarch64/videodsp_init.c)
    if(NOT EXISTS "${FFMPEG_ROOT}/libavcodec/${f}")
        message(FATAL_ERROR "FFmpeg file missing for the movie decoder: libavcodec/${f}")
    endif()
    list(APPEND FFMPEG_LIBAVCODEC_SOURCES "${FFMPEG_ROOT}/libavcodec/${f}")
endforeach()
list(REMOVE_DUPLICATES FFMPEG_LIBAVCODEC_SOURCES)
# FFmpeg's asserts print __FILE__, so the NRO carried the build machine's absolute paths (log109). Map the source root to
# "source/" in both spellings the compiler may see under MSYS2 (/c/... and C:/...). tools/make_release.py refuses an NRO
# that still has the repository's absolute path.
string(REGEX REPLACE "^/([a-zA-Z])/" "\\1:/" LSW_ROOT_WIN "${LSW_ROOT}")
set(LSW_PREFIX_MAP "-ffile-prefix-map=${LSW_ROOT}/=source/" "-ffile-prefix-map=${LSW_ROOT_WIN}/=source/")
foreach(lib avutil avcodec)
    string(TOUPPER ${lib} U)
    add_library(lsw_${lib} STATIC ${FFMPEG_LIB${U}_SOURCES})
    target_include_directories(lsw_${lib} PRIVATE include/ffmpeg "${FFMPEG_CFG}" "${FFMPEG_ROOT}")
    target_compile_definitions(lsw_${lib} PRIVATE HAVE_AV_CONFIG_H BUILDING_${lib} _USE_MATH_DEFINES)
    target_compile_options(lsw_${lib} PRIVATE ${LSW_ARCH_FLAGS} -O2 -w $<$<COMPILE_LANGUAGE:C>:-std=gnu11>
        $<$<COMPILE_LANGUAGE:C>:-Wno-incompatible-pointer-types>   # GCC 15 makes these errors; clang warns
        ${LSW_PREFIX_MAP})
endforeach()
target_include_directories(lsw_avcodec PRIVATE "${FFMPEG_ROOT}/libavcodec")
# log129: the runtime's bridge to FFmpeg's WMV3/VC-1 decoder (the game's movies).
add_library(lsw_movie STATIC source/lsw_movie_vc1.c)
target_include_directories(lsw_movie PRIVATE include/ffmpeg "${FFMPEG_CFG}" "${FFMPEG_ROOT}")
target_compile_options(lsw_movie PRIVATE ${LSW_ARCH_FLAGS} -O2 -std=gnu11 ${LSW_PREFIX_MAP})

# Xenia sources see the Switch as Linux (XE_PLATFORM_LINUX); the two Linux syscalls they use
# (futex, gettid) come from source/linux_shim.cpp, Win32 events from the win32 shim.
add_library(lsw_xma STATIC
    "${LSW_ROOT}/LSWTCSRuntime/xma/lsw_xma.cc"
    "${XENIA_ROOT}/src/xenia/apu/xma_context.cc" "${XENIA_ROOT}/src/xenia/apu/xma_context_new.cc"
    "${XENIA_ROOT}/src/xenia/base/bit_stream.cc" "${XENIA_ROOT}/src/xenia/base/ring_buffer.cc"
    "${XENIA_ROOT}/src/xenia/base/mutex.cc" "${XENIA_ROOT}/src/xenia/base/memory.cc"
    "${XENIA_ROOT}/src/xenia/base/cvar.cc" source/xe_stubs.cc)
target_include_directories(lsw_xma PRIVATE
    include/linuxshim include/win32 "${LSW_ROOT}/LSWTCSRuntime/xma/shim"
    "${XENIA_ROOT}/src" "${XENIA_ROOT}" "${XENIA_ROOT}/third_party/fmt/include" "${XENIA_ROOT}/third_party"
    "${FFMPEG_CFG}" "${FFMPEG_ROOT}"
    "${RECOMP_OUTPUT}" "${LSW_ROOT}/LSWTCSRuntime/include" "${LSW_ROOT}/simde/simde")
target_compile_definitions(lsw_xma PRIVATE NDEBUG FMT_HEADER_ONLY __gnu_linux__)
target_compile_options(lsw_xma PRIVATE ${LSW_ARCH_FLAGS} ${LSW_COMPAT} ${LSW_WIN32} -O2 -g -w)

# ---- OpenGL shader path (M3): Xenos ucode -> Xenia SpirvShaderTranslator -> SPIR-V -> SPIRV-Cross
# -> GLSL 4.30, compiled at run time by switch-mesa. SPIRV-Cross: checkout at ../SPIRV-Cross pinned by
# patches/SPIRV-Cross.base; glslang: xenia-canary's third_party/glslang submodule (SpvBuilder only).
# xenia/ui/vulkan/vulkan_device.h comes from include/spirvshim (no Vulkan device on this path).
# PC check of the same chain: tools/spirv_glsl_test.sh.
set(XG "${XENIA_ROOT}/src/xenia/gpu")
set(GLSLANG "${XENIA_ROOT}/third_party/glslang")
set(SPIRV_CROSS "${LSW_ROOT}/SPIRV-Cross")
add_library(lsw_spirv STATIC
    "${XG}/spirv_shader_translator.cc" "${XG}/spirv_shader_translator_alu.cc"
    "${XG}/spirv_shader_translator_fetch.cc" "${XG}/spirv_shader_translator_memexport.cc"
    "${XG}/spirv_shader_translator_rb.cc" "${XG}/spirv_shader.cc" "${XG}/spirv_builder.cc"
    "${XG}/shader.cc" "${XG}/shader_translator.cc" "${XG}/shader_translator_disasm.cc" "${XG}/ucode.cc"
    "${XG}/xenos.cc" "${XG}/gpu_flags.cc" "${XG}/draw_util.cc" "${XG}/texture_info.cc"
    "${XG}/texture_info_formats.cc" "${XG}/texture_util.cc" "${XG}/texture_extent.cc"
    "${XG}/register_file.cc" "${XG}/registers.cc" "${XENIA_ROOT}/src/xenia/ui/graphics_util.cc"
    "${XENIA_ROOT}/src/xenia/base/string_buffer.cc" "${XENIA_ROOT}/src/xenia/base/string.cc"
    "${XENIA_ROOT}/src/xenia/base/utf8.cc"
    "${GLSLANG}/SPIRV/SpvBuilder.cpp" "${GLSLANG}/SPIRV/InReadableOrder.cpp"
    "${GLSLANG}/SPIRV/SpvPostProcess.cpp" "${GLSLANG}/SPIRV/Logger.cpp"
    "${SPIRV_CROSS}/spirv_cross.cpp" "${SPIRV_CROSS}/spirv_parser.cpp"
    "${SPIRV_CROSS}/spirv_cross_parsed_ir.cpp" "${SPIRV_CROSS}/spirv_cfg.cpp" "${SPIRV_CROSS}/spirv_glsl.cpp"
    "${LSW_ROOT}/LSWTCSRuntime/xenos_dxbc/lsw_gpu_texture.cc"
    source/lsw_spirv_glsl.cc source/xe_gpu_stubs.cc source/gl_bridge.cc source/gl_xlate_cache.cc
    source/gl_geometry.cc)
# gl_geometry.cc: Xenia's Vulkan geometry-shader generator body, extracted at configure time.
set(LSW_GEN "${CMAKE_CURRENT_BINARY_DIR}/gen")
set(XE_GS_SRC "${XG}/vulkan/vulkan_pipeline_cache.cc")
set(XE_GS_OUT "${LSW_GEN}/xe_geometry_shader_body.inc")
include(tools/extract_gs_body.cmake)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${XE_GS_SRC}")
target_include_directories(lsw_spirv PRIVATE
    include include/spirvshim include/linuxshim include/win32
    "${XENIA_ROOT}/src" "${XENIA_ROOT}" "${XENIA_ROOT}/third_party/fmt/include" "${XENIA_ROOT}/third_party"
    "${GLSLANG}" "${SPIRV_CROSS}" "${LSW_ROOT}/LSWTCSRuntime/include" "${LSW_GEN}")
target_compile_definitions(lsw_spirv PRIVATE NDEBUG FMT_HEADER_ONLY __gnu_linux__)
target_compile_options(lsw_spirv PRIVATE ${LSW_ARCH_FLAGS} ${LSW_COMPAT} -O2 -g -w)
# log122: the translation cache's identity is a hash of what decides a translation (tools/xlate_identity.cmake), not the
# NRO's build ID: the translator library's sources, the headers they read, the compile options, and the patches.
get_target_property(LSW_XLATE_SOURCES lsw_spirv SOURCES)
set(LSW_XLATE_INPUTS "")
foreach(src IN LISTS LSW_XLATE_SOURCES)
  if(IS_ABSOLUTE "${src}")
    list(APPEND LSW_XLATE_INPUTS "${src}")
  else()
    list(APPEND LSW_XLATE_INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/${src}")
  endif()
endforeach()
file(GLOB LSW_XLATE_HEADERS "${XG}/*.h" "${XENIA_ROOT}/src/xenia/base/*.h" "${SPIRV_CROSS}/*.hpp" "${GLSLANG}/SPIRV/*.h"
     "${CMAKE_CURRENT_SOURCE_DIR}/include/lsw_glsl_fold.h" "${CMAKE_CURRENT_SOURCE_DIR}/include/lsw_spirv_glsl.h"
     "${CMAKE_CURRENT_SOURCE_DIR}/include/lsw_gl_shader.h" "${CMAKE_CURRENT_SOURCE_DIR}/include/lsw_xlate_cache.h"
     "${LSW_ROOT}/LSWTCSRuntime/include/lsw_gpu_bridge.h" "${LSW_ROOT}/patches/xenia-canary.patch")
list(APPEND LSW_XLATE_INPUTS ${LSW_XLATE_HEADERS})
list(FILTER LSW_XLATE_INPUTS EXCLUDE REGEX "lsw_xlate_identity")
file(WRITE "${LSW_GEN}/xlate_identity_inputs.txt" "")
foreach(f IN LISTS LSW_XLATE_INPUTS)
  file(APPEND "${LSW_GEN}/xlate_identity_inputs.txt" "${f}\n")
endforeach()
file(APPEND "${LSW_GEN}/xlate_identity_inputs.txt" "options: ${LSW_ARCH_FLAGS} ${LSW_COMPAT} -O2\n")
add_custom_command(
    OUTPUT "${LSW_GEN}/lsw_xlate_identity.h"
    COMMAND ${CMAKE_COMMAND} -DLIST=${LSW_GEN}/xlate_identity_inputs.txt -DOUT=${LSW_GEN}/lsw_xlate_identity.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/xlate_identity.cmake
    DEPENDS ${LSW_XLATE_INPUTS} ${CMAKE_CURRENT_SOURCE_DIR}/tools/xlate_identity.cmake
    COMMENT "translation cache identity")
target_sources(lsw_spirv PRIVATE "${LSW_GEN}/lsw_xlate_identity.h")
set_source_files_properties(source/gl_xlate_cache.cc PROPERTIES OBJECT_DEPENDS "${LSW_GEN}/lsw_xlate_identity.h")

# ---- runtime ------------------------------------------------------------------------------
option(LSW_DEKO_BACKEND "Use the live native Deko renderer" OFF)
if(LSW_DEKO_BACKEND)
    set(LSW_RENDERER_SOURCES source/deko_backend.cpp source/deko_resources.cpp)
else()
    set(LSW_RENDERER_SOURCES source/gl_backend.cpp source/mesa_shim.cpp source/bo_check.cpp source/sd_pack.cpp source/sd_io.cpp)
endif()
if(LSW_DEKO_BACKEND)
    # Reuse Xenia's interpreter in isolation; it reads through checked snapshots.
    add_library(lsw_deko_extent STATIC "${XG}/shader_interpreter.cc" "${XG}/ucode.cc" source/deko_draw_extent.cpp)
    target_include_directories(lsw_deko_extent PRIVATE include "${LSW_ROOT}/LSWTCSRuntime/include"
        "${LSW_ROOT}/LSWTCSRuntime/xenos/shim" "${XENIA_ROOT}/src" "${XENIA_ROOT}"
        "${XENIA_ROOT}/third_party/fmt/include")
    target_compile_definitions(lsw_deko_extent PRIVATE NDEBUG FMT_HEADER_ONLY __gnu_linux__ xe=lswdkextent LSW_XENIA_SNAPSHOT_READS=1)
    target_compile_options(lsw_deko_extent PRIVATE ${LSW_ARCH_FLAGS} ${LSW_COMPAT} -O2 -g -w -fno-strict-aliasing)
endif()
# log107: profiles/player.env is built in (generated/lsw_player_env.h), so a player needs no env.txt; an env.txt on the card
# replaces it whole (platform_switch.cpp, load_env_file). The header changes only when the profile does.
set(LSW_PLAYER_ENV "${LSW_ROOT}/../profiles/player.env")
file(READ "${LSW_PLAYER_ENV}" LSW_PLAYER_ENV_TEXT)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/lsw_player_env.h.tmp"
    "// Generated by CMakeLists.txt from profiles/player.env. Do not edit.\n#pragma once\n"
    "static const char kLswPlayerEnv[] = R\"LSWENV(${LSW_PLAYER_ENV_TEXT})LSWENV\";\n")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/generated/lsw_player_env.h.tmp"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/lsw_player_env.h" COPYONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LSW_PLAYER_ENV}")
set(RT "${LSW_ROOT}/LSWTCSRuntime/source")
add_executable(lswtcs
    "${RT}/main.cpp" "${RT}/kernel_stubs.cpp" "${RT}/lsw_xex_image.cpp" "${RT}/gpu_ringbuf.cpp" "${RT}/native_lz2k.cpp" "${RT}/native_reverb.cpp" "${RT}/native_mixer.cpp" "${RT}/audio_offturn.cpp" "${RT}/one_tile.cpp"
    "${RT}/native_crt.cpp" "${RT}/lsw_net_host.cpp"
    source/platform_switch.cpp source/win32_switch.cpp source/lsw_input_script.cpp source/null_backends.cpp source/linux_shim.cpp
    source/log_async.cpp source/hw_monitor.cpp source/hw_profiler.cpp
    "${RT}/menu_switch.cpp"
    ${LSW_RENDERER_SOURCES} source/audio_switch.cpp source/save_switch.cpp)
# The runtime's main() runs on a 16 MB thread started by platform_switch.cpp.
set_source_files_properties("${RT}/main.cpp" PROPERTIES COMPILE_DEFINITIONS "main=lsw_runtime_main")
target_include_directories(lswtcs PRIVATE
    include/win32 "${RT}" "${RECOMP_OUTPUT}" "${LSW_ROOT}/LSWTCSRuntime/include" "${LSW_ROOT}/simde/simde"
    "${XENIA_ROOT}/third_party/xxhash" include "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(lswtcs PRIVATE LSW_ROOT_DIR="sdmc:/lswtcs" LSW_DATA_DIR="sdmc:/lswtcs")
target_compile_options(lswtcs PRIVATE ${LSW_ARCH_FLAGS} ${LSW_COMPAT} ${LSW_WIN32} -O2 -g -w -fno-strict-aliasing)
# log91 B: game code from an output copy with tune_tcs360_context.py --fold-fast. The runtime includes output/ppc_context.h by a
# fixed path (table form, the same addresses except the unmapped 0xE0000000), so it learns of the fold here: main.cpp then refuses
# the heap bypass and prints the build's line.
file(READ "${RECOMP_OUTPUT}/ppc_context.h" _ctx_fold)
string(FIND "${_ctx_fold}" "#define LSW_ADDR_FOLD_FAST 1" _has_fold)
if(NOT _has_fold EQUAL -1)
    target_compile_definitions(lswtcs PRIVATE LSW_ADDR_FOLD_FAST=1)
endif()
# log93: profile-guided optimisation of the game code and the runtime (build 2 and 3 of the plan in CPU_ROADMAP.md). Method from
# sa2-nx's and renut-nx's docs (no code taken). generate: an instrumented NRO; source/lsw_pgo.cpp streams the counts to the SD
# (sdmc:/lswtcs/pgo), tools/pgo_merge.py turns them into .gcda files in LSW_PGO_DIR. use: the optimised NRO. Generate and use
# must be the SAME build folder (build-pgo): the .gcda names hold the object paths. (-fprofile-prefix-path would need the folder
# with backslashes, as GCC compares Windows paths, which does not survive make.) The counts are game-derived:
# LSW_PGO_DIR is under private/. Changing game or runtime code after the counting session drops the counts of what changed.
# Keep LSW_PGO_DIR short: each .gcda path is the folder + build-pgo's own path + the object's mangled path, and Windows tools
# stop at 260 characters (run 96: under private/pgo/profile, 9 of 657 runtime objects did not fit). tools/pgo_merge.py
# retargets the names in the streams to this folder.
set(LSW_PGO "" CACHE STRING "Profile-guided optimisation: generate, use, or empty")
get_filename_component(_pgo_default "${CMAKE_CURRENT_SOURCE_DIR}/../../private/pp" ABSOLUTE)
set(LSW_PGO_DIR "${_pgo_default}" CACHE PATH "Folder of the .gcda files")
if(LSW_PGO STREQUAL "generate")
    set(_pgo -fprofile-generate=${LSW_PGO_DIR} -fprofile-update=single
        -fno-profile-values -fprofile-info-section=gcov_info)
    target_compile_options(GameCode PRIVATE ${_pgo})
    target_compile_options(lswtcs PRIVATE ${_pgo})
    target_sources(lswtcs PRIVATE source/lsw_pgo.cpp)
    target_compile_definitions(lswtcs PRIVATE LSW_PGO_GENERATE=1)
    target_link_options(lswtcs PRIVATE -fprofile-generate=${LSW_PGO_DIR})
elseif(LSW_PGO STREQUAL "use")
    set(_pgo -fprofile-use=${LSW_PGO_DIR} -fprofile-correction
        -fprofile-partial-training -fno-profile-values -Wmissing-profile -Wno-error=coverage-mismatch)
    # Warnings, not silence: a missing .gcda or a changed function shows in the build output. platform_switch.cpp's main()
    # differs from the instrumented build (the PGO hooks), so its mismatch there is expected.
    target_compile_options(GameCode PRIVATE ${_pgo})
    target_compile_options(lswtcs PRIVATE ${_pgo})
elseif(NOT LSW_PGO STREQUAL "")
    message(FATAL_ERROR "LSW_PGO must be generate, use, or empty")
endif()
# switch-mesa: glad (GL loader), EGL, glapi, nouveau DRM (devkitPro portlibs).
# switch-mesa rebuilt with Mesa's shader disk cache (tools/build_mesa.sh) is preferred when present:
# its libEGL/libglapi come first on the link path; it needs zlib. Else the stock devkitPro package.
set(LSW_MESA_CACHE_LIB "${CMAKE_CURRENT_SOURCE_DIR}/mesa/build/install/opt/devkitpro/portlibs/switch/lib")
# Absolute paths: the devkitPro toolchain file puts the stock portlibs lib dir first on the -L path.
if(EXISTS "${LSW_MESA_CACHE_LIB}/libEGL.a")
    message(STATUS "LSWTCS: linking switch-mesa with shader disk cache from ${LSW_MESA_CACHE_LIB}")
    set(LSW_MESA_LIBS "${LSW_MESA_CACHE_LIB}/libEGL.a" "${LSW_MESA_CACHE_LIB}/libglapi.a" z)
else()
    message(STATUS "LSWTCS: stock switch-mesa (no shader disk cache; run tools/build_mesa.sh)")
    set(LSW_MESA_LIBS EGL glapi)
endif()
target_include_directories(lswtcs PRIVATE "$ENV{DEVKITPRO}/portlibs/switch/include")
target_link_directories(lswtcs PRIVATE "$ENV{DEVKITPRO}/portlibs/switch/lib")
if(LSW_DEKO_BACKEND)
    target_compile_definitions(lswtcs PRIVATE LSW_DEKO_BACKEND=1 LSW_GUEST_MEMORY_TRACKING=1)
    target_compile_definitions(GameCode PRIVATE LSW_GUEST_MEMORY_TRACKING=1)
    target_compile_definitions(lsw_xma PRIVATE LSW_GUEST_MEMORY_TRACKING=1)
    target_link_libraries(lswtcs PRIVATE GameCode lsw_spirv lsw_xma lsw_movie lsw_avcodec lsw_avutil deko3dd)
else()
    target_link_libraries(lswtcs PRIVATE GameCode lsw_spirv lsw_xma lsw_movie lsw_avcodec lsw_avutil glad ${LSW_MESA_LIBS} drm_nouveau)
    if(LSW_GUEST_NONVOLATILE)
        target_compile_definitions(lswtcs PRIVATE LSW_BUILD_GUEST_NV=1)   # the log line only; the runtime stays volatile
    endif()
    target_link_options(lswtcs PRIVATE -Wl,--wrap=nouveau_bo_new -Wl,--wrap=nouveau_bo_name_ref
        -Wl,--wrap=nouveau_bo_ref -Wl,--wrap=nouveau_bo_map -Wl,--wrap=nouveau_bo_wait
        -Wl,--wrap=nvGpuChannelKickoff)   # log81: GPU submit times (bo_check.cpp)
    # From the LOTR port (lotr360-nx builds 270-274): the card traffic per thread and minute (sd_io.cpp, LSWTCS_SDIO=1) and the
    # 256 KB buffer for lsw_nvc0.bin (LSWTCS_NVC0BUF).
    target_link_options(lswtcs PRIVATE -Wl,--wrap=fsFileRead -Wl,--wrap=fsFileWrite -Wl,--wrap=fsFileFlush -Wl,--wrap=fsFsCreateFile
        -Wl,--wrap=fsFsRenameFile -Wl,--wrap=fsFsDeleteFile -Wl,--wrap=fsFsOpenFile
        -Wl,--wrap=fopen)
    if(EXISTS "${LSW_MESA_CACHE_LIB}/libEGL.a")
        # Mesa's GLSL cache entries into one append-only file (sd_pack.cpp, LSWTCS_SDPACK). Stock Mesa has no disk cache.
        target_compile_definitions(lswtcs PRIVATE LSW_MESA_DISK_CACHE_WRAP=1)
        target_link_options(lswtcs PRIVATE -Wl,--wrap=disk_cache_put -Wl,--wrap=disk_cache_get)
    endif()
endif()
target_link_options(lswtcs PRIVATE
    -Wl,--gc-sections
    -Wl,--wrap=pthread_create              # minimum thread stack (platform_switch.cpp)
    -Wl,--wrap=pthread_detach              # libnx cannot detach; std::thread::detach would throw
    -Wl,--wrap=exit -Wl,--wrap=abort       # log the caller (platform_switch.cpp)
    -Wl,--wrap=__cxa_throw                 # log libstdc++ throws (no EH in the runtime)
    -Wl,--wrap=__malloc_lock               # DIAG: malloc lock contention (platform_switch.cpp)
    -Wl,--wrap=thrd_create                 # newlib thrd_success = 4, Mesa expects 0 (platform_switch.cpp)
    -Wl,-Map=lswtcs.map)
# Sampled guest functions together, hottest first (tools/make_hot_order.py). LSW_HOT_ORDER_PGO_NAMES=ON: hot_order_pgo.ld, the same
# list naming PGO's .text.hot.X/.text.unlikely.X too (from lotr360-nx tools/hot_order.py, its build 276); 497 of the 2,042 functions
# are in those sections in build-nvpgo, so hot_order.ld leaves them where they were. OFF by default until a console pass measures it.
option(LSW_HOT_ORDER_PGO_NAMES "Ordering file also names PGO's .text.hot/.text.unlikely sections" OFF)
if(LSW_HOT_ORDER_PGO_NAMES)
    target_link_options(lswtcs PRIVATE -Wl,--section-ordering-file=${CMAKE_CURRENT_SOURCE_DIR}/hot_order_pgo.ld)
else()
    target_link_options(lswtcs PRIVATE -Wl,--section-ordering-file=${CMAKE_CURRENT_SOURCE_DIR}/hot_order.ld)
endif()
# rpmalloc as the process allocator (third_party/rpmalloc/rpmalloc_switch.c): per-thread caches instead
# of newlib's single malloc lock, which serialised parallel shader builds. -DLSW_RPMALLOC=OFF = newlib.
option(LSW_RPMALLOC "Use rpmalloc for malloc/free" ON)
if(LSW_RPMALLOC)
    # Own object library: the runtime target's Win32 shim headers and flags must not reach rpmalloc.
    add_library(lsw_rpmalloc OBJECT third_party/rpmalloc/rpmalloc_switch.c)
    target_include_directories(lsw_rpmalloc PRIVATE third_party/rpmalloc/shim third_party/rpmalloc)
    target_compile_options(lsw_rpmalloc PRIVATE ${LSW_ARCH_FLAGS} -O2 -w)
    if(NOT LSW_DEKO_BACKEND)
        target_compile_definitions(lsw_rpmalloc PRIVATE LSW_BO_CHECK_HOOKS=1)
    endif()
    target_sources(lswtcs PRIVATE $<TARGET_OBJECTS:lsw_rpmalloc>)
    target_link_options(lswtcs PRIVATE
        -Wl,--wrap=_malloc_r -Wl,--wrap=_free_r -Wl,--wrap=_realloc_r -Wl,--wrap=_calloc_r
        -Wl,--wrap=_memalign_r -Wl,--wrap=_malloc_usable_size_r)
endif()

if(LSW_DEKO_BACKEND)
    nx_generate_nacp(lswtcs.nacp NAME "TCS Deko Live" AUTHOR "LSWTCS port" VERSION "0.0.7")
else()
    if(LSW_GUEST_NONVOLATILE)
        set(LSW_NACP_VERSION "0.0.99-log96nv")   # log96: no strict aliasing, barriers on guest memory only
        if(LSW_PGO STREQUAL "generate")
            set(LSW_NACP_VERSION "0.0.99-log97nvg")   # log97: the instrumented NRO of log96's code (wide counts)
        elseif(LSW_PGO STREQUAL "use")
            set(LSW_NACP_VERSION "0.0.99-log148")   # log107: the image from default.xex, built-in player settings, file checks; log108: log text; log109: shader translations saved on the SD card; log110: scripted input and pad recording; log111: [WORK], [CHAIN], waitloads; log112: save copy to and from the SD card; log113: frame-exact input, fixed frame time; log114: shader translation off the guest thread (LSWTCS_GLXLATEASYNC); log115: programs asked for while translations finish (taken out in log116); log116: nvc0 translations kept on the SD card; log117: written in 256 KB blocks; log118: the exece break before the main loop's end (LSWTCS_GLLOOPEND); log119: nvc0 file flushed every 300 replays; log120: pixel outputs without invariant (LSWTCS_GLPSINVARIANT=0); log121: vertex invariance on the position only (LSWTCS_GLVSPOSINV=1); log122: translation cache tied to the translator, not the build; log123: resolve hand-over (LSWTCS_GLHANDOVER=1); log124: hand-over on by default; log125: the ring walker on core 3 (A/B state t); log126: lean walker (A/B state n); log127: title movie decodes (VMX128 constant registers, empty eqv), critical sections block after 20 ms of yields; log128: state n in the built-in player settings; log129: the movies' video through FFmpeg's WMV3 decoder (LSWTCS_MOVIEFF); log130: exited threads stay out of the scheduler (the movie's end), scheduler stall watchdog, texture copies during movies (LSWTCS_TEXSNAP=m); log131: decommitted virtual pages read as zero again (the movie's second play); log132: movie fences wait for the renderer (LSWTCS_MOVIEFENCE), released reservations reused and the virtual heap kept off physical memory (LSWTCS_VREUSE); log133: the movie fence allows the renderer one frame of lag (LSWTCS_MOVIEFENCELAG); log134: past the virtual heap, reservations from the range after the image (the heap patch's range); log135: reservations past the 512 MB mapped on commit (LSWTCS_VEXT), pointer checks widened, released ranges not reused (LSWTCS_VREUSEFREE); log136: the range after the image starts above the main stack, the reservation range mapped at once; log137: release candidate, the reservation range and the range after the stack off by default (LSWTCS_VEXT, LSWTCS_VEXTRA); log138: the off-turn walk may also take core 0 (A/B state y); log139: y in the built-in player settings; log140: three cuts from the LOTR port (A/B states !, a, s); log141: ! and a in the built-in player settings, the saved programs from one file, a boot hold for saved programs; log142: the saved-program pack off by default, GPU submit probe (LSWTCS_GPUPROBE); log143: the probe adds clocks and our GPU memory work; log144: fixes from the LOTR port, all off by default (thread ids, XAudio wait and credit as A/B state x, VS microcode copy, SD-card shader packs and batched writes, new-player mode, PGO names in the hot order); log145: state x and batched writes in the built-in settings (run 134); log146: shader-cache packs on by default, x a letter again (runs 134-135); log147: the lsw_nvc0.bin read buffer on by default (run 136); log148: two GPU cuts as A/B states (b: nearest present blit, m: post-pass float constants as literals)
        endif()
    else()
        set(LSW_NACP_VERSION "0.0.99-log93")
        if(LSW_PGO STREQUAL "generate")
            set(LSW_NACP_VERSION "0.0.99-log94pgo")   # the instrumented NRO (log94: snapshot thread fixed)
        elseif(LSW_PGO STREQUAL "use")
            set(LSW_NACP_VERSION "0.0.99-log95pgo")   # build 3: optimised with run 96's counts
        endif()
    endif()
    # A release (docs/RELEASING.md) carries its own version instead of the test build's name.
    set(LSW_RELEASE_VERSION "" CACHE STRING "Release version for the NACP, X.Y.Z (empty: the test build's name)")
    if(LSW_RELEASE_VERSION)
        set(LSW_NACP_VERSION "${LSW_RELEASE_VERSION}")
    endif()
    # The title the HOME menu, sphaira and a forwarder made from this NRO show; the icon is cut from the game's cover (tools/make_icon.py).
    nx_generate_nacp(lswtcs.nacp NAME "LEGO Star Wars: The Complete Saga" AUTHOR "LSWTCS NX port" VERSION "${LSW_NACP_VERSION}")
endif()
nx_create_nro(lswtcs NACP lswtcs.nacp ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg")

# M0 smoke test (no runtime): proves an NRO holding all game code loads. Not built by default.
add_executable(lswtcs_m0 EXCLUDE_FROM_ALL source/m0_main.cpp)
target_include_directories(lswtcs_m0 PRIVATE "${RECOMP_OUTPUT}" "${LSW_ROOT}/LSWTCSRuntime/include" "${LSW_ROOT}/simde/simde")
target_compile_options(lswtcs_m0 PRIVATE ${LSW_ARCH_FLAGS} ${LSW_COMPAT} -O2 -g -w)
target_link_libraries(lswtcs_m0 PRIVATE GameCode)
target_link_options(lswtcs_m0 PRIVATE -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-all)
nx_create_nro(lswtcs_m0 NACP lswtcs.nacp)

if(LSW_DEKO_BACKEND)
    target_link_libraries(lswtcs PRIVATE lsw_deko_extent)
endif()
