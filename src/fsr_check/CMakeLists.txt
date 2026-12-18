# The render library's AMD FSR backend without the game (no headset): AMS2's TAA formats through FSR on our D3D12
# device, the GPU time per quad view size. Built only with the FSR SDK in third_party (tools/fetch_fsr_sdk.ps1).
set(QVFR_FSR_SDK ${PROJECT_SOURCE_DIR}/third_party/fsr-2.4.0)
if(EXISTS ${QVFR_FSR_SDK}/upscalers/include/ffx_upscale.h)
  add_executable(qvfr_fsr_check main.cpp ${PROJECT_SOURCE_DIR}/src/render/fsr.cpp ${PROJECT_SOURCE_DIR}/src/render/d3d12_bridge.cpp)
  target_include_directories(qvfr_fsr_check PRIVATE ${PROJECT_SOURCE_DIR}/src/render ${QVFR_FSR_SDK}/api/include
                             ${QVFR_FSR_SDK}/upscalers/include)
  target_compile_definitions(qvfr_fsr_check PRIVATE QVFR_HAVE_FSR)
  target_link_libraries(qvfr_fsr_check PRIVATE d3d11 dxgi dxguid)
  target_compile_options(qvfr_fsr_check PRIVATE /W4)
endif()
