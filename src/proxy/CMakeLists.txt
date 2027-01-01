# openvr_api.dll proxy. Output: build/bin/<Config>/proxy/ in the game's x64 layout: openvr_api.dll (proxy),
# qvfr/openvr/openvr_api.dll (the official 0.9.12 DLL) and qvfr/XR_APILAYER_AMS2QVFR_eye_gaze.json (OpenXR layer manifest).
# The proxy's shaders (composition, frame generation's warp): compiled with fxc from the Windows SDK into headers
# with the bytecode. The render modules and their shaders are the render library (src/render, qvfr_render).
find_program(QVFR_FXC fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" REQUIRED)
set(QVFR_SHADER_OUT ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(QVFR_COMPOSE_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/compose.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/compose_vs.h ${QVFR_SHADER_OUT}/compose_ps.h ${QVFR_SHADER_OUT}/compose_filter_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSMain /Vn kComposeVS
          /Fh ${QVFR_SHADER_OUT}/compose_vs.h ${QVFR_COMPOSE_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSMain /Vn kComposePS
          /Fh ${QVFR_SHADER_OUT}/compose_ps.h ${QVFR_COMPOSE_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /D QVFR_FILTER=1 /E PSMain
          /Vn kComposeFilterPS /Fh ${QVFR_SHADER_OUT}/compose_filter_ps.h ${QVFR_COMPOSE_HLSL}
  DEPENDS ${QVFR_COMPOSE_HLSL}
  COMMENT "fxc compose.hlsl"
  VERBATIM)
set(QVFR_FRAMEGEN_WARP_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/framegen_warp.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/framegen_warp_vs.h ${QVFR_SHADER_OUT}/framegen_warp_push_ps.h
         ${QVFR_SHADER_OUT}/framegen_warp_ps.h ${QVFR_SHADER_OUT}/framegen_warp_tone_ps.h
         ${QVFR_SHADER_OUT}/framegen_warp_land_cs.h
         ${QVFR_SHADER_OUT}/framegen_warp_turned_ps.h
         ${QVFR_SHADER_OUT}/framegen_warp_flow_cs.h
         ${QVFR_SHADER_OUT}/framegen_warp_want_ps.h
         ${QVFR_SHADER_OUT}/framegen_warp_choose_ps.h
         ${QVFR_SHADER_OUT}/framegen_warp_reduce_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSFull /Vn kFramegenWarpVS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_vs.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSPush /Vn kFramegenWarpPushPS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_push_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSWarp /Vn kFramegenWarpPS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSTone /Vn kFramegenWarpTonePS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_tone_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSLand /Vn kFramegenWarpLandCS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_land_cs.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSTurned /Vn kFramegenWarpTurnedPS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_turned_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSFlow /Vn kFramegenWarpFlowCS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_flow_cs.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSWant /Vn kFramegenWarpWantPS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_want_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSChoose /Vn kFramegenWarpChoosePS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_choose_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSReduce /Vn kFramegenWarpReducePS
          /Fh ${QVFR_SHADER_OUT}/framegen_warp_reduce_ps.h ${QVFR_FRAMEGEN_WARP_HLSL}
  DEPENDS ${QVFR_FRAMEGEN_WARP_HLSL}
  COMMENT "fxc framegen_warp.hlsl"
  VERBATIM)
# Linking this target gives the include directory and builds the headers first (proxy and smoke test).
add_library(qvfr_proxy_shaders INTERFACE
            ${QVFR_SHADER_OUT}/compose_vs.h ${QVFR_SHADER_OUT}/compose_ps.h ${QVFR_SHADER_OUT}/framegen_warp_vs.h
            ${QVFR_SHADER_OUT}/framegen_warp_push_ps.h ${QVFR_SHADER_OUT}/framegen_warp_ps.h
            ${QVFR_SHADER_OUT}/framegen_warp_tone_ps.h ${QVFR_SHADER_OUT}/framegen_warp_land_cs.h
            ${QVFR_SHADER_OUT}/framegen_warp_turned_ps.h ${QVFR_SHADER_OUT}/framegen_warp_flow_cs.h
            ${QVFR_SHADER_OUT}/framegen_warp_want_ps.h ${QVFR_SHADER_OUT}/framegen_warp_choose_ps.h
            ${QVFR_SHADER_OUT}/framegen_warp_reduce_ps.h)
target_include_directories(qvfr_proxy_shaders INTERFACE ${QVFR_SHADER_OUT})

enable_language(ASM_MASM)  # export thunks (generated/thunks.asm)

# The tuning panel (panel_ui.cpp): RmlUi's D3D11 renderer from its backends; its own Windows header defines
# WIN32_LEAN_AND_MEAN again (C4005). The fonts in panel.rc.
set(QVFR_RML_BACKENDS ${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends)
set_source_files_properties(${QVFR_RML_BACKENDS}/RmlUi_Renderer_DX11.cpp PROPERTIES COMPILE_OPTIONS "/wd4005")
file(GLOB QVFR_PANEL_FONTS "${PROJECT_SOURCE_DIR}/third_party/fonts/inter/*.ttf"
     "${PROJECT_SOURCE_DIR}/third_party/fonts/barlowcondensed/*.ttf")
set_source_files_properties(panel.rc PROPERTIES OBJECT_DEPENDS
  "${QVFR_PANEL_FONTS};${CMAKE_CURRENT_SOURCE_DIR}/common_controls.manifest")

add_library(qvfr_proxy SHARED
  exports.cpp
  generated/thunks.asm
  wrappers.cpp
  frame.cpp
  cpu_profile.cpp
  cpu_isolation.cpp
  experiment.cpp
  vr_system.cpp
  view_crop.cpp
  compose.cpp
  callers.cpp
  modern_vr.cpp
  runtime.cpp
  vectorxr_alert.cpp
  vectorxr_switch.cpp
  xr_layer.cpp
  gaze_thread.cpp
  xr_layer_order.cpp
  fps_hud.cpp
  fps_hud_vr.cpp
  framegen.cpp
  framegen_vr.cpp
  framegen_share.cpp
  perf.cpp
  perf_wine.cpp
  framegen_warp.cpp
  framegen_capture.cpp
  framegen_flow.cpp
  ini_config.cpp
  live_cfg.cpp
  panel.cpp
  panel_ui.cpp
  panel_input.cpp
  ${PROJECT_SOURCE_DIR}/src/config/ini_file.cpp
  ${PROJECT_SOURCE_DIR}/src/config/json.cpp
  ${QVFR_RML_BACKENDS}/RmlUi_Renderer_DX11.cpp
  panel.rc
)
target_link_libraries(qvfr_proxy PRIVATE qvfr_render qvfr_proxy_shaders nvapi nvof openvr_0912 openxr_headers bcrypt version psapi shell32
                      ole32 windowscodecs gdi32 pdh RmlUi::Core d3dcompiler delayimp dxguid)
# The tuning panel's renderer compiles its shaders at run time; the system compiler loads only when the panel opens.
target_link_options(qvfr_proxy PRIVATE /DELAYLOAD:d3dcompiler_47.dll)
# The tuning panel saves qvfr.ini with the settings GUI's ini writer (comments and order kept).
target_include_directories(qvfr_proxy PRIVATE ${QVFR_RML_BACKENDS} ${PROJECT_SOURCE_DIR}/src/config)
target_compile_definitions(qvfr_proxy PRIVATE VR_API_EXPORT)
# /EHa instead of the default /EHsc: an SEH fault caught by Guarded/Safe then unwinds C++ objects (lock_guard),
# so no mutex stays locked after a fault in our code. Directory scope: only this target is built here.
string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
target_compile_options(qvfr_proxy PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/EHa>")
# The SDK runtimes the render library uses (QVFR_HAVE_DLSS, QVFR_HAVE_FSR, src/render/CMakeLists.txt) go next to the proxy.
if(QVFR_HAVE_DLSS_SDK)
  add_custom_command(TARGET qvfr_proxy POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_DLSS_SDK}/bin/nvngx_dlss.dll
            $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/nvngx_dlss.dll
    VERBATIM)
endif()
if(QVFR_HAVE_FSR_SDK)
  add_custom_command(TARGET qvfr_proxy POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_FSR_SDK}/bin/amd_fidelityfx_loader_dx12.dll
            $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/amd_fidelityfx_loader_dx12.dll
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_FSR_SDK}/bin/amd_fidelityfx_upscaler_dx12.dll
            $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/amd_fidelityfx_upscaler_dx12.dll
    VERBATIM)
endif()
set_target_properties(qvfr_proxy PROPERTIES
  OUTPUT_NAME openvr_api
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/proxy
  ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib/$<CONFIG>
)
add_custom_command(TARGET qvfr_proxy POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OPENVR_0912_DLL} $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/openvr/openvr_api.dll
  # The pinned OpenComposite, the backend of [runtime] path=openxr (GPLv3, shipped unmodified with its licenses).
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OPENCOMPOSITE_DLL} $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/opencomposite/openvr_api.dll
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/XR_APILAYER_AMS2QVFR_eye_gaze.json
          $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/XR_APILAYER_AMS2QVFR_eye_gaze.json
  # Spare copy for the settings GUI's Repair (after Steam's file verification restored the Valve DLL).
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:qvfr_proxy> $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/proxy/openvr_api.dll
  VERBATIM)
