if(USE_NPU_URMA)
  file(GLOB TENT_NPU_URMA_SOURCES CONFIGURE_DEPENDS "*.cpp")
  if(NOT HCOMM_INCLUDE_DIR OR NOT HCOMM_LIBRARY)
    list(REMOVE_ITEM TENT_NPU_URMA_SOURCES
         "${CMAKE_CURRENT_SOURCE_DIR}/aicpu_launcher.cpp")
  endif()
  add_library(tent_xport_npu_urma STATIC ${TENT_NPU_URMA_SOURCES})
  target_link_libraries(tent_xport_npu_urma PUBLIC tent_common)

  # FindHcomm.cmake has already resolved every real-adapter dependency from
  # the CANN package selected by set_env.sh. Do not search any other paths.
  if(HCOMM_INCLUDE_DIR AND HCOMM_LIBRARY)
    target_include_directories(
      tent_xport_npu_urma PRIVATE ${HCOMM_INCLUDE_DIR}
                                  ${HCOMM_ACL_INCLUDE_DIR}
                                  ${HCOMM_SECUREC_INCLUDE_DIR})
    target_compile_definitions(tent_xport_npu_urma PRIVATE TENT_HAS_REAL_HCOMM=1)
    target_link_libraries(tent_xport_npu_urma PUBLIC ${HCOMM_LIBRARY}
                                                      ${HCOMM_ASCENDCL_LIBRARY}
                                                      ${HCOMM_SEC_LIBRARY})

    # The device kernel deliberately has no host hcomm link dependency. Its
    # weak OnThread symbols resolve in the AICPU runtime after the JSON loads
    # the shared object on the device.
    add_library(tent_npu_urma_aicpu_kernel SHARED aicpu/aicpu_kernel.cpp)
    target_compile_features(tent_npu_urma_aicpu_kernel PRIVATE cxx_std_17)
    target_include_directories(
      tent_npu_urma_aicpu_kernel PRIVATE ${HCOMM_INCLUDE_DIR}
                                         ${HCOMM_ACL_INCLUDE_DIR}
                                         ${HCOMM_SECUREC_INCLUDE_DIR})
    set(_TENT_NPU_URMA_AICPU_JSON
        "${CMAKE_CURRENT_BINARY_DIR}/tent_npu_urma_aicpu_kernel.json")
    file(WRITE "${_TENT_NPU_URMA_AICPU_JSON}" [=[{
  "TentNpuUrmaAicpuWrite": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libtent_npu_urma_aicpu_kernel.so",
      "functionName": "TentNpuUrmaAicpuWrite"
    }
  },
  "TentNpuUrmaAicpuRead": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libtent_npu_urma_aicpu_kernel.so",
      "functionName": "TentNpuUrmaAicpuRead"
    }
  },
  "TentNpuUrmaAicpuDrain": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libtent_npu_urma_aicpu_kernel.so",
      "functionName": "TentNpuUrmaAicpuDrain"
    }
  },
  "TentNpuUrmaAicpuFence": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libtent_npu_urma_aicpu_kernel.so",
      "functionName": "TentNpuUrmaAicpuFence"
    }
  }
}
]=])
    target_compile_definitions(
      tent_xport_npu_urma PRIVATE
      TENT_NPU_URMA_AICPU_BUILD_JSON="${_TENT_NPU_URMA_AICPU_JSON}")
    add_dependencies(tent_xport_npu_urma tent_npu_urma_aicpu_kernel)
    install(TARGETS tent_npu_urma_aicpu_kernel
            LIBRARY DESTINATION lib/npu_urma)
    install(FILES "${_TENT_NPU_URMA_AICPU_JSON}"
            DESTINATION lib/npu_urma)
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
