# =============================================================================
# Dungeon Siege - static recompilation host (32-bit, MSVC x86)
#
#   py -3 tools/rebase.py && py -3 tools/catalog.py && py -3 run_lift.py
#   build.cmd                # vcvarsall amd64_x86 + CMake + Ninja -> build/DungeonSiege.exe
#   build\DungeonSiege.exe --run
# =============================================================================
cmake_minimum_required(VERSION 3.20)

# -----------------------------------------------------------------------------
# macOS (arm64): the same lift on pcrecomp's win32hle, a 64-bit host with the
# guest's 4 GB at RECOMP_MEM_BASE. See src/mac/host_mac.c.
#
#   ./build_mac.sh                     # -> build-mac/DungeonSiege
#   build-mac/DungeonSiege -- fullscreen=false nointro=true
# -----------------------------------------------------------------------------
if(APPLE)
  project(DungeonSiege C OBJC CXX)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
  endif()
  set(PCRECOMP "${CMAKE_SOURCE_DIR}/../pcrecomp" CACHE PATH "pcrecomp checkout")
  include(${PCRECOMP}/cmake/pcrecomp_gen.cmake)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2 SDL2_ttf)
  # ffmpeg: MP3 voices and music (mss6.c), Bink intro videos (bink.c),
  # and the ASI codec in mss.c. The game runs without it: no music, no voices.
  pkg_check_modules(AV IMPORTED_TARGET libavformat libavcodec libswresample)

  set(HLE ${PCRECOMP}/runtime/win32hle)
  file(GLOB hle_srcs CONFIGURE_DEPENDS ${HLE}/*.c)
  list(FILTER hle_srcs EXCLUDE REGEX "_selftest\\.c$")
  add_executable(DungeonSiege
    src/mac/host_mac.c
    src/mac/vm_mac.c
    src/mac/dbghelp_mac.c
    src/mac/undname.c
    src/mac/misc_mac.c
    src/mac/ctl_mac.c
    ${hle_srcs}
    ${HLE}/d3d_metal.m
    # DirectPlay 8 for multiplayer: DPNet speaks Microsoft's protocol, so a Mac
    # game plays with Windows copies (dpnet/README.md).
    ${HLE}/dpnet/dpnet_wire.cpp
    ${HLE}/dpnet/dpnet_link.cpp
    ${HLE}/dpnet/dpnet_session.cpp
    ${HLE}/dpnet/dplay8.cpp
  )
  set_target_properties(DungeonSiege PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  # d3d_metal.m keeps its own references (no ARC)
  set_source_files_properties(${HLE}/d3d_metal.m PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
  # The lift at -O1: -O0 code is several times slower, and -O2 takes far
  # longer to build for little more. Signed arithmetic wraps (-fwrapv, from
  # pcrecomp_gen), memory is bytes reached through any type
  # (-fno-strict-aliasing), and a*b+c is not fused into one rounding, as on
  # the x86 it came from (-ffp-contract=off).
  #
  # DS_PROBES (a diagnostic build, BUILD_DIR=build-mac-probe
  # CMAKE_ARGS=-DDS_PROBES=ON ./build_mac.sh): the functions
  # src/probe/ds_probe.h names report their calls (src/probe/probe.c, the
  # same as the Windows build's); the rest of the lift compiles as without it.
  option(DS_PROBES "log the calls src/probe/ds_probe.h names" OFF)
  # DS_GEN_OPT=-O0 compiles the lift unoptimised, as the Windows build's
  # /Od does: a check that the optimiser is not what changes a behaviour.
  set(DS_GEN_OPT "-O1" CACHE STRING "optimisation level of the lifted code")
  set(ds_gen_opts ${DS_GEN_OPT} -fno-strict-aliasing -ffp-contract=off)
  if(DS_PROBES)
    list(APPEND ds_gen_opts -include ${CMAKE_SOURCE_DIR}/src/probe/ds_probe.h)
    target_sources(DungeonSiege PRIVATE src/probe/probe.c)
    target_compile_definitions(DungeonSiege PRIVATE DS_PROBES=1)
  endif()
  pcrecomp_gen_sources(DungeonSiege OPTIONS ${ds_gen_opts})
  target_include_directories(DungeonSiege PRIVATE
    src/mac src/recomp/gen ${HLE} ${PCRECOMP}/runtime ${PCRECOMP}/runtime/recomp32)
  target_compile_definitions(DungeonSiege PRIVATE
    RECOMP_MEM_BASE=0x100000000000ull RECOMP_LOCAL_REGS RECOMP_RETADDR=0u)
  if (TARGET PkgConfig::AV)
    target_compile_definitions(DungeonSiege PRIVATE HLE_WITH_FFMPEG=1)
    target_link_libraries(DungeonSiege PRIVATE PkgConfig::AV)
  else()
    message(STATUS "ffmpeg not found: no MP3 (voices/music) or Bink video")
  endif()
  target_compile_options(DungeonSiege PRIVATE -fno-strict-aliasing -ffp-contract=off -fwrapv
    $<$<COMPILE_LANGUAGE:C>:-Wno-unused-function>)
  # The game runs on the main thread (SDL's video lives there), and lifted
  # calls nest on its stack as deep as the guest's own: 256 MB of it.
  target_link_options(DungeonSiege PRIVATE -Wl,-stack_size,0x10000000)
  target_link_libraries(DungeonSiege PRIVATE PkgConfig::SDL2 pthread m
    "-framework Metal" "-framework Foundation")
  return()
endif()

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
# DS_PROBES (a diagnostic build: set BUILD_DIR=build-probe, set
# CMAKE_ARGS=-DDS_PROBES=ON, build.cmd): the functions src/probe/ds_probe.h
# names report their calls to probe.log beside the exe (src/probe/probe.c,
# the same as the Mac build's, so the two logs can be compared).
option(DS_PROBES "log the calls src/probe/ds_probe.h names to probe.log" OFF)
if(DS_PROBES)
  pcrecomp_gen_sources(DungeonSiege OPTIONS /FI${CMAKE_SOURCE_DIR}/src/probe/ds_probe.h)   # /Od
  target_sources(DungeonSiege PRIVATE src/probe/probe.c)
  target_compile_definitions(DungeonSiege PRIVATE DS_PROBES=1)
else()
  pcrecomp_gen_sources(DungeonSiege)   # /Od
endif()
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
