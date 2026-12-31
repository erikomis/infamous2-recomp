# The Android native build (EXPERIMENTAL): libSDL2.so and libmain.so (the
# recompiled EBOOT) for arm64-v8a. Adapted from the Resistance port's
# android/CMakeLists.txt (itself from the PES 2013 port). Configured and built
# by android/build.sh, not by hand.
#
#   -DPS3RECOMP_DIR=<toolkit>          the patched toolkit (../ps3recomp-fork)
#   -DINFAMOUS2_SDL2_SOURCE=<SDL2>     SDL 2.32 release tree
#   -DINFAMOUS2_GLSLANG_SOURCE=<glslang>  glslang 15 release tree, SPIRV-Tools
#                                      and SPIRV-Headers in its External/
cmake_minimum_required(VERSION 3.20)
project(Infamous2Android C CXX)
# Everything ends up inside shared objects.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT ANDROID OR NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "android/ is the arm64-v8a build: use the NDK toolchain with ANDROID_ABI=arm64-v8a")
endif()

foreach(v INFAMOUS2_SDL2_SOURCE INFAMOUS2_GLSLANG_SOURCE)
    if(NOT EXISTS "${${v}}/CMakeLists.txt")
        message(FATAL_ERROR "${v} does not point at a source tree (${${v}})")
    endif()
endforeach()

# SDL2 as the shared library SDLActivity loads (it calls into Java by name, so
# it is libSDL2.so, not linked into libmain.so).
set(SDL_SHARED ON  CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST   OFF CACHE BOOL "" FORCE)
add_subdirectory("${INFAMOUS2_SDL2_SOURCE}" sdl2)

# glslang, static, for the guest programs' HLSL -> SPIR-V on the device
# (rsx_shader_spirv.cpp), with SPIRV-Tools: glslang's HLSL front end leaves
# legalization to the optimizer, and Adreno's compiler crashed on the
# decompiler's register arrays without it (Resistance and PES 2013 ports).
if(NOT IS_DIRECTORY "${INFAMOUS2_GLSLANG_SOURCE}/External/spirv-tools/external/spirv-headers/include")
    message(FATAL_ERROR "glslang needs SPIRV-Tools in External/spirv-tools and SPIRV-Headers in "
                        "External/spirv-tools/external/spirv-headers (commits in known_good.json)")
endif()
set(BUILD_SHARED_LIBS         OFF CACHE BOOL "" FORCE)
set(ENABLE_OPT                ON  CACHE BOOL "" FORCE)
set(ENABLE_HLSL               ON  CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES   OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER        OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS             OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL    OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL            ON  CACHE BOOL "" FORCE)
set(SPIRV_SKIP_EXECUTABLES    ON  CACHE BOOL "" FORCE)
set(SPIRV_SKIP_TESTS          ON  CACHE BOOL "" FORCE)
set(SPIRV_WERROR              OFF CACHE BOOL "" FORCE)
set(SKIP_SPIRV_TOOLS_INSTALL  ON  CACHE BOOL "" FORCE)
add_subdirectory("${INFAMOUS2_GLSLANG_SOURCE}" glslang EXCLUDE_FROM_ALL)
foreach(t glslang SPIRV glslang-default-resource-limits SPIRV-Tools-static SPIRV-Tools-opt)
    if(TARGET ${t})
        set_target_properties(${t} PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_compile_options(${t} PRIVATE -O2 -w)
    endif()
endforeach()

# An installed glslang has <glslang/SPIRV/...>; its source tree has SPIRV/ at
# the top. A shim directory gives the installed spelling.
set(_glslang_shim "${CMAKE_BINARY_DIR}/glslang_shim")
file(MAKE_DIRECTORY "${_glslang_shim}/glslang")
file(CREATE_LINK "${INFAMOUS2_GLSLANG_SOURCE}/SPIRV" "${_glslang_shim}/glslang/SPIRV" SYMBOLIC)
target_include_directories(SPIRV INTERFACE "$<BUILD_INTERFACE:${_glslang_shim}>")

# The Vulkan RSX backend is the Android renderer (no Metal).
set(PS3RECOMP_RSX_VULKAN ON CACHE BOOL "" FORCE)

# The NDK hardens every compile with a stack canary and fortified libc calls.
# The lifted code is tens of thousands of generated functions that spill guest
# state to the stack, so the canary is paid on most guest calls; the Mac build
# has neither. -fno-plt avoids PLT stub indirection on external calls across
# libmain.so. (Same as the RE4 Wii Android recomp.)
add_compile_options(-fno-stack-protector -U_FORTIFY_SOURCE -fno-plt)

# The port itself (../CMakeLists.txt), built as libmain.so under ANDROID.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/.." port)
