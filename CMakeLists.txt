cmake_minimum_required(VERSION 3.20)
project(fzerogx C CXX)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(PS4)
  set(GCN_BENCH_ONLY ON CACHE BOOL "" FORCE)
  set(GCN_GL_ES ON CACHE BOOL "" FORCE)
  set(GDIFFUSER_PS4_DIR "$ENV{HOME}/gdiffuserps4" CACHE PATH "Path to gdiffuserps4 repo")
  # Remove libdolphinps4_rt.a from standard libs so ps4-love-style's ps4_runtime.cpp provides the heap/wrappers
  string(REPLACE "${PS4_SYSROOT}/lib/libdolphinps4_rt.a" "" CMAKE_C_STANDARD_LIBRARIES "${CMAKE_C_STANDARD_LIBRARIES}")
  string(REPLACE "${PS4_SYSROOT}/lib/libdolphinps4_rt.a" "" CMAKE_CXX_STANDARD_LIBRARIES "${CMAKE_CXX_STANDARD_LIBRARIES}")
  include(${GDIFFUSER_PS4_DIR}/toolchain/ps4-love-style.cmake)
  # ps4-dolphin links via clang++ driver, so wrap flags need -Wl,
  foreach(fn malloc free calloc realloc memalign __memalign pthread_once mmap clock_gettime)
    string(REPLACE " --wrap=${fn}" " -Wl,--wrap=${fn}" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
  endforeach()
  string(REGEX REPLACE "-Wl,--script,[^ ]+" "-Wl,--script,${PS4_LINK_SCRIPT}" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
  string(REPLACE " --script ${PS4_LINK_SCRIPT}" "" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
  # Keep -lkernel before -lc so kernel symbols win
  string(REPLACE " -lSceNet" "" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
endif()

option(GCN_PGO_GENERATE "Desktop benchmark instrumented for a PS4 PGO profile" OFF)
option(GCN_NO_PGO "Ignore fzerogx.profdata in a PS4 build" OFF)
# Runtime sampling profiler (GCN_PS4_PROF=ON ./build-ps4.sh).
option(GCN_PS4_PROF "PS4: build with the runtime's sampling profiler" OFF)
if(GCN_PS4_PROF)
  add_compile_definitions(GCN_PS4_PROF=1)
  message(STATUS "Sampling profiler: on")
endif()
if(GCN_PGO_GENERATE AND NOT PS4)
  add_compile_options(-fprofile-instr-generate -DGCN_PS4_CODEGEN_HOST=1 -DGCN_PGO_GENERATE=1)
  add_link_options(-fprofile-instr-generate)
endif()

add_subdirectory(gcn-recomp)
gcn_enable_languages()

gcn_add_game(
  NAME fzerogx
  TITLE "F-Zero GX"
  LABEL "F-Zero GX Recomp"
  DISC_ID GFZE01
  DOL_SHA1 421c88106697d3275a3fc26fb7a01bf6d816b271
  SYMBOLS ${CMAKE_SOURCE_DIR}/analysis/symbols.txt
  TABLES ${CMAKE_SOURCE_DIR}/recomp
  FPS 60
  SHADER_KEYS ${CMAKE_SOURCE_DIR}/src/shader_keys.bin
  RELS fze.car_colchg.rel fze.customize.rel fze.interview.rel fze.movie.rel fze.movie_module.rel
       fze.option.rel fze.pilotpoint.rel fze.profile.rel fze.replay.rel fze.sample.rel fze.sel.rel
       fze.story.rel fze.title.rel fze.winning.rel
  REL_RUNTIME fze.main
  REL_SYMBOLS ${CMAKE_SOURCE_DIR}/analysis/rels
  SOURCES ${CMAKE_SOURCE_DIR}/src/race.cpp ${CMAKE_SOURCE_DIR}/src/vr_fzerogx.cpp ${CMAKE_SOURCE_DIR}/src/motion.cpp ${CMAKE_SOURCE_DIR}/src/ax_reverb.cpp
  ANDROID_PACKAGE com.ethannicholas.fzerogx
  VISIONOS_BUNDLE_ID com.ethannicholas.fzerogx)

if(PS4 AND GCN_HAVE_GAME_ISO)
  set(_ps4_core_sources ${GCN_CORE_SOURCES})
  list(REMOVE_ITEM _ps4_core_sources ${GCN_RT}/audio_stub.cpp)

  set(_ps4_rt_sources ${PS4_RUNTIME_SOURCES})
  list(FILTER _ps4_rt_sources EXCLUDE REGEX "ps4_sampler\\.cpp$")
  set_source_files_properties(${_ps4_rt_sources} PROPERTIES
    COMPILE_DEFINITIONS "_ORBIS_LIBKERNEL_H_")

  add_executable(fzerogx
    ${_ps4_core_sources}
    ${GCN_AUDIO_SOURCES}
    ${GCN_RENDER_SOURCES}
    ${GCN_GLAD_SOURCE}
    ${_ps4_rt_sources}
    ${CMAKE_SOURCE_DIR}/src/race.cpp
    ${CMAKE_SOURCE_DIR}/src/vr_fzerogx.cpp
    ${CMAKE_SOURCE_DIR}/src/motion.cpp
    ${CMAKE_SOURCE_DIR}/src/ax_reverb.cpp
    ${CMAKE_BINARY_DIR}/shader_keys.cpp
    ${CMAKE_SOURCE_DIR}/ps4/ps4_main.cpp
    ${CMAKE_SOURCE_DIR}/ps4/audio_ps4.cpp)

  set_target_properties(fzerogx PROPERTIES C_STANDARD 11 CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
  target_include_directories(fzerogx PRIVATE
    ${GCN_RT}
    ${GCN_GEN_DIR}
    ${GCN_GLAD_INCLUDE_DIR}
    ${GDIFFUSER_PS4_DIR}/port)

  target_compile_definitions(fzerogx PRIVATE
    ${GCN_GAME_DEFS}
    GCN_GL_ES
    GCN_GL_ES30
    GCN_MEM_BASE=0x2000000000ULL)
  target_compile_definitions(game_recomp PRIVATE
    GCN_MEM_BASE=0x2000000000ULL)

  set_target_properties(game_recomp fzerogx PROPERTIES POSITION_INDEPENDENT_CODE OFF)
  target_compile_options(fzerogx PRIVATE ${GCN_RUNTIME_WARNINGS} -fPIE -fomit-frame-pointer -march=btver2 -O3 -flto=thin -ffp-contract=fast -fno-math-errno -fno-trapping-math)
  target_compile_options(game_recomp PRIVATE -fPIE -fomit-frame-pointer -march=btver2 -O3 -flto=thin -ffp-contract=fast -fno-math-errno -fno-trapping-math)
  target_link_options(fzerogx PRIVATE -flto=thin)
  if(EXISTS ${CMAKE_SOURCE_DIR}/fzerogx.profdata AND NOT GCN_NO_PGO)
    set(_pgo -fprofile-instr-use=${CMAKE_SOURCE_DIR}/fzerogx.profdata
        -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-profile-instr-missing)
    target_compile_options(game_recomp PRIVATE ${_pgo})
    target_compile_options(fzerogx PRIVATE ${_pgo})
    message(STATUS "PGO: optimising with fzerogx.profdata")
  else()
    message(STATUS "PGO: off (no fzerogx.profdata, or GCN_NO_PGO)")
  endif()
  target_link_options(fzerogx PRIVATE -Wl,-z,relro,-z,now)


  target_link_libraries(fzerogx PRIVATE
    game_recomp
    -lScePad
    -lSceAudioOut
    -lSceSystemService
    -lSceUserService
    -lSceSysmodule
    -lSceNet)

  ps4_add_eboot(fzerogx)
endif()
