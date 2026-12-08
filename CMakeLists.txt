cmake_minimum_required(VERSION 3.25...4.2 FATAL_ERROR)

project(racers-portable LANGUAGES CXX C VERSION 0.1)

if (VITA)
  # arm-vita-eabi-gcc defaults to AAPCS short enums (sizeof(enum) 1 or 2 when the values
  # fit); MSVC and every other target the decomp runs on use 4 bytes. Struct layouts the
  # game depends on, and the miniwin ABI, need the same choice everywhere, SDL included.
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-short-enums")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-short-enums")
  # The SDK's prebuilt libraries carry the variable-size tag; nothing crosses that
  # boundary inside a struct, so the per-object linker warning is noise.
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--no-enum-size-warning")
endif()

if (CMAKE_VERSION VERSION_GREATER_EQUAL "4.5")
  cmake_diagnostic(DEMOTE CMD_NON_TARGET_DIRECTIVE WARN)
endif()

if (EMSCRIPTEN)
  add_compile_options(-pthread -gsource-map)
  add_link_options(
    -sUSE_WEBGL2=1
    -sMIN_WEBGL_VERSION=2
    -sMAX_WEBGL_VERSION=2
    -sGL_ENABLE_GET_PROC_ADDRESS=1
    -sALLOW_MEMORY_GROWTH=1
    -sINITIAL_MEMORY=128mb
    -sMAXIMUM_MEMORY=2gb
    -pthread
    -sPROXY_TO_PTHREAD=1
    -sOFFSCREENCANVAS_SUPPORT=1
    -sPTHREAD_POOL_SIZE_STRICT=0
    -sFORCE_FILESYSTEM=1
    -sWASMFS=1
    -sEXIT_RUNTIME=1
    -sABORT_ON_WASM_EXCEPTIONS=1
    # Blocking game loop yields to the browser each frame via asyncify (SDL's
    # SwapWindow/SDL_Delay call emscripten_sleep).
    -sASYNCIFY=1
    -g2
    -gsource-map
  )
  set(SDL_PTHREADS ON CACHE BOOL "Enable SDL pthreads" FORCE)
endif()

include(CheckCXXSourceCompiles)
include(CMakeDependentOption)
include(FetchContent)
include(GenerateExportHeader)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

# The decomp sources predate type-based alias analysis and rely on MSVC 6.0
# semantics — e.g. GolList's overlapped head/sentinel pseudo-links alias
# GolListLink and GolList fields onto the same memory. TBAA-driven reordering
# corrupts those structures at -O1 and above, so build everything the way the
# original compiler understood the code.
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-fno-strict-aliasing)
endif()

if (MINGW)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -static -static-libgcc -static-libstdc++")
endif()

option(RACERS_BUILD_APP "Build LEGORacers application" ON)
option(RACERS_ASAN "Enable Address Sanitizer" OFF)
option(RACERS_UBSAN "Enable Undefined Behavior Sanitizer" OFF)
option(RACERS_WERROR "Treat warnings as errors" OFF)
option(ENABLE_CLANG_TIDY "Enable clang-tidy")
option(DOWNLOAD_DEPENDENCIES "Download dependencies" ON)
set(RACERS_EMSCRIPTEN_HOST "" CACHE STRING "Host URL for Emscripten data streaming (e.g., https://example.com)")
# Vita homebrew links statically (no shared-library loader for app code), like isle-portable.
cmake_dependent_option(BUILD_SHARED_LIBS "Build goldp as a shared library" ON "NOT EMSCRIPTEN;NOT VITA" OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}" CACHE PATH "Directory where to put executables and dll")

if (NOT DEFINED CMAKE_POSITION_INDEPENDENT_CODE AND NOT VITA)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

if (ENABLE_CLANG_TIDY)
  find_program(CLANG_TIDY_BIN NAMES "clang-tidy")
  set(CMAKE_C_CLANG_TIDY "${CLANG_TIDY_BIN}")
  set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_BIN}")
endif()

if (RACERS_ASAN)
  add_compile_options(-fsanitize=address)
  add_link_options(-fsanitize=address)
endif()

if (RACERS_UBSAN)
  add_compile_options(-fsanitize=undefined)
  add_link_options(-fsanitize=undefined)
endif()

if (RACERS_WERROR)
  if (MSVC)
    add_compile_options(/WX)
  else()
    add_compile_options(-Werror)
  endif()
endif()

