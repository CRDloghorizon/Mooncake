# Resolves hcomm headers and library for the TENT NPU URMA transport.
# Locate the real adapter only inside the CANN package selected by set_env.sh.
# No standalone HCOMM_* overrides, architecture guesses, or system fallbacks.
foreach(_hcomm_var
        HCOMM_INCLUDE_DIR
        HCOMM_LIBRARY
        HCOMM_ASCENDCL_LIBRARY
        HCOMM_ACL_INCLUDE_DIR
        HCOMM_SECUREC_INCLUDE_DIR
        HCOMM_SEC_LIBRARY)
  unset(${_hcomm_var} CACHE)
  unset(${_hcomm_var})
endforeach()

if(NOT DEFINED ENV{ASCEND_HOME_PATH} OR "$ENV{ASCEND_HOME_PATH}" STREQUAL "")
  if(USE_NPU_URMA_MOCK)
    message(STATUS "ASCEND_HOME_PATH is not set; building the mock and "
                   "unavailable real hcomm adapters only")
    return()
  endif()
  message(FATAL_ERROR
          "The real npu_urma adapter requires the CANN environment. Source "
          "the set_env.sh from the CANN package being tested so that "
          "ASCEND_HOME_PATH identifies that package root.")
endif()

set(_HCOMM_CANN_ROOT "$ENV{ASCEND_HOME_PATH}")
if(NOT IS_DIRECTORY "${_HCOMM_CANN_ROOT}")
  message(FATAL_ERROR "ASCEND_HOME_PATH is not a directory: "
                      "${_HCOMM_CANN_ROOT}")
endif()
get_filename_component(_HCOMM_CANN_ROOT "${_HCOMM_CANN_ROOT}" REALPATH)
if(NOT EXISTS "${_HCOMM_CANN_ROOT}/set_env.sh")
  message(FATAL_ERROR "ASCEND_HOME_PATH does not identify a CANN package "
                      "root: ${_HCOMM_CANN_ROOT}/set_env.sh is missing")
endif()

# Match HIXL's package layout first: include/ and lib64 below the sourced CANN
# root. Recursive discovery is only a fallback for packages with another layout.
function(_hcomm_find_file description filename path_regex output_var)
  foreach(_preferred_dir IN LISTS ARGN)
    if(EXISTS "${_preferred_dir}/${filename}"
       AND NOT IS_DIRECTORY "${_preferred_dir}/${filename}")
      set(${output_var} "${_preferred_dir}/${filename}" PARENT_SCOPE)
      return()
    endif()
  endforeach()

  file(GLOB_RECURSE _candidates LIST_DIRECTORIES false
       "${_HCOMM_CANN_ROOT}/${filename}")
  if(NOT "${path_regex}" STREQUAL "")
    list(FILTER _candidates INCLUDE REGEX "${path_regex}")
  endif()

  # Keep the package-visible path while suppressing duplicate symlink targets.
  set(_unique_candidates "")
  set(_seen_real_paths "")
  foreach(_candidate IN LISTS _candidates)
    get_filename_component(_real_candidate "${_candidate}" REALPATH)
    list(FIND _seen_real_paths "${_real_candidate}" _seen_index)
    if(_seen_index EQUAL -1)
      list(APPEND _seen_real_paths "${_real_candidate}")
      list(APPEND _unique_candidates "${_candidate}")
    endif()
  endforeach()

  list(LENGTH _unique_candidates _candidate_count)
  if(_candidate_count EQUAL 0)
    message(FATAL_ERROR "${description} was not found under CANN package "
                        "${_HCOMM_CANN_ROOT}")
  endif()
  list(SORT _unique_candidates)

  set(_selected "")
  foreach(_preferred_dir IN LISTS ARGN)
    foreach(_candidate IN LISTS _unique_candidates)
      get_filename_component(_candidate_dir "${_candidate}" DIRECTORY)
      if(_candidate_dir STREQUAL "${_preferred_dir}")
        set(_selected "${_candidate}")
        break()
      endif()
    endforeach()
    if(NOT "${_selected}" STREQUAL "")
      break()
    endif()
  endforeach()
  if("${_selected}" STREQUAL "")
    list(GET _unique_candidates 0 _selected)
  endif()

  if(_candidate_count GREATER 1)
    string(JOIN "\n  " _candidate_text ${_unique_candidates})
    message(STATUS "Multiple ${description} candidates found under CANN "
                   "package; using ${_selected}. Candidates:\n  "
                   "${_candidate_text}")
  endif()
  set(${output_var} "${_selected}" PARENT_SCOPE)
endfunction()

_hcomm_find_file("hcomm public header" hcomm_primitives.h
                 "/include/hcomm/hcomm_primitives\\.h$" _HCOMM_HEADER
                 "${_HCOMM_CANN_ROOT}/include/hcomm")
get_filename_component(HCOMM_INCLUDE_DIR "${_HCOMM_HEADER}" DIRECTORY)
foreach(_required_header hcomm_channel.h hcomm_res.h hcomm_res_defs.h)
  if(NOT EXISTS "${HCOMM_INCLUDE_DIR}/${_required_header}")
    message(FATAL_ERROR "Incomplete hcomm headers: "
                        "${HCOMM_INCLUDE_DIR}/${_required_header} is missing")
  endif()
endforeach()

_hcomm_find_file("ACL runtime header" acl_rt.h
                 "/include/acl/acl_rt\\.h$" _HCOMM_ACL_HEADER
                 "${_HCOMM_CANN_ROOT}/include/acl")
get_filename_component(_HCOMM_ACL_DIR "${_HCOMM_ACL_HEADER}" DIRECTORY)
get_filename_component(HCOMM_ACL_INCLUDE_DIR "${_HCOMM_ACL_DIR}" DIRECTORY)

_hcomm_find_file("securec header" securec.h "" _HCOMM_SECUREC_HEADER
                 "${HCOMM_ACL_INCLUDE_DIR}" "${_HCOMM_CANN_ROOT}/include")
get_filename_component(HCOMM_SECUREC_INCLUDE_DIR
                       "${_HCOMM_SECUREC_HEADER}" DIRECTORY)

_hcomm_find_file("libhcomm.so" libhcomm.so "" HCOMM_LIBRARY
                 "${_HCOMM_CANN_ROOT}/lib64")
get_filename_component(_HCOMM_LIBRARY_DIR "${HCOMM_LIBRARY}" DIRECTORY)
_hcomm_find_file("libascendcl.so" libascendcl.so "" HCOMM_ASCENDCL_LIBRARY
                 "${_HCOMM_CANN_ROOT}/lib64" "${_HCOMM_LIBRARY_DIR}")
_hcomm_find_file("libc_sec.so" libc_sec.so "" HCOMM_SEC_LIBRARY
                 "${_HCOMM_CANN_ROOT}/lib64" "${_HCOMM_LIBRARY_DIR}")

message(STATUS "CANN package: ${_HCOMM_CANN_ROOT}")
message(STATUS "Found hcomm headers: ${HCOMM_INCLUDE_DIR}")
message(STATUS "Found hcomm library: ${HCOMM_LIBRARY}")
message(STATUS "Found AscendCL library: ${HCOMM_ASCENDCL_LIBRARY}")
message(STATUS "Found CANN ACL headers: ${HCOMM_ACL_INCLUDE_DIR}")
message(STATUS "Found securec headers: ${HCOMM_SECUREC_INCLUDE_DIR}")
message(STATUS "Found securec library: ${HCOMM_SEC_LIBRARY}")
