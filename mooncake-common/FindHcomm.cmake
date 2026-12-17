# Resolves hcomm headers and library for the TENT NPU URMA transport.
#
# HCOMM_INCLUDE_DIR and HCOMM_LIBRARY may be passed explicitly. When left
# empty they are resolved from the CANN environment exported by set_env.sh
# (ASCEND_HOME_PATH, ASCEND_TOOLKIT_HOME, ASCEND_OPP_PATH, ...), so an
# installation under a custom prefix is found without extra flags. The
# default paths are only a last resort, after the environment variables.

set(_hcomm_roots "")
if(DEFINED ENV{HCOMM_ROOT} AND NOT "$ENV{HCOMM_ROOT}" STREQUAL "")
  list(APPEND _hcomm_roots "$ENV{HCOMM_ROOT}")
endif()
foreach(_hcomm_env_var
        ASCEND_HOME_PATH
        ASCEND_TOOLKIT_HOME
        ASCEND_CANN_PACKAGE_PATH
        ASCEND_AICPU_PATH)
  if(DEFINED ENV{${_hcomm_env_var}}
     AND NOT "$ENV{${_hcomm_env_var}}" STREQUAL "")
    list(APPEND _hcomm_roots "$ENV{${_hcomm_env_var}}")
  endif()
endforeach()
if(DEFINED ENV{ASCEND_OPP_PATH} AND NOT "$ENV{ASCEND_OPP_PATH}" STREQUAL "")
  get_filename_component(_hcomm_opp_root "$ENV{ASCEND_OPP_PATH}" DIRECTORY)
  list(APPEND _hcomm_roots "${_hcomm_opp_root}")
endif()
list(APPEND _hcomm_roots
     /usr/local/Ascend/cann
     /usr/local/Ascend/latest
     /usr/local/Ascend/ascend-toolkit/latest
     /usr/local/Ascend/hcomm
     /usr/local/hcomm)
list(REMOVE_DUPLICATES _hcomm_roots)

# The headers sit under <toolkit>/include/hcomm in a CANN install,
# <hcomm_root>/include in a standalone hcomm tree, and directly under
# <toolkit>/include in older layouts.
set(_hcomm_include_suffixes
    include/hcomm
    aarch64-linux/include/hcomm
    x86_64-linux/include/hcomm
    cann/include/hcomm
    cann/aarch64-linux/include/hcomm
    cann/x86_64-linux/include/hcomm
    include
    aarch64-linux/include
    x86_64-linux/include
    hcomm/include)

if(NOT HCOMM_INCLUDE_DIR)
  find_path(
    _HCOMM_INCLUDE_DIR_AUTO
    NAMES hcomm_res.h
    PATHS ${_hcomm_roots}
    PATH_SUFFIXES ${_hcomm_include_suffixes}
    NO_DEFAULT_PATH)
  if(_HCOMM_INCLUDE_DIR_AUTO)
    set(HCOMM_INCLUDE_DIR
        "${_HCOMM_INCLUDE_DIR_AUTO}"
        CACHE PATH "hcomm public header directory (hcomm_res.h)" FORCE)
  endif()
endif()

if(NOT HCOMM_LIBRARY)
  find_library(
    _HCOMM_LIBRARY_AUTO
    NAMES hcomm
    PATHS ${_hcomm_roots}
    PATH_SUFFIXES
      lib64
      aarch64-linux/lib64
      x86_64-linux/lib64
      cann/lib64
      cann/aarch64-linux/lib64
      cann/x86_64-linux/lib64
      hcomm/lib64
    NO_DEFAULT_PATH)
  if(_HCOMM_LIBRARY_AUTO)
    set(HCOMM_LIBRARY
        "${_HCOMM_LIBRARY_AUTO}"
        CACHE STRING "hcomm library to link for the real adapter" FORCE)
  endif()
endif()

if(HCOMM_INCLUDE_DIR AND HCOMM_LIBRARY)
  message(STATUS "Found hcomm: ${HCOMM_INCLUDE_DIR}, ${HCOMM_LIBRARY}")
elseif(HCOMM_INCLUDE_DIR)
  message(STATUS "Found hcomm headers: ${HCOMM_INCLUDE_DIR}; hcomm library not "
                 "found, pass -DHCOMM_LIBRARY=<libhcomm.so>")
elseif(HCOMM_LIBRARY)
  message(STATUS "Found hcomm library: ${HCOMM_LIBRARY}; hcomm headers not "
                 "found, pass -DHCOMM_INCLUDE_DIR=<hcomm include dir>")
else()
  message(STATUS "hcomm not found; pass -DHCOMM_INCLUDE_DIR=... and "
                 "-DHCOMM_LIBRARY=... or source the CANN set_env.sh; the "
                 "npu_urma transport builds its unavailable stub")
endif()
