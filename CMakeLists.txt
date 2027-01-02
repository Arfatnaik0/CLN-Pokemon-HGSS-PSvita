cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
  else()
    message(FATAL_ERROR "Please define the VITASDK environment variable")
  endif()
endif()

set(VITA_GAME "HG" CACHE STRING "Target game: HG (HeartGold), SS (SoulSilver), PT (Platinum), or SGP (Sacred Gold Plus)")
set_property(CACHE VITA_GAME PROPERTY STRINGS HG SS PT SGP)
if(NOT VITA_GAME MATCHES "^(HG|SS|PT|SGP)$")
  message(FATAL_ERROR "VITA_GAME must be HG, SS, PT, or SGP (got '${VITA_GAME}')")
endif()

set(VITA_LANG "EN" CACHE STRING "Target language: EN, ES, FR, DE, IT")
set_property(CACHE VITA_LANG PROPERTY STRINGS EN ES FR DE IT)
string(TOLOWER "${VITA_LANG}" _vita_lang_lc)
set(VITA_MAIN_SHIFT "0" CACHE STRING "ARM9 main SDK address delta vs EN")
set(VITA_FIELD_SHIFT "0" CACHE STRING "ARM9 field overlay address delta vs EN")
set(VITA_BSS_SHIFT "${VITA_FIELD_SHIFT}" CACHE STRING "ARM9 MainRAM BSS/global address delta vs EN")
set(VITA_EARLY_SHIFT "0" CACHE STRING "ARM9 early-main address delta vs EN")
set(VITA_RELEASE_VERSION "v1.0.0" CACHE STRING "Release version tag embedded in logs and build checks")
option(VITA_BUILD_SELF_ONLY "Build only the game .self (skip VPK packaging for multi-language bundling)" OFF)

