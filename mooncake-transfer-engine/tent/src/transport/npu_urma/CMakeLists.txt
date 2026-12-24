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

    set(_TENT_NPU_URMA_AICPU_PACKAGE
        "${CMAKE_CURRENT_BINARY_DIR}/tent_npu_urma_aicpu.tar.gz")
    set(_TENT_NPU_URMA_AICPU_PACKAGE_ROOT
        "${CMAKE_CURRENT_BINARY_DIR}/aicpu_package")
    add_custom_command(
      OUTPUT "${_TENT_NPU_URMA_AICPU_PACKAGE}"
      COMMAND ${CMAKE_COMMAND} -E rm -rf
              "${_TENT_NPU_URMA_AICPU_PACKAGE_ROOT}"
      COMMAND ${CMAKE_COMMAND} -E make_directory
              "${_TENT_NPU_URMA_AICPU_PACKAGE_ROOT}/aicpu_kernels_device"
      COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:tent_npu_urma_aicpu_kernel>
              "${_TENT_NPU_URMA_AICPU_PACKAGE_ROOT}/aicpu_kernels_device/"
      COMMAND ${CMAKE_COMMAND} -E chdir
              "${_TENT_NPU_URMA_AICPU_PACKAGE_ROOT}"
              ${CMAKE_COMMAND} -E tar czvf "${_TENT_NPU_URMA_AICPU_PACKAGE}"
              --format=gnutar aicpu_kernels_device
      WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
      DEPENDS tent_npu_urma_aicpu_kernel
      COMMENT "Package the NPU URMA AICPU kernel for device loading")
    add_custom_target(tent_npu_urma_aicpu_package
                      DEPENDS "${_TENT_NPU_URMA_AICPU_PACKAGE}")
    add_dependencies(tent_xport_npu_urma tent_npu_urma_aicpu_package)

    # Device packages and their load registration belong to the sourced CANN
    # installation, matching HIXL's opp/built-in layout.
    install(FILES "${_TENT_NPU_URMA_AICPU_PACKAGE}"
            DESTINATION "${_HCOMM_CANN_ROOT}/opp/built-in/op_impl/aicpu/kernel")
    install(FILES "${_TENT_NPU_URMA_AICPU_JSON}"
            DESTINATION "${_HCOMM_CANN_ROOT}/opp/built-in/op_impl/aicpu/config")
    install(CODE "
      set(_load_ini \"${_HCOMM_CANN_ROOT}/conf/ascend_package_load.ini\")
      if(NOT EXISTS \"\${_load_ini}\")
        message(FATAL_ERROR \"CANN AICPU package config is missing: \${_load_ini}\")
      endif()
      file(READ \"\${_load_ini}\" _load_contents)
      string(FIND \"\${_load_contents}\" \"name:tent_npu_urma_aicpu.tar.gz\"
             _load_entry)
      if(_load_entry EQUAL -1)
        if(NOT EXISTS \"\${_load_ini}.tent_npu_urma.before\")
          configure_file(\"\${_load_ini}\" \"\${_load_ini}.tent_npu_urma.before\"
                         COPYONLY)
        endif()
        file(APPEND \"\${_load_ini}\"
             \"\\nname:tent_npu_urma_aicpu.tar.gz\\ninstall_path:2\\noptional:true\\npackage_path:opp/built-in/op_impl/aicpu/kernel\\nload_as_per_soc:false\\n\")
      endif()
    ")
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
