function(configure_npr_shaderc)
  include(ExternalProject)
  find_package(Git REQUIRED)

  include(${CMAKE_SOURCE_DIR}/build_files/build_environment/cmake/versions.cmake)

  set(spirv_patch_dir "${CMAKE_SOURCE_DIR}/build_files/build_environment/patches")
  set(spirv_patches
    "${spirv_patch_dir}/spirv_tools_6962.diff"
    "${spirv_patch_dir}/spirv_tools_compact_oversized_ids.diff"
    "${spirv_patch_dir}/spirv_tools_skip_early_redundancy_elim.diff"
    "${spirv_patch_dir}/spirv_tools_ssa_rewrite_perf.diff"
    "${spirv_patch_dir}/spirv_tools_sroa_fold_composites.diff"
    "${spirv_patch_dir}/spirv_tools_redundancy_elim_dfs.diff"
  )
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${spirv_patches})
  set(spirv_patch_hashes "")
  foreach(patch IN LISTS spirv_patches)
    file(SHA256 "${patch}" patch_hash)
    string(APPEND spirv_patch_hashes "${patch_hash}")
  endforeach()
  string(SHA256 shaderc_patch_hash "${spirv_patch_hashes}")
  string(SUBSTRING "${shaderc_patch_hash}" 0 12 shaderc_patch_hash)
  set(shaderc_build_root "${CMAKE_BINARY_DIR}/shaderc")

  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
  endif()

  set(shaderc_patch_script "${shaderc_build_root}/apply_spirv_patches.cmake")
  file(CONFIGURE OUTPUT "${shaderc_patch_script}" CONTENT [=[
set(_patches "")
set(_after_sep FALSE)
math(EXPR _last_arg "${CMAKE_ARGC} - 1")
foreach(_i RANGE 0 ${_last_arg})
  set(_arg "${CMAKE_ARGV${_i}}")
  if(_after_sep)
    list(APPEND _patches "${_arg}")
  elseif(_arg STREQUAL "--")
    set(_after_sep TRUE)
  endif()
endforeach()

if(NOT GIT_EXECUTABLE)
  message(FATAL_ERROR "apply_spirv_patches.cmake: GIT_EXECUTABLE is required")
endif()
if(NOT SOURCE_DIR OR NOT EXISTS "${SOURCE_DIR}")
  message(FATAL_ERROR "apply_spirv_patches.cmake: SOURCE_DIR does not exist: ${SOURCE_DIR}")
endif()
if(NOT PATCH_HASH)
  message(FATAL_ERROR "apply_spirv_patches.cmake: PATCH_HASH is required")
endif()
if(NOT _patches)
  message(FATAL_ERROR "apply_spirv_patches.cmake: no patch files provided after '--'")
endif()

set(_marker "${SOURCE_DIR}/.npr_patches_applied")
if(EXISTS "${_marker}")
  file(READ "${_marker}" _applied_hash)
  string(STRIP "${_applied_hash}" _applied_hash)
  if(_applied_hash STREQUAL "${PATCH_HASH}")
    message(STATUS "SPIRV-Tools patches (${PATCH_HASH}) already marked applied; skipping.")
    return()
  endif()
endif()

set(_touched_files "")
foreach(_patch IN LISTS _patches)
  if(NOT EXISTS "${_patch}")
    message(FATAL_ERROR "apply_spirv_patches.cmake: patch file not found: ${_patch}")
  endif()
  file(STRINGS "${_patch}" _headers REGEX "^(\\+\\+\\+|---) [ab]/")
  foreach(_hdr IN LISTS _headers)
    string(REGEX REPLACE "^(\\+\\+\\+|---) [ab]/([^\t]+).*$" "\\2" _rel "${_hdr}")
    string(STRIP "${_rel}" _rel)
    if(_rel AND NOT _rel STREQUAL "/dev/null")
      list(APPEND _touched_files "${_rel}")
    endif()
  endforeach()
endforeach()
list(REMOVE_DUPLICATES _touched_files)

function(_copy_touched_to_stage stage_dir)
  file(REMOVE_RECURSE "${stage_dir}")
  file(MAKE_DIRECTORY "${stage_dir}")
  foreach(_rel IN LISTS _touched_files)
    set(_src "${SOURCE_DIR}/${_rel}")
    if(EXISTS "${_src}")
      set(_dst "${stage_dir}/${_rel}")
      get_filename_component(_dst_dir "${_dst}" DIRECTORY)
      file(MAKE_DIRECTORY "${_dst_dir}")
      file(COPY_FILE "${_src}" "${_dst}")
    endif()
  endforeach()
endfunction()

set(_stage_dir "${SOURCE_DIR}/.npr_patch_verify_tmp")

# Attempt A: verify forward sequential application in a temporary staging copy.
_copy_touched_to_stage("${_stage_dir}")
set(_forward_ok TRUE)
set(_forward_err "")
foreach(_patch IN LISTS _patches)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" apply --ignore-space-change "${_patch}"
    WORKING_DIRECTORY "${_stage_dir}"
    RESULT_VARIABLE _res
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
  )
  if(NOT _res EQUAL 0)
    set(_forward_ok FALSE)
    set(_forward_err "patch=${_patch} exit=${_res}\n${_out}${_err}")
    break()
  endif()
endforeach()
file(REMOVE_RECURSE "${_stage_dir}")

if(_forward_ok)
  foreach(_patch IN LISTS _patches)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" apply --ignore-space-change "${_patch}"
      WORKING_DIRECTORY "${SOURCE_DIR}"
      RESULT_VARIABLE _res
      OUTPUT_VARIABLE _out
      ERROR_VARIABLE _err
    )
    if(NOT _res EQUAL 0)
      message(FATAL_ERROR "apply_spirv_patches.cmake: failed to apply ${_patch} (exit=${_res}):\n${_out}${_err}")
    endif()
  endforeach()
  file(WRITE "${_marker}" "${PATCH_HASH}\n")
  message(STATUS "Applied SPIRV-Tools patches (${PATCH_HASH}).")
  return()
endif()

# Attempt B: verify reverse-stack unapplication in a temporary staging copy (already patched tree).
_copy_touched_to_stage("${_stage_dir}")
set(_rev_patches "${_patches}")
list(REVERSE _rev_patches)
set(_reverse_ok TRUE)
set(_reverse_err "")
foreach(_patch IN LISTS _rev_patches)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" apply --reverse --ignore-space-change "${_patch}"
    WORKING_DIRECTORY "${_stage_dir}"
    RESULT_VARIABLE _res
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
  )
  if(NOT _res EQUAL 0)
    set(_reverse_ok FALSE)
    set(_reverse_err "patch=${_patch} exit=${_res}\n${_out}${_err}")
    break()
  endif()
