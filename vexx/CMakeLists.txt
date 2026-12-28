cmake_minimum_required(VERSION 3.20)

# ============================================================================
# YOUR_GAME_NAME - Static Recompilation
#
# Copy this template to your game project root and customize:
#   1. Change the project name below
#   2. Set XBOXRECOMP_DIR to where you cloned xboxrecomp
#   3. Adjust source file lists as you add game-specific code
#   4. Add any game-specific compile definitions or link libraries
# ============================================================================

project(Vexx C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Common definitions
add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# ── xboxrecomp toolkit ──────────────────────────────────────────
#
# Option A: xboxrecomp as a subdirectory (simplest)
#   Place xboxrecomp/ next to your game project and use a relative path.
#
# Option B: find_package (if you install xboxrecomp system-wide)
#   find_package(xboxrecomp REQUIRED)
#
# Adjust this path to point to your xboxrecomp clone:
set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../xboxrecomp" CACHE PATH
    "Path to the xboxrecomp toolkit root directory")

# The game drives the GPU through the pushbuffer executor, so the toolkit's
# D3D8 layer (and the libepoxy it needs) is left out on Linux.
if(NOT WIN32)
    set(XBOXRECOMP_BUILD_D3D8 OFF CACHE BOOL "" FORCE)
endif()

# On an ARM handheld the guest's registers live in host registers and its memory
# at a fixed address (xboxrecomp/src/kernel/recomp_host_regs.h). Everything that
# can stand between two pieces of guest code on the stack is built with the
# same flags, which here means every C file.
option(VEXX_FIXED_REGS "AArch64 + GCC: guest registers in host registers" ON)
if(VEXX_FIXED_REGS AND CMAKE_C_COMPILER_ID STREQUAL "GNU"
        AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    add_compile_definitions(RECOMP_FIXED_REGS RECOMP_FIXED_BASE=0x1000000000)
    add_compile_options("SHELL:-include \"${XBOXRECOMP_DIR}/src/kernel/recomp_host_regs.h\"")
    foreach(reg RANGE 19 27)
        add_compile_options(-ffixed-x${reg})
    endforeach()
endif()

# Add xboxrecomp as a subdirectory -- this builds all 6 runtime libraries
# and provides the 'xboxrecomp' umbrella target to link against.
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# ── Recompiled game executable ──────────────────────────────────

# Collect generated recompiled code.
# The recomp pipeline outputs files into src/recomp/gen/.
# With --split 1000, you get gen_0000.c, gen_0001.c, etc.
# CONFIGURE_DEPENDS so re-running the recompiler picks up added/removed files
# without a manual re-configure. A plain GLOB is evaluated once at configure
# time, so a newly generated file (an extra chunk, recomp_stubs_unresolved.c)
# is silently left out of the build and shows up as unresolved externals.
#
# gen_opt is the same code after tools/optimize_gen.py, which keeps the x87
# stack in local variables. It is used when it is there; VEXX_GEN=gen picks the
# recompiler's own output.
set(VEXX_GEN "" CACHE STRING "Generated code to build: gen, gen_opt, or empty for gen_opt if present")
set(VEXX_GEN_NAME ${VEXX_GEN})
if(NOT VEXX_GEN_NAME)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen_opt/recomp_dispatch.c)
        set(VEXX_GEN_NAME gen_opt)
    else()
        set(VEXX_GEN_NAME gen)
    endif()