# --- SDL3 ---
if (DOWNLOAD_DEPENDENCIES)
  set(RACERS_SDL3_GIT_REPO "https://github.com/libsdl-org/SDL.git" CACHE STRING "Git repository for SDL3")
  set(RACERS_SDL3_GIT_TAG "release-3.4.18" CACHE STRING "Git tag for SDL3")
  set(SDL_TEST_LIBRARY OFF)
  set(SDL_TESTS OFF)
  set(SDL_EXAMPLES OFF)
  FetchContent_Declare(
    SDL3
    GIT_REPOSITORY "${RACERS_SDL3_GIT_REPO}"
    GIT_TAG "${RACERS_SDL3_GIT_TAG}"
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(SDL3)
else()
  find_package(SDL3 REQUIRED CONFIG)
endif()

add_subdirectory(3rdparty)
add_subdirectory(miniwin)

# --- Decompiled game code ---
#
# The decompilation project (git remote 'racers') is the source of truth for these
# directories; every source file participates in the build, so upstream file additions are
# picked up automatically by the globs below.
file(GLOB_RECURSE COMMON_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/common/src/*.cpp")
file(GLOB_RECURSE GOLDP_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/GolDP/src/*.cpp")
file(GLOB_RECURSE LEGORACERS_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/LEGORacers/src/*.cpp")

# The software rasterizer is hand-written x86 assembly and largely unimplemented in the
# decompilation; the port is hardware-accelerated only (for now) and never advertises a
# software device.
list(REMOVE_ITEM GOLDP_SOURCES
  "${CMAKE_SOURCE_DIR}/GolDP/src/render/golrasterizers1.cpp"
  "${CMAKE_SOURCE_DIR}/GolDP/src/render/golrasterizers2.cpp"
  "${CMAKE_SOURCE_DIR}/GolDP/src/render/golsoftwarerenderer.cpp"
)
list(APPEND GOLDP_SOURCES "${CMAKE_SOURCE_DIR}/GolDP/portable/golsoftwarerendererstub.cpp")

# COM GUID storage is provided by miniwin.
list(REMOVE_ITEM LEGORACERS_SOURCES "${CMAKE_SOURCE_DIR}/LEGORacers/src/app/guids.cpp")

# GolDP.dll ("Gol" renderer backend), linked directly instead of LoadLibrary'd.
#
# common/ is compiled into BOTH goldp and legoracers (with different BUILDING_* defines) so
# each original Win32 binary is self-contained. On desktop goldp is a separate shared library,
# so the two common/ copies never clash. On the web everything links into ONE module, so
# common/ must appear exactly once or wasm-ld reports ~960 duplicate symbols. There it is
# compiled only into legoracers (with both BUILDING_* defines, see below) and goldp omits it,
# resolving those symbols at the final link. The GolImport search-path round-trip that assumes
# two separate globals is a no-op in racers (search paths are only ever populated by that
# round-trip and start empty), so a single shared common/ is safe. The same applies to any
# static build (Vita, or BUILD_SHARED_LIBS=OFF on desktop): one binary, one common/ copy.
if (NOT BUILD_SHARED_LIBS)
  add_library(goldp ${GOLDP_SOURCES})
else()
  add_library(goldp ${GOLDP_SOURCES} ${COMMON_SOURCES})
endif()
target_compile_definitions(goldp PRIVATE BUILDING_GOL)
target_include_directories(goldp PRIVATE
  "${PROJECT_SOURCE_DIR}/GolDP/include"
  "${PROJECT_SOURCE_DIR}/GolDP"
  "${PROJECT_SOURCE_DIR}/common/include"
  "${PROJECT_SOURCE_DIR}/util"
)
generate_export_header(goldp BASE_NAME GOLDP EXPORT_MACRO_NAME GOLDP_EXPORT_INNER EXPORT_FILE_NAME "${CMAKE_CURRENT_BINARY_DIR}/goldp_export_inner.h")
target_include_directories(goldp PUBLIC "${CMAKE_CURRENT_BINARY_DIR}" "${PROJECT_SOURCE_DIR}/GolDP")
set_property(TARGET goldp PROPERTY C_VISIBILITY_PRESET hidden)
set_property(TARGET goldp PROPERTY CXX_VISIBILITY_PRESET hidden)
target_link_libraries(goldp PRIVATE miniwin SDL3::SDL3)
if (WIN32 AND BUILD_SHARED_LIBS)
  target_sources(goldp PRIVATE GolDP/GolDP.def)
endif()
set_property(TARGET goldp PROPERTY OUTPUT_NAME "GolDP")

# LEGORacers.exe
if (RACERS_BUILD_APP)
  add_executable(legoracers WIN32 ${LEGORACERS_SOURCES} ${COMMON_SOURCES})
  target_compile_definitions(legoracers PRIVATE BUILDING_LEGORACERS DIRECTINPUT_VERSION=0x500)
  target_include_directories(legoracers PRIVATE
    "${PROJECT_SOURCE_DIR}/LEGORacers/include"
    "${PROJECT_SOURCE_DIR}/LEGORacers"
    "${PROJECT_SOURCE_DIR}/common/include"
    "${PROJECT_SOURCE_DIR}/util"
    "${PROJECT_SOURCE_DIR}/GolDP/include"
  )
  target_link_libraries(legoracers PRIVATE goldp miniwin indeo5 SDL3::SDL3)

  # The decomp headers use MSVC-isms (calling conventions, #pragma warning) that
  # compat.h neutralizes; not every header includes it, so inject it up front for
  # the decomp code. Scoped to these targets: C libraries must not see its C++
  # macros.
  if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(legoracers PRIVATE -include "${CMAKE_SOURCE_DIR}/util/compat.h")
    target_compile_options(goldp PRIVATE -include "${CMAKE_SOURCE_DIR}/util/compat.h")
    # The decomp was built with MSVC on x86, where plain `char` is signed; LegoS8 and
    # route/collision data depend on it. GCC on most ARM targets (Linux aarch64/armhf)
    # defaults to unsigned char, which silently corrupts that data; vitasdk's GCC happens
    # to default to signed, so this only makes it explicit there. No-op on x86 and macOS.
    target_compile_options(legoracers PRIVATE -fsigned-char)
    target_compile_options(goldp PRIVATE -fsigned-char)
  endif()
  if (WIN32)
    target_sources(legoracers PRIVATE LEGORacers/racers.rc)
    set_property(SOURCE LEGORacers/racers.rc APPEND PROPERTY OBJECT_DEPENDS "${PROJECT_SOURCE_DIR}/LEGORacers/resources/racers.ico")
  endif()
  set_property(TARGET legoracers PROPERTY OUTPUT_NAME "LEGORacers")

  if (NOT BUILD_SHARED_LIBS)
    # common/ is compiled only here in static builds (goldp omits it — see the goldp note).
    # Define BUILDING_GOL alongside BUILDING_LEGORACERS so the single shared common/ copy
    # contains every symbol both sides need (SetGolImport + CreateGolImport,
    # GolStream::ClearSearchPaths, ...). No app/dll source branches on BUILDING_GOL and no
    # common/ class puts a member or vtable behind it, so class layouts are unchanged.
    # RACERS_STATIC_GOLDP marks the single-binary layout for the few exe-side functions
    # that GolDP also defines (see LEGORacers/src/model/goltexturelist.cpp).
    target_compile_definitions(legoracers PRIVATE BUILDING_GOL RACERS_STATIC_GOLDP)
  endif()

  if (EMSCRIPTEN)
    # Web build: stream game data (WASMFS fetch) + persist saves (OPFS), emit an HTML shell
    # (shell.html -- it also maps the URL query string into argv so launch options can be
    # exercised from the address bar), and define the streamed-data host.
    target_sources(legoracers PRIVATE LEGORacers/emscripten/filesystem.cpp)
    target_compile_definitions(legoracers PRIVATE "RACERS_EMSCRIPTEN_HOST=\"${RACERS_EMSCRIPTEN_HOST}\"")
    set_property(TARGET legoracers PROPERTY SUFFIX ".html")
    target_link_options(legoracers PRIVATE "SHELL:--shell-file ${CMAKE_SOURCE_DIR}/LEGORacers/emscripten/shell.html")
    set_property(TARGET legoracers APPEND PROPERTY LINK_DEPENDS "${CMAKE_SOURCE_DIR}/LEGORacers/emscripten/shell.html")
  endif()

  if (VITA)
    # PlayStation Vita: build a .vpk from the executable (vitasdk's vita.cmake helpers),
    # mirroring isle-portable. UNSAFE lets the app use extended memory and the GPU driver.
    include("${VITASDK}/share/vita.cmake" REQUIRED)
    target_link_libraries(legoracers PRIVATE ScePower_stub SceCommonDialog_stub SceIme_stub)
    set(RACERS_VITA_TITLEID "LEGORACER" CACHE STRING "Vita title id (9 characters)")
    set(RACERS_VITA_VERSION "01.00" CACHE STRING "Vita app version (XX.YY)")
    # vita_create_self resolves a target to <bindir>/<target name>, so the ELF must carry
    # the target's name here (the packaged file is eboot.bin anyway).
    set_property(TARGET legoracers PROPERTY OUTPUT_NAME "legoracers")
    vita_create_self(LEGORacers.self legoracers UNSAFE)
    set(RACERS_VITA_SCE_SYS_FILES)
    file(GLOB_RECURSE RACERS_VITA_SCE_SYS_SRC "${PROJECT_SOURCE_DIR}/packaging/vita/sce_sys/*")
    foreach(FILE ${RACERS_VITA_SCE_SYS_SRC})
      file(RELATIVE_PATH REL_FILE "${PROJECT_SOURCE_DIR}/packaging/vita/" "${FILE}")
      list(APPEND RACERS_VITA_SCE_SYS_FILES FILE "${FILE}" "${REL_FILE}")
    endforeach()
    # Prebuilt GXM shaders (harvested from the on-device compiler's cache) ship in the
    # VPK, so libshacccg.suprx is only needed when a shader source changes.
    file(GLOB RACERS_VITA_GXP "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/backends/gxm/shaders/*.gxp")
    foreach(FILE ${RACERS_VITA_GXP})
      get_filename_component(GXP_NAME "${FILE}" NAME)
      list(APPEND RACERS_VITA_SCE_SYS_FILES FILE "${FILE}" "shaders/${GXP_NAME}")
    endforeach()
    vita_create_vpk(LEGORacers.vpk ${RACERS_VITA_TITLEID} LEGORacers.self
      VERSION ${RACERS_VITA_VERSION}
      NAME "LEGO Racers"
      ${RACERS_VITA_SCE_SYS_FILES}
    )
  endif()
endif()

find_program(CLANGFORMAT_BIN NAMES clang-format)
if (EXISTS "${CLANGFORMAT_BIN}")
  execute_process(COMMAND "${CLANGFORMAT_BIN}" --version
    OUTPUT_VARIABLE "CLANGFORMAT_VERSION_OUTPUT"
    RESULT_VARIABLE "CLANGFORMAT_RESULT"
  )
  if (CLANGFORMAT_RESULT EQUAL 0 AND CLANGFORMAT_VERSION_OUTPUT MATCHES "version ([0-9\\.]+)")
    set(CLANGFORMAT_VERSION "${CMAKE_MATCH_1}")
    set(CLANGFORMAT_VERSION_REQUIRED "17.0")
    message(DEBUG "Found clang-format version ${CLANGFORMAT_VERSION} (needs ${CLANGFORMAT_VERSION_REQUIRED}")
    if (CLANGFORMAT_VERSION VERSION_GREATER_EQUAL "${CLANGFORMAT_VERSION_REQUIRED}")
      file(GLOB_RECURSE racers_sources CONFIGURE_DEPENDS
        "${PROJECT_SOURCE_DIR}/LEGORacers/*.cpp"
        "${PROJECT_SOURCE_DIR}/LEGORacers/*.h"
        "${PROJECT_SOURCE_DIR}/GolDP/*.cpp"
        "${PROJECT_SOURCE_DIR}/GolDP/*.h"
        "${PROJECT_SOURCE_DIR}/common/*.cpp"
        "${PROJECT_SOURCE_DIR}/common/*.h"
        "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/backends/opengl3/*.h"
        "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/backends/opengl3/*.cpp"
        "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/backends/opengles3/*.h"
        "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/backends/opengles3/*.cpp"
        "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/*.h"
        "${PROJECT_SOURCE_DIR}/miniwin/src/d3d/*.cpp"
        "${PROJECT_SOURCE_DIR}/miniwin/src/ddraw/*.h"
        "${PROJECT_SOURCE_DIR}/miniwin/src/ddraw/*.cpp"
        "${PROJECT_SOURCE_DIR}/miniwin/src/dinput/*.cpp"
        "${PROJECT_SOURCE_DIR}/miniwin/src/dsound/*.cpp"
        "${PROJECT_SOURCE_DIR}/miniwin/src/internal/*.h"
        "${PROJECT_SOURCE_DIR}/miniwin/src/windows/*.cpp"
      )
      string(REPLACE ";" "\n" racers_sources_lines "${racers_sources}")
      file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/racers_sources.txt" "${racers_sources_lines}\n")
      add_custom_target(clang-format ${CLANGFORMAT_BIN} -i "--files=${CMAKE_CURRENT_BINARY_DIR}/racers_sources.txt")
    endif()
  endif()
endif()

find_library(CLANG_LIBRARY NAMES "clang" DOC "libclang from host (NOT target) system")
find_package(Python3 COMPONENTS Interpreter QUIET)
if (CLANG_LIBRARY AND TARGET Python3::Interpreter)
  add_custom_target(ncc
    Python3::Interpreter "${PROJECT_SOURCE_DIR}/tools/ncc/ncc.py"
      --clang-lib "${CLANG_LIBRARY}"
      --recurse
      --style tools/ncc/ncc.style
      --skip tools/ncc/skip.yml
      --definition DEFINE_GUID PASCAL WINAPI FAR BOOL CALLBACK HWND__=HWND SDLCALL GOLDP_EXPORT_INNER=
      --include
        util
        LEGORacers/include
        LEGORacers
        GolDP/include
        GolDP
        common/include
        common
      --exclude
        LEGORacers/src/app/main.cpp
        LEGORacers/emscripten/filesystem.cpp
        LEGORacers/emscripten/filesystem.h
        LEGORacers/src/video/avireader.cpp
        LEGORacers/src/video/videoplayer.cpp
        LEGORacers/include/video/avireader.h
      --path LEGORacers GolDP common
    COMMENT "Verifying naming conventions (ncc)"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
