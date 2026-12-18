# Resolves hcomm headers and library for the TENT NPU URMA transport.
# Locate the real adapter only inside the CANN package selected by set_env.sh.
# No standalone HCOMM_* overrides, architecture guesses, or system fallbacks.
foreach(_hcomm_var
        HCOMM_INCLUDE_DIR
        HCOMM_LIBRARY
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

function(_hcomm_require_one description filename path_regex output_var)
  file(GLOB_RECURSE _candidates LIST_DIRECTORIES false
       "${_HCOMM_CANN_ROOT}/${filename}")
  if(NOT "${path_regex}" STREQUAL "")
    list(FILTER _candidates INCLUDE REGEX "${path_regex}")
  endif()

  # A package may expose the same file through more than one symlink.
  set(_real_candidates "")
  foreach(_candidate IN LISTS _candidates)
    get_filename_component(_real_candidate "${_candidate}" REALPATH)
    list(APPEND _real_candidates "${_real_candidate}")
  endforeach()
  list(REMOVE_DUPLICATES _real_candidates)
  set(_candidates "${_real_candidates}")

  list(LENGTH _candidates _candidate_count)
  if(NOT _candidate_count EQUAL 1)
    set(_candidate_text "<none>")
    if(_candidates)
      string(JOIN "\n  " _candidate_text ${_candidates})
    endif()
    message(FATAL_ERROR
            "Expected exactly one ${description} under CANN package "
            "${_HCOMM_CANN_ROOT}; found ${_candidate_count}:\n  "
            "${_candidate_text}")
  endif()
  list(GET _candidates 0 _result)
  set(${output_var} "${_result}" PARENT_SCOPE)
endfunction()

_hcomm_require_one("hcomm public header" hcomm_primitives.h
                   "/include/hcomm/hcomm_primitives\\.h$" _HCOMM_HEADER)
get_filename_component(HCOMM_INCLUDE_DIR "${_HCOMM_HEADER}" DIRECTORY)
foreach(_required_header hcomm_channel.h hcomm_res.h hcomm_res_defs.h)
  if(NOT EXISTS "${HCOMM_INCLUDE_DIR}/${_required_header}")
    message(FATAL_ERROR "Incomplete hcomm headers: "
                        "${HCOMM_INCLUDE_DIR}/${_required_header} is missing")
  endif()
endforeach()

_hcomm_require_one("ACL runtime header" acl_rt.h
                   "/include/acl/acl_rt\\.h$" _HCOMM_ACL_HEADER)
get_filename_component(_HCOMM_ACL_DIR "${_HCOMM_ACL_HEADER}" DIRECTORY)
get_filename_component(HCOMM_ACL_INCLUDE_DIR "${_HCOMM_ACL_DIR}" DIRECTORY)

_hcomm_require_one("securec header" securec.h "" _HCOMM_SECUREC_HEADER)
get_filename_component(HCOMM_SECUREC_INCLUDE_DIR
                       "${_HCOMM_SECUREC_HEADER}" DIRECTORY)

_hcomm_require_one("libhcomm.so" libhcomm.so "" HCOMM_LIBRARY)
_hcomm_require_one("libc_sec.so" libc_sec.so "" HCOMM_SEC_LIBRARY)

message(STATUS "CANN package: ${_HCOMM_CANN_ROOT}")
message(STATUS "Found hcomm headers: ${HCOMM_INCLUDE_DIR}")
message(STATUS "Found hcomm library: ${HCOMM_LIBRARY}")
message(STATUS "Found CANN ACL headers: ${HCOMM_ACL_INCLUDE_DIR}")
message(STATUS "Found securec headers: ${HCOMM_SECUREC_INCLUDE_DIR}")
message(STATUS "Found securec library: ${HCOMM_SEC_LIBRARY}")