if(VITA_GAME STREQUAL "PT")
  project(pokeplatinum_vita C CXX ASM)
  set(VITA_APP_NAME "Pokemon Platinum")
  set(VITA_TITLEID  "PKMNPT001")
  set(VITA_DATA_DIR "PKMNPT")
  set(VITA_GAME_DEF "VITA_GAME_PT=1")
  set(_vita_pt_def "SSR_GAME_PLATINUM=1")
  set(_default_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_pt_${_vita_lang_lc}")
  set(_default_arm7_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_vita_arm7_pt_${_vita_lang_lc}")
  set(VITA_SCE_SYS_DIR "vita/sce_sys_pt")
elseif(VITA_GAME STREQUAL "SGP")
  project(pokesgp_vita C CXX ASM)
  set(VITA_APP_NAME "Pokemon Sacred Gold+")
  set(VITA_TITLEID  "PKMNSGP01")
  set(VITA_DATA_DIR "PKMNSGP")
  set(VITA_GAME_DEF "VITA_GAME_SGP=1")
  set(_vita_pt_def)
  set(_default_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_sgp_${_vita_lang_lc}")
  set(_default_arm7_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_vita_arm7_sgp_${_vita_lang_lc}")
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vita/sce_sys_sgp/icon0.png"
     AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vita/sce_sys_sgp/livearea/contents/bg.png"
     AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vita/sce_sys_sgp/livearea/contents/startup.png")
    set(VITA_SCE_SYS_DIR "vita/sce_sys_sgp")
  else()
    set(VITA_SCE_SYS_DIR "vita/sce_sys")
  endif()
elseif(VITA_GAME STREQUAL "SS")
  project(pokesoulsilver_vita C CXX ASM)
  set(VITA_APP_NAME "Pokemon SoulSilver")
  set(VITA_TITLEID  "PKMNSS001")
  set(VITA_DATA_DIR "PKMNSS")
  set(VITA_GAME_DEF "VITA_GAME_SS=1")
  set(_vita_pt_def)
  if(VITA_LANG STREQUAL "EN")
    set(_default_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_ss")
    set(_default_arm7_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_vita_arm7_ss")
  else()
    set(_default_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_ss_${_vita_lang_lc}")
    set(_default_arm7_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_vita_arm7_ss_${_vita_lang_lc}")
  endif()
  set(VITA_SCE_SYS_DIR "vita/sce_sys_ss")
else()
  project(pokeheartgold_vita C CXX ASM)
  set(VITA_APP_NAME "Pokemon HeartGold")
  set(VITA_TITLEID  "PKMNHG001")
  set(VITA_DATA_DIR "PKMNHG")
  set(VITA_GAME_DEF "VITA_GAME_HG=1")
  set(_vita_pt_def)
  if(VITA_LANG STREQUAL "EN")
    set(_default_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen")
    set(_default_arm7_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_vita_arm7")
  else()
    set(_default_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_hg_${_vita_lang_lc}")
    set(_default_arm7_dir "${CMAKE_CURRENT_SOURCE_DIR}/gen_vita_arm7_hg_${_vita_lang_lc}")
  endif()
  set(VITA_SCE_SYS_DIR "vita/sce_sys")
endif()

# Scope per-language address shifts and lang/version tags only to translation units that
# reference them so teakra, core, rcheevos, and frontend/main.cpp share ccache across languages.
set(_vita_shift_defs
  "VITA_MAIN_SHIFT=${VITA_MAIN_SHIFT}"
  "VITA_FIELD_SHIFT=${VITA_FIELD_SHIFT}"
  "VITA_BSS_SHIFT=${VITA_BSS_SHIFT}"
  "VITA_EARLY_SHIFT=${VITA_EARLY_SHIFT}"
)

if(DEFINED ENV{VITASDK})
  set(_vitasdk_dir "$ENV{VITASDK}")
else()
  get_filename_component(_vitasdk_share "${CMAKE_TOOLCHAIN_FILE}" DIRECTORY)
  set(_vitasdk_dir "${_vitasdk_share}/..")
endif()
include("${_vitasdk_dir}/share/vita.cmake" REQUIRED)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(VITA_VERSION "01.00" CACHE STRING "Vita PARAM.SFO APP_VER")
set(VITA_CPU_MHZ "444" CACHE STRING "Vita CPU clock in MHz")
set_property(CACHE VITA_CPU_MHZ PROPERTY STRINGS 333 444)
if(NOT VITA_CPU_MHZ MATCHES "^(333|444)$")
  message(FATAL_ERROR "VITA_CPU_MHZ must be 333 or 444")
endif()
set_property(SOURCE vita/vita_main.cpp APPEND PROPERTY COMPILE_DEFINITIONS
  "VITA_CPU_MHZ=${VITA_CPU_MHZ}"
  "VITA_LANG_STR=\"${VITA_LANG}\""
  "VITA_RELEASE_VERSION_STR=\"${VITA_RELEASE_VERSION}\""
)
# ATTRIBUTE2=12 requests extra physical main RAM mode on PS Vita.
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

set(SSR_GENERATED_DIR "${_default_gen_dir}" CACHE PATH "Static ARM9 generated sources")
if(NOT EXISTS "${SSR_GENERATED_DIR}/sources.cmake")
  message(FATAL_ERROR "Missing ${SSR_GENERATED_DIR}/sources.cmake; run tools/recomp.py first")
endif()

# Disable desktop/JIT/OpenGL4.3 melonDS features for PS Vita ARMv7 + vitaGL/SoftRenderer.
set(BUILD_QT_SDL OFF CACHE BOOL "" FORCE)
set(ENABLE_OGLRENDERER OFF CACHE BOOL "" FORCE)
set(ENABLE_JIT OFF CACHE BOOL "" FORCE)
set(ENABLE_JIT_PROFILING OFF CACHE BOOL "" FORCE)
set(ENABLE_GDBSTUB OFF CACHE BOOL "" FORCE)
set(ENABLE_LTO_RELEASE OFF CACHE BOOL "" FORCE)
set(ENABLE_LTO OFF CACHE BOOL "" FORCE)
# Avoid double-wrapping ccache when CMAKE_*_COMPILER_LAUNCHER is already configured.
if(CMAKE_C_COMPILER_LAUNCHER OR CMAKE_CXX_COMPILER_LAUNCHER)
  set(USE_CCACHE OFF CACHE BOOL "" FORCE)
endif()

add_subdirectory(melonDS EXCLUDE_FROM_ALL)
set_target_properties(core teakra PROPERTIES POSITION_INDEPENDENT_CODE OFF)
target_include_directories(core PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/vita"
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
)
target_compile_options(core PRIVATE
  $<$<COMPILE_LANGUAGE:C,CXX>:-O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math -fno-exceptions>
)
set_property(SOURCE melonDS/src/ARM.cpp melonDS/src/NDS.cpp TARGET_DIRECTORY core APPEND PROPERTY COMPILE_DEFINITIONS
  ${_vita_shift_defs}
  ${_vita_pt_def}
)

find_package(SDL2 REQUIRED)

# RetroAchievements C library.
file(GLOB RCHEEVOS_SOURCES
  frontend/thirdparty/rcheevos/src/*.c
  frontend/thirdparty/rcheevos/src/rapi/*.c
  frontend/thirdparty/rcheevos/src/rcheevos/*.c
  frontend/thirdparty/rcheevos/src/rhash/*.c
)
add_library(rcheevos STATIC ${RCHEEVOS_SOURCES})
target_include_directories(rcheevos PUBLIC frontend/thirdparty/rcheevos/include)
target_compile_definitions(rcheevos PRIVATE RC_CLIENT_SUPPORTS_HASH=1 RC_DISABLE_LUA=1)
target_compile_options(rcheevos PRIVATE -O2 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard)

# Minimal LZMA decompressor used by optional ROM patch support.
add_library(romhacks_lzma STATIC
  frontend/romhacks_lzma.c
  frontend/thirdparty/lzma/LzmaDec.c
  frontend/thirdparty/lzma/Lzma2Dec.c
)
target_include_directories(romhacks_lzma PRIVATE frontend/thirdparty/lzma)
target_compile_options(romhacks_lzma PRIVATE -O2 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard)

# Pre-generated native ARM9 translation units and binary section images.
include("${SSR_GENERATED_DIR}/sources.cmake")
set(RC_GEN_CPP_SRCS)
set(RC_TABLE_SRCS)
foreach(_src IN LISTS RC_GENERATED_SOURCES)
  if(_src MATCHES "rc_[0-9]+\\.cpp$")
    list(APPEND RC_GEN_CPP_SRCS "${_src}")
  else()
    list(APPEND RC_TABLE_SRCS "${_src}")
  endif()
endforeach()

option(SSR_VITA_ARM7_ASM "Use Track A direct AOT ARMv7-A .arm assembly chunks" ON)
set(SSR_ARM7_DIR "${_default_arm7_dir}" CACHE PATH "Direct ARMv7-A .S generated sources")

if(SSR_VITA_ARM7_ASM AND EXISTS "${SSR_ARM7_DIR}/sources_arm7.cmake")
  message(STATUS "[Track A] Using direct AOT ARMv7-A native assembly chunks from ${SSR_ARM7_DIR}")
  include("${SSR_ARM7_DIR}/sources_arm7.cmake")
  add_library(gamecode_pre STATIC ${RC_ARM7_COLD_PRE_SOURCES})
  add_library(gamecode_hot STATIC ${RC_ARM7_HOT_SOURCES})
  add_library(gamecode_post STATIC ${RC_ARM7_COLD_POST_SOURCES})
  foreach(_gtarget IN ITEMS gamecode_pre gamecode_hot gamecode_post)
    target_compile_options(${_gtarget} PRIVATE
      $<$<COMPILE_LANGUAGE:ASM>:-march=armv7-a -mfpu=neon -mfloat-abi=hard>
    )
  endforeach()
else()
  set(RC_PRE_SRCS)
  set(RC_POST_SRCS)
  set(RC_COLD_SRCS)
  foreach(_src IN LISTS RC_GEN_CPP_SRCS)
    get_filename_component(_base "${_src}" NAME_WE)
    string(REGEX REPLACE "^rc_0*" "" _idx "${_base}")
    if(_idx STREQUAL "")
      set(_idx 0)
    endif()
    if(_idx LESS_EQUAL 137)
      list(APPEND RC_PRE_SRCS "${_src}")
    elseif((_idx LESS_EQUAL 243) OR (_idx GREATER_EQUAL 305 AND _idx LESS_EQUAL 306) OR (_idx GREATER_EQUAL 313 AND _idx LESS_EQUAL 316) OR (_idx GREATER_EQUAL 348 AND _idx LESS_EQUAL 350) OR (_idx GREATER_EQUAL 458))
      list(APPEND RC_POST_SRCS "${_src}")
    else()
      list(APPEND RC_COLD_SRCS "${_src}")
    endif()
  endforeach()

  foreach(_gtarget IN ITEMS gamecode_pre gamecode_post gamecode_cold)
    if(_gtarget STREQUAL "gamecode_pre")
      add_library(${_gtarget} STATIC ${RC_PRE_SRCS})
    elseif(_gtarget STREQUAL "gamecode_post")
      add_library(${_gtarget} STATIC ${RC_POST_SRCS})
    else()
      add_library(${_gtarget} STATIC ${RC_COLD_SRCS})
    endif()
    target_include_directories(${_gtarget} PRIVATE
      runtime
      melonDS/src
      "${CMAKE_CURRENT_BINARY_DIR}/melonDS/src"
    )
    if(_gtarget STREQUAL "gamecode_pre")
      target_compile_options(${_gtarget} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-O2 -fno-unroll-loops -fno-align-functions -fno-align-loops -fno-align-jumps -fno-align-labels -mthumb -g0 -fno-exceptions -fno-rtti -fno-stack-protector -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-overflow>
      )
    else()
      target_compile_options(${_gtarget} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Os -mthumb -g0 -fno-exceptions -fno-rtti -fno-stack-protector -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-overflow>
      )
    endif()
  endforeach()
  target_precompile_headers(gamecode_pre PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/runtime/recomp_gen.h>
  )
  target_precompile_headers(gamecode_post PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/runtime/recomp_gen.h>
  )
  target_precompile_headers(gamecode_cold REUSE_FROM gamecode_post)
endif()

add_library(rc_hot_runtime STATIC
  runtime/recomp_rt.cpp
  runtime/recomp_mem.cpp
  runtime/recomp_fastmem.cpp
  runtime/recomp_hle.cpp
  runtime/rc_vita_fast.S
  runtime/rc_arm7_rt.S
)
target_compile_options(rc_hot_runtime PRIVATE
  $<$<COMPILE_LANGUAGE:ASM>:-march=armv7-a -mfpu=neon -mfloat-abi=hard>
)
target_include_directories(rc_hot_runtime PRIVATE
  melonDS/src
  frontend
  runtime
  vita
  "${CMAKE_CURRENT_BINARY_DIR}/melonDS/src"
  "${_vitasdk_dir}/arm-vita-eabi/include"
)
target_compile_definitions(rc_hot_runtime PRIVATE
  __vita__=1
  ${_vita_shift_defs}
  ${_vita_pt_def}
)
target_compile_options(rc_hot_runtime PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math -fno-exceptions -fno-rtti>
)

set_source_files_properties("${SSR_GENERATED_DIR}/rc_images.S" PROPERTIES
  LANGUAGE ASM
  COMPILE_FLAGS "-Wa,-I${SSR_GENERATED_DIR}"
)

# Runtime + Single-Screen Frontend + PS Vita Platform Layer.
set(VITA_FRONTEND_SOURCES
  frontend/main.cpp
  frontend/platform.cpp
  frontend/launcher_fonts.cpp
  frontend/launcher_cjk.cpp
  frontend/achievements.cpp
  frontend/achievements_http.cpp
  frontend/pokemon_hub.cpp
  frontend/hub_link.cpp
  frontend/trade_evolutions.cpp
  frontend/cloud_saves.cpp
  frontend/cloud_autosync.cpp
  frontend/theme_pack.cpp
  frontend/updater.cpp
  frontend/pokedaisy/pk_nds_call.cpp
  frontend/pokedaisy/pk_nds_field.cpp
  ${RC_TABLE_SRCS}
  "${SSR_GENERATED_DIR}/apps_table.cpp"
  vita/vita_main.cpp
  vita/vita_threads.cpp
  vita/vita_input.cpp
  vita/vita_sdl_gles2_fix.c
)

add_executable(${PROJECT_NAME} ${VITA_FRONTEND_SOURCES})
target_link_options(${PROJECT_NAME} PRIVATE -Wl,--wrap=GLES2_GetShader -Wl,--wrap=invoke_splashscreen -Wl,--wrap=vglInitExtended)

target_include_directories(${PROJECT_NAME} PRIVATE
  melonDS/src
  frontend
  runtime
  vita
  "${_vitasdk_dir}/arm-vita-eabi/include"
  "${_vitasdk_dir}/arm-vita-eabi/include/SDL2"
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
  SSR_NO_PNG=1
  SSR_RA_VERSION=\"1.0\"
  __vita__=1
  ${VITA_GAME_DEF}
  ${_vita_pt_def}
  VITA_TITLEID_STR=\"${VITA_TITLEID}\"
  VITA_DATA_DIR_STR=\"${VITA_DATA_DIR}\"
  VITA_APP_NAME_STR=\"${VITA_APP_NAME}\"
)

target_compile_options(${PROJECT_NAME} PRIVATE
  $<$<COMPILE_LANGUAGE:C,CXX>:-O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math -Wno-deprecated-declarations>
)

if(SSR_VITA_ARM7_ASM AND EXISTS "${SSR_ARM7_DIR}/sources_arm7.cmake")
  target_link_libraries(${PROJECT_NAME} PRIVATE
    gamecode_pre
    gamecode_hot
    rc_hot_runtime
    core
    gamecode_post
    rc_hot_runtime
    core
    rcheevos
    romhacks_lzma
    SDL2::SDL2main
    SDL2::SDL2-static
    curl
    mbedtls
    mbedx509
    mbedcrypto
    zstd
    z
    SceRtc_stub
    SceNet_stub
    SceNetCtl_stub
    SceSysmodule_stub
    m
  )
else()
  target_link_libraries(${PROJECT_NAME} PRIVATE
    gamecode_pre
    rc_hot_runtime
    core
    gamecode_post
    rc_hot_runtime
    core
    gamecode_cold
    rc_hot_runtime
    core
    rcheevos
    romhacks_lzma
    SDL2::SDL2main
    SDL2::SDL2-static
    curl
    mbedtls
    mbedx509
    mbedcrypto
    zstd
    z
    SceRtc_stub
    SceNet_stub
    SceNetCtl_stub
    SceSysmodule_stub
    m
  )
endif()

target_link_options(${PROJECT_NAME} PRIVATE "LINKER:--defsym=__sce_headroom=0x10000")

vita_create_self(eboot.bin ${PROJECT_NAME} UNSAFE)
if(NOT VITA_BUILD_SELF_ONLY)
  vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} eboot.bin
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
    FILE
      LICENSE LICENSE
      NOTICE NOTICE
      CREDITS_REPOS.md CREDITS_REPOS.md
      frontend/thirdparty/rcheevos/LICENSE licenses/rcheevos.txt
      frontend/LICENSE-Nunito.txt licenses/Nunito.txt
      LICENSE-Noto.txt licenses/Noto.txt
      frontend/fonts/FONT-LICENSES.txt licenses/fonts.txt
      docs/DejaVu-font-copyright.txt licenses/DejaVu.txt
      docs/FreeBIOS-license.txt licenses/FreeBIOS.txt
      docs/xxHash-license.txt licenses/xxHash.txt
      docs/stb-license.txt licenses/stb.txt
      docs/SDL2-license.txt licenses/SDL2.txt
      melonDS/src/fatfs/LICENSE.txt licenses/FatFs.txt
      melonDS/src/blip-buf/license.txt licenses/blip-buf.txt
      melonDS/src/teakra/LICENSE licenses/teakra.txt
      melonDS/src/tiny-AES-c/unlicense.txt licenses/tiny-AES-c.txt
      melonDS/src/net/libslirp/COPYRIGHT licenses/libslirp.txt
      frontend/pokedaisy/NOTICE licenses/PokeDaisy.txt
      ${VITA_SCE_SYS_DIR}/icon0.png sce_sys/icon0.png
      ${VITA_SCE_SYS_DIR}/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
      ${VITA_SCE_SYS_DIR}/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
      ${VITA_SCE_SYS_DIR}/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  )
endif()
