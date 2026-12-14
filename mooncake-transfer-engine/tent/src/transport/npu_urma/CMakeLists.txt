if(USE_NPU_URMA)
  file(GLOB TENT_NPU_URMA_SOURCES CONFIGURE_DEPENDS "*.cpp")
  add_library(tent_xport_npu_urma STATIC ${TENT_NPU_URMA_SOURCES})
  target_link_libraries(tent_xport_npu_urma PUBLIC tent_common)

  # The real hcomm implementation is optional: without HCOMM_INCLUDE_DIR the
  # adapter compiles to the unavailable stub, so a build without an NPU
  # toolchain still succeeds.
  if(HCOMM_INCLUDE_DIR)
    target_include_directories(tent_xport_npu_urma PRIVATE ${HCOMM_INCLUDE_DIR})
    target_compile_definitions(tent_xport_npu_urma PRIVATE TENT_HAS_REAL_HCOMM=1)
    if(HCOMM_LIBRARY)
      target_link_libraries(tent_xport_npu_urma PUBLIC ${HCOMM_LIBRARY})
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
