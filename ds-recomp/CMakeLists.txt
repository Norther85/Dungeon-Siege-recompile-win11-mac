# =============================================================================
# Dungeon Siege - static recompilation host (32-bit, MSVC x86)
#
#   py -3 tools/rebase.py && py -3 tools/catalog.py && py -3 run_lift.py
#   build.cmd                # vcvarsall amd64_x86 + CMake + Ninja -> build/DungeonSiege.exe
#   build\DungeonSiege.exe --run
# =============================================================================
cmake_minimum_required(VERSION 3.20)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(DungeonSiege C)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "the host must be 32-bit: use build.cmd (vcvarsall amd64_x86)")
endif()
if(NOT MSVC)
  message(FATAL_ERROR "runtime/native32 is MSVC x86 inline assembly")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(PCRECOMP "${CMAKE_SOURCE_DIR}/../pcrecomp" CACHE PATH "pcrecomp checkout")
include(${PCRECOMP}/cmake/pcrecomp_gen.cmake)

add_executable(DungeonSiege WIN32
  src/runtime/host.c
  src/runtime/d3dhook.c
  ${PCRECOMP}/runtime/native32/native32.c
  ${PCRECOMP}/runtime/recomp32/image_loader.c
  ${PCRECOMP}/runtime/recomp32/recomp_trace.c
)
pcrecomp_gen_sources(DungeonSiege)   # /Od
target_include_directories(DungeonSiege PRIVATE
  src/runtime src/recomp/gen ${PCRECOMP}/runtime ${PCRECOMP}/runtime/native32 ${PCRECOMP}/runtime/recomp32)
target_compile_definitions(DungeonSiege PRIVATE RECOMP_RETADDR=0u _CRT_SECURE_NO_WARNINGS
                             RECOMP_FLAT_MEMORY RECOMP_LOCAL_REGS)
# Linked high and not relocatable, so the guest's 0x00400000 is free.
# /NXCOMPAT is load-bearing: a native call into guest code faults, and that
# fault is the callback trampoline.
# The Windows subsystem with main(): no console window when GOG or Explorer
# starts the installed game (host.c's log_setup finds somewhere to write).
target_link_options(DungeonSiege PRIVATE /BASE:0x60000000 /FIXED:NO /DYNAMICBASE:NO
                         /NXCOMPAT /LARGEADDRESSAWARE /STACK:0x40000
                         /MANIFESTUAC:NO /MAP /ENTRY:mainCRTStartup)
set_source_files_properties(src/runtime/host.c PROPERTIES COMPILE_OPTIONS "/W3")
target_link_libraries(DungeonSiege PRIVATE user32 gdi32 kernel32 winmm advapi32 dxguid dbghelp d3d9)

# The game's icon and version, from the original exe's resources (made by
# tools/resources.py), so the installed exe looks like the game's.
if(EXISTS "${CMAKE_SOURCE_DIR}/work/DungeonSiege.rc")
  target_sources(DungeonSiege PRIVATE "${CMAKE_SOURCE_DIR}/work/DungeonSiege.rc")
endif()

option(DS_TRACE "record a ring buffer of lifted function entries" OFF)
if(DS_TRACE)
  target_compile_definitions(DungeonSiege PRIVATE RECOMP_TRACE=1)
endif()