endif()
message(STATUS "Generated code: src/recomp/${VEXX_GEN_NAME}")
file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/${VEXX_GEN_NAME}/*.c")

# Core game sources. Windows renders through Direct3D 11; Linux (desktop and
# the R36S handheld) through OpenGL ES 3.0 on SDL2.
set(GAME_SOURCES
    src/recomp_manual.c
)
if(WIN32)
    list(APPEND GAME_SOURCES
        src/main.c
        src/nv2a_d3d11_backend.c   # Direct3D 11 back end for the NV2A executor
    )
else()
    list(APPEND GAME_SOURCES
        src/main_posix.c
        src/nv2a_gles_backend.c    # OpenGL ES 3.0 back end for the NV2A executor
    )
endif()

# The recomp pipeline also generates a dispatch header and function declarations.
# These are included by the generated .c files:
#   src/recomp/gen/recomp_funcs.h    - extern declarations for all recompiled functions
#   src/recomp/recomp_dispatch.h     - binary search dispatch table
#   src/recomp/recomp_types.h        - register model, ICALL macros, MEM helpers

# The hand-written sources are an object library of their own, so CI (and
# anyone without the game) can compile them and the toolkit without the
# generated code: cmake --build <dir> --target vexx_glue
add_library(vexx_glue OBJECT ${GAME_SOURCES})
target_link_libraries(vexx_glue PRIVATE xboxrecomp)
target_include_directories(vexx_glue PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
    ${XBOXRECOMP_DIR}/src/d3d          # d3d8_xbox.h, for xboxrecomp.h
    ${XBOXRECOMP_DIR}/include
)

if(WIN32)
    set(VEXX_EXE_KIND WIN32)
else()
    set(VEXX_EXE_KIND "")
endif()
# The generated code, once, whatever is linked from it.
set(VEXX_OBJECTS $<TARGET_OBJECTS:vexx_glue>)
if(RECOMP_GEN_SOURCES)
    add_library(vexx_gen OBJECT ${RECOMP_GEN_SOURCES})
    target_link_libraries(vexx_gen PRIVATE xboxrecomp)
    if(NOT MSVC)
        # The x87 does not raise errno or trap here, so sqrt is one instruction.
        # Every thread-local is in the program itself: no lookup through the GOT.
        target_compile_options(vexx_gen PRIVATE
            -fno-math-errno -fno-trapping-math -ftls-model=local-exec)
    endif()
    target_include_directories(vexx_gen PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
        ${XBOXRECOMP_DIR}/include)
    list(APPEND VEXX_OBJECTS $<TARGET_OBJECTS:vexx_gen>)
endif()
add_executable(${PROJECT_NAME} ${VEXX_EXE_KIND} ${VEXX_OBJECTS})

# Link against the xboxrecomp umbrella target (all 6 runtime libraries)
target_link_libraries(${PROJECT_NAME} PRIVATE xboxrecomp)

if(WIN32)
    # Windows SDK libraries needed at link time
    target_link_libraries(${PROJECT_NAME} PRIVATE
        d3d11
        dxgi
        dxguid
        d3dcompiler   # nv2a_d3d11_backend.c compiles its shaders at startup
        $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>   # see src/input/CMakeLists.txt
        winmm
        # Lets the fault handler resolve the host RIP back to the generated
        # function's symbol, i.e. to the guest function that faulted.
        dbghelp
    )
else()
    # SDL2 for the window, events and controllers; GLESv2 carries the
    # OpenGL ES 3.0 entry points on Mesa and on the Mali blob alike.
    find_package(SDL2 REQUIRED)
    find_package(Threads REQUIRED)
    find_library(VEXX_GLES_LIB NAMES GLESv2 REQUIRED)
    target_link_libraries(${PROJECT_NAME} PRIVATE
        SDL2::SDL2 ${VEXX_GLES_LIB} Threads::Threads m)
    target_link_libraries(vexx_glue PRIVATE SDL2::SDL2)
    # Record only the shared libraries the binary really calls. The toolkit's
    # kernel links libcrypto without using it; without this, a Debian 11
    # build would ask for libcrypto.so.1.1, which newer firmware lacks.
    target_link_options(${PROJECT_NAME} PRIVATE "LINKER:--as-needed")
    # Keep symbol names in the binary so a crash address can be turned back
    # into the generated function (sub_XXXXXXXX) with addr2line.
    target_compile_options(vexx_glue PRIVATE -g1)
    # The generated code is huge; -O2 builds of it take a very long time and
    # a lot of memory on small machines. VEXX_GEN_OPT lets a cross build pick.
    set(VEXX_GEN_OPT "-O2" CACHE STRING "Optimisation flags for the generated code")
    set_source_files_properties(${RECOMP_GEN_SOURCES} PROPERTIES COMPILE_OPTIONS "${VEXX_GEN_OPT}")
    if(TARGET vexx_gen)
        target_compile_options(vexx_gen PRIVATE -g1)
    endif()
endif()

# The handheld's renderer on a Windows PC, for looking at it without a device:
# a second program, Vexx_gles.exe. Needs the SDL2 development package, an
# import library for ANGLE's libGLESv2.dll, the GLES3 headers, and at run time
# SDL2.dll, libEGL.dll and libGLESv2.dll beside it.
#   -DVEXX_RENDERER_GLES=ON -DSDL2_DIR=<sdl>/cmake
#   -DVEXX_GLES_LIB=<libGLESv2.lib> -DVEXX_GLES_INCLUDE=<dir with GLES3/gl3.h>
option(VEXX_RENDERER_GLES "Windows: also build Vexx_gles with the OpenGL ES renderer" OFF)
if(WIN32 AND VEXX_RENDERER_GLES)
    find_package(SDL2 REQUIRED)
    get_target_property(VEXX_LIBS ${PROJECT_NAME} LINK_LIBRARIES)
    add_executable(Vexx_gles WIN32 src/main.c src/recomp_manual.c src/nv2a_gles_backend.c
                   $<TARGET_OBJECTS:vexx_gen>)
    target_compile_definitions(Vexx_gles PRIVATE VEXX_GLES SDL_MAIN_HANDLED)
    target_include_directories(Vexx_gles PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
        ${XBOXRECOMP_DIR}/src/d3d ${XBOXRECOMP_DIR}/include ${VEXX_GLES_INCLUDE})
    target_link_libraries(Vexx_gles PRIVATE ${VEXX_LIBS} SDL2::SDL2 ${VEXX_GLES_LIB})
    if(MSVC)
        target_link_options(Vexx_gles PRIVATE /LARGEADDRESSAWARE /DEBUG /OPT:REF)
    endif()
endif()

# MSVC-specific: large address aware, increase section limit for big generated files
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE
        /LARGEADDRESSAWARE
        # A PDB with public symbols, so the crash handler and RECOMP_PROFILE
        # can name functions (sub_XXXXXXXX). No /Zi: compile time is unchanged.
        # /OPT:REF keeps dead-code removal, which /DEBUG would otherwise turn off.
        /DEBUG
        /OPT:REF
    )
    # The generated code files can be very large. Increase object file section limit.
    # /MP: several files at once.
    if(TARGET vexx_gen)
        target_compile_options(vexx_gen PRIVATE /bigobj /MP)
    endif()
    target_compile_options(vexx_glue PRIVATE /bigobj)
endif()

# ── Game-specific additions ─────────────────────────────────────
#
# Add any game-specific libraries, loaders, or custom renderers below.
# Examples:
#
# # Custom texture loader for your game's format
# target_sources(${PROJECT_NAME} PRIVATE src/texture_loader.c)
#
# # If your game uses RenderWare, you may need a RW bridge layer
# target_sources(${PROJECT_NAME} PRIVATE src/rw_bridge.c)
#
# # Additional compile definitions for debugging
# target_compile_definitions(${PROJECT_NAME} PRIVATE
#     ENABLE_ICALL_TRACE=1
#     VERBOSE_KERNEL_LOG=1
# )

# A check of the renderer's two combiner shaders against each other; it needs a
# graphics card but no game. Not part of the normal build.
if(WIN32 AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/rc_any_check.c)    # the installer copies only src/
    add_executable(rc_any_check EXCLUDE_FROM_ALL tests/rc_any_check.c)
    target_include_directories(rc_any_check PRIVATE ${XBOXRECOMP_DIR}/src/d3d ${XBOXRECOMP_DIR}/include)
    target_link_libraries(rc_any_check PRIVATE xboxrecomp d3d11 dxgi dxguid d3dcompiler winmm
                          $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>)
endif()