endforeach()
file(REMOVE_RECURSE "${_stage_dir}")

if(_reverse_ok)
  file(WRITE "${_marker}" "${PATCH_HASH}\n")
  message(STATUS "SPIRV-Tools patches (${PATCH_HASH}) already applied; skipping.")
  return()
endif()

message(FATAL_ERROR
  "apply_spirv_patches.cmake: SPIRV-Tools source state matches neither unpatched nor patched (${PATCH_HASH}).\n"
  "Forward check failed:\n${_forward_err}\n"
  "Reverse check failed:\n${_reverse_err}"
)
]=] @ONLY)

  foreach(dep SPIRV_HEADERS SPIRV_TOOLS SHADERC_GLSLANG)
    string(TOLOWER "${dep}" dep_name)
    set(dep_patch PATCH_COMMAND "")
    set(dep_source "${shaderc_build_root}/${dep_name}")
    if(dep STREQUAL "SPIRV_TOOLS")
      string(APPEND dep_source "-${shaderc_patch_hash}")
      set(dep_patch
        PATCH_COMMAND
          "${CMAKE_COMMAND}"
          "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
          "-DSOURCE_DIR=${dep_source}"
          "-DPATCH_HASH=${shaderc_patch_hash}"
          -P "${shaderc_patch_script}"
          -- ${spirv_patches}
      )
    endif()
    ExternalProject_Add(npr_${dep_name}
      PREFIX "${shaderc_build_root}/${dep_name}-project"
      SOURCE_DIR "${dep_source}"
      URL "${${dep}_URI}"
      URL_HASH "${${dep}_HASH_TYPE}=${${dep}_HASH}"
      DOWNLOAD_DIR "${shaderc_build_root}/downloads"
      DOWNLOAD_NAME "${${dep}_FILE}"
      ${dep_patch}
      CONFIGURE_COMMAND ""
      BUILD_COMMAND ""
      INSTALL_COMMAND ""
      EXCLUDE_FROM_ALL TRUE
    )
    set(shaderc_${dep}_source "${dep_source}")
  endforeach()

  set(shaderc_runtime_dir "${shaderc_build_root}/bin")
  set(shaderc_library "${shaderc_runtime_dir}/shaderc_shared.lib")
  string(REPLACE "$<$<CONFIG:Debug>:_d>" "" shaderc_python "${PYTHON_EXECUTABLE}")
  ExternalProject_Add(npr_shaderc
    PREFIX "${shaderc_build_root}/project"
    URL "${SHADERC_URI}"
    URL_HASH "${SHADERC_HASH_TYPE}=${SHADERC_HASH}"
    DOWNLOAD_DIR "${shaderc_build_root}/downloads"
    DOWNLOAD_NAME "${SHADERC_FILE}"
    DEPENDS npr_spirv_headers npr_spirv_tools npr_shaderc_glslang
    CMAKE_ARGS
      -DCMAKE_BUILD_TYPE=Release
      "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
      "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
      -DCMAKE_CXX_FLAGS=/Zc:__cplusplus
      "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE=${shaderc_runtime_dir}"
      "-DCMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELEASE=${shaderc_runtime_dir}"
      "-DPython_EXECUTABLE=${shaderc_python}"
      "-DPython3_EXECUTABLE=${shaderc_python}"
      -DSHADERC_SKIP_TESTS=ON
      -DSHADERC_SKIP_EXAMPLES=ON
      -DSHADERC_SKIP_EXECUTABLES=ON
      -DSHADERC_ENABLE_SHARED_CRT=ON
      "-DSHADERC_SPIRV_HEADERS_DIR=${shaderc_SPIRV_HEADERS_source}"
      "-DSHADERC_SPIRV_TOOLS_DIR=${shaderc_SPIRV_TOOLS_source}"
      "-DSHADERC_GLSLANG_DIR=${shaderc_SHADERC_GLSLANG_source}"
    BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> --config Release --target shaderc_shared --parallel 4
    BUILD_BYPRODUCTS "${shaderc_library}" "${shaderc_runtime_dir}/shaderc_shared.dll"
    INSTALL_COMMAND ""
    EXCLUDE_FROM_ALL TRUE
  )

  set(SHADERC_RUNTIME_DIR "${shaderc_runtime_dir}" PARENT_SCOPE)
  set(SHADERC_LIBRARY "${shaderc_library}" PARENT_SCOPE)
  set(SHADERC_LIBRARIES "${shaderc_library}" PARENT_SCOPE)
endfunction()
