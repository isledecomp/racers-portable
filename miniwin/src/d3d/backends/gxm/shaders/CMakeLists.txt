# [library:3d] GXM shaders, laid out like isle-portable's: each .cg source sits next to the
# tracked .gxp it compiles to. With psp2cgc on the PATH (the Vita SDK's Cg compiler, not
# part of vitasdk) a changed .cg is recompiled and the tracked .gxp updated in place;
# without it the tracked .gxp is used and a .cg newer than its .gxp only warns. The
# binaries are embedded into the executable by gxm_shaders.s.

enable_language(ASM)

find_program(PSP2CGC NAMES ${CMAKE_CURRENT_SOURCE_DIR}/psp2cgc.exe psp2cgc.exe psp2cgc)

list(APPEND CGC_COMMON_FLAGS "-Wperf" "-cache" "-cachedir" "${CMAKE_CURRENT_BINARY_DIR}/cache" "-W4" "-Wsuppress=5206,5203")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/cache")

add_custom_target(gxm_shaders_compile)

macro(COMPILE_SHADER INPUT_CG OUTPUT_GXP PROFILE)
  set(EXTRA_FLAGS "${ARGN}")
  set(INPUT_CG_PATH "${CMAKE_CURRENT_SOURCE_DIR}/${INPUT_CG}")
  set(OUTPUT_GXP_PATH "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_GXP}")
  set(TRACKED_GXP_PATH "${CMAKE_CURRENT_SOURCE_DIR}/${OUTPUT_GXP}")

  if(PSP2CGC)
    if(EXISTS "${TRACKED_GXP_PATH}")
      file(COPY "${TRACKED_GXP_PATH}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
    add_custom_command(
      OUTPUT "${OUTPUT_GXP_PATH}"
      COMMAND "${PSP2CGC}" ${CGC_COMMON_FLAGS} -profile "${PROFILE}" ${EXTRA_FLAGS} "${INPUT_CG_PATH}" -o "${OUTPUT_GXP_PATH}"
      COMMAND ${CMAKE_COMMAND} -E copy "${OUTPUT_GXP_PATH}" "${TRACKED_GXP_PATH}"
      DEPENDS "${INPUT_CG_PATH}"
      COMMENT "Compiling ${INPUT_CG} -> ${OUTPUT_GXP} ${PROFILE} ${EXTRA_FLAGS}"
    )
  else()
    if(NOT EXISTS "${TRACKED_GXP_PATH}")
      message(FATAL_ERROR "missing shader ${TRACKED_GXP_PATH} (${INPUT_CG}), and psp2cgc was not found")
    endif()
    add_custom_command(
      OUTPUT "${OUTPUT_GXP_PATH}"
      COMMAND /usr/bin/env bash -c "if [ \"${INPUT_CG_PATH}\" -nt \"${TRACKED_GXP_PATH}\" ]; then echo 'warning: ${INPUT_CG} is newer than ${OUTPUT_GXP}, but psp2cgc was not found: the tracked .gxp is used as is' >&2; fi"
      COMMAND ${CMAKE_COMMAND} -E copy "${TRACKED_GXP_PATH}" "${OUTPUT_GXP_PATH}"
      DEPENDS "${INPUT_CG_PATH}" "${TRACKED_GXP_PATH}"
      VERBATIM
      COMMENT "Copy ${OUTPUT_GXP} (tracked) ${EXTRA_FLAGS}"
    )
  endif()
  set(TARGET_NAME "compile_${OUTPUT_GXP}")
  string(REPLACE "." "_" TARGET_NAME "${TARGET_NAME}")
  add_custom_target("${TARGET_NAME}" DEPENDS "${OUTPUT_GXP_PATH}")
  add_dependencies(gxm_shaders_compile "${TARGET_NAME}")
endmacro()

COMPILE_SHADER(tl.vert.cg tl.vert.gxp sce_vp_psp2)
COMPILE_SHADER(tl.frag.cg tl.color.frag.gxp sce_fp_psp2 -DTEXTURED=0)
COMPILE_SHADER(tl.frag.cg tl.texture.frag.gxp sce_fp_psp2 -DTEXTURED=1)

add_library(gxm_shaders STATIC gxm_shaders.s)
target_include_directories(gxm_shaders PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(gxm_shaders gxm_shaders_compile)
