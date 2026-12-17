if(USE_NPU_URMA)
  file(GLOB TENT_NPU_URMA_SOURCES CONFIGURE_DEPENDS "*.cpp")
  add_library(tent_xport_npu_urma STATIC ${TENT_NPU_URMA_SOURCES})
  target_link_libraries(tent_xport_npu_urma PUBLIC tent_common)

  # The real hcomm implementation is optional: without HCOMM_INCLUDE_DIR the
  # adapter compiles to the unavailable stub, so a build without an NPU
  # toolchain still succeeds.
  if(HCOMM_INCLUDE_DIR)
    target_include_directories(tent_xport_npu_urma PRIVATE ${HCOMM_INCLUDE_DIR})
    # hcomm_primitives.h pulls acl/acl_rt.h and securec.h from the toolkit
    # include root, which is the parent of the hcomm directory in a CANN
    # install.
    get_filename_component(_HCOMM_TOOLKIT_INCLUDE_DIR "${HCOMM_INCLUDE_DIR}"
                           DIRECTORY)
    if(EXISTS "${_HCOMM_TOOLKIT_INCLUDE_DIR}/acl/acl_rt.h")
      target_include_directories(tent_xport_npu_urma
                                 PRIVATE "${_HCOMM_TOOLKIT_INCLUDE_DIR}")
    endif()
    target_compile_definitions(tent_xport_npu_urma PRIVATE TENT_HAS_REAL_HCOMM=1)
    if(HCOMM_LIBRARY)
      target_link_libraries(tent_xport_npu_urma PUBLIC ${HCOMM_LIBRARY})
    endif()
    # securec.h, pulled in by the hcomm headers, inlines memset_s, which is
    # provided by libc_sec.so. Without it the final link fails with
    # "undefined reference to symbol 'memset_s'".
    set(HCOMM_SEC_HINTS /usr/local/Ascend/driver/lib64 /usr/lib64
                        /usr/local/lib64)
    if(HCOMM_LIBRARY)
      get_filename_component(HCOMM_LIBRARY_DIR "${HCOMM_LIBRARY}" DIRECTORY)
      list(INSERT HCOMM_SEC_HINTS 0 "${HCOMM_LIBRARY_DIR}")
    endif()
    if(HCOMM_INCLUDE_DIR)
      # <toolkit>/aarch64-linux/include/hcomm -> <toolkit>/aarch64-linux/lib64
      get_filename_component(_HCOMM_INC_PARENT "${HCOMM_INCLUDE_DIR}/.."
                             ABSOLUTE)
      list(APPEND HCOMM_SEC_HINTS "${_HCOMM_INC_PARENT}/lib64"
           "${_HCOMM_INC_PARENT}/../lib64")
    endif()
    find_library(HCOMM_SEC_LIBRARY NAMES c_sec PATHS ${HCOMM_SEC_HINTS})
    if(HCOMM_SEC_LIBRARY)
      target_link_libraries(tent_xport_npu_urma PUBLIC ${HCOMM_SEC_LIBRARY})
    else()
      message(WARNING "libc_sec.so not found; the real hcomm adapter may "
                      "fail to link. Pass -DHCOMM_SEC_LIBRARY=<path>.")
    endif()
  endif()

  # Test-only loopback adapter. Its source lives under tests/ and is linked in
  # only when USE_NPU_URMA_MOCK=ON, so normal builds are unchanged.
  if(USE_NPU_URMA_MOCK)
    set(TENT_NPU_URMA_MOCK_DIR
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../tests/npu_urma_mock)
    target_sources(tent_xport_npu_urma
                   PRIVATE ${TENT_NPU_URMA_MOCK_DIR}/loopback_hcomm_adapter.cpp)
    target_include_directories(tent_xport_npu_urma
                               PUBLIC ${TENT_NPU_URMA_MOCK_DIR})
    target_compile_definitions(tent_xport_npu_urma
                               PRIVATE TENT_NPU_URMA_MOCK_ADAPTER=1)
    message(WARNING "USE_NPU_URMA_MOCK is ON: TENT NPU URMA includes a "
                    "test-only loopback adapter (MC_TENT_NPU_URMA_MOCK=1 "
                    "enables it)")
  endif()
endif()
