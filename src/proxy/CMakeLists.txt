# openvr_api.dll proxy. Output: build/bin/<Config>/proxy/ in the game's x64 layout: openvr_api.dll (proxy),
# qvfr/openvr/openvr_api.dll (the official 0.9.12 DLL) and qvfr/XR_APILAYER_AMS2QVFR_eye_gaze.json (OpenXR layer manifest).
# Composition shaders (M4.4): compiled with fxc from the Windows SDK into headers with the bytecode.
find_program(QVFR_FXC fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" REQUIRED)
set(QVFR_SHADER_OUT ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(QVFR_COMPOSE_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/compose.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/compose_vs.h ${QVFR_SHADER_OUT}/compose_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSMain /Vn kComposeVS
          /Fh ${QVFR_SHADER_OUT}/compose_vs.h ${QVFR_COMPOSE_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSMain /Vn kComposePS
          /Fh ${QVFR_SHADER_OUT}/compose_ps.h ${QVFR_COMPOSE_HLSL}
  DEPENDS ${QVFR_COMPOSE_HLSL}
  COMMENT "fxc compose.hlsl"
  VERBATIM)
set(QVFR_SUNFX_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/sun_fx.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/sun_fx_vs.h ${QVFR_SHADER_OUT}/sun_fx_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSMain /Vn kSunFxVS
          /Fh ${QVFR_SHADER_OUT}/sun_fx_vs.h ${QVFR_SUNFX_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSMain /Vn kSunFxPS
          /Fh ${QVFR_SHADER_OUT}/sun_fx_ps.h ${QVFR_SUNFX_HLSL}
  DEPENDS ${QVFR_SUNFX_HLSL}
  COMMENT "fxc sun_fx.hlsl"
  VERBATIM)
set(QVFR_DLAA_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/dlaa.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/dlaa_mask_cs.h ${QVFR_SHADER_OUT}/dlaa_cockpit_cs.h ${QVFR_SHADER_OUT}/dlaa_displays_cs.h
         ${QVFR_SHADER_OUT}/dlaa_fsr_depth_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSMask /Vn kDlaaMaskCS
          /Fh ${QVFR_SHADER_OUT}/dlaa_mask_cs.h ${QVFR_DLAA_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSCockpit /Vn kDlaaCockpitCS
          /Fh ${QVFR_SHADER_OUT}/dlaa_cockpit_cs.h ${QVFR_DLAA_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSDisplays /Vn kDlaaDisplaysCS
          /Fh ${QVFR_SHADER_OUT}/dlaa_displays_cs.h ${QVFR_DLAA_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSFsrDepth /Vn kDlaaFsrDepthCS
          /Fh ${QVFR_SHADER_OUT}/dlaa_fsr_depth_cs.h ${QVFR_DLAA_HLSL}
  DEPENDS ${QVFR_DLAA_HLSL}
  COMMENT "fxc dlaa.hlsl"
  VERBATIM)
set(QVFR_SR_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/sr.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/sr_vs.h ${QVFR_SHADER_OUT}/sr_color_ps.h ${QVFR_SHADER_OUT}/sr_depth_ps.h
         ${QVFR_SHADER_OUT}/sr_fix_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSFull /Vn kSrVS
          /Fh ${QVFR_SHADER_OUT}/sr_vs.h ${QVFR_SR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSColor /Vn kSrColorPS
          /Fh ${QVFR_SHADER_OUT}/sr_color_ps.h ${QVFR_SR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSDepth /Vn kSrDepthPS
          /Fh ${QVFR_SHADER_OUT}/sr_depth_ps.h ${QVFR_SR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSFixSizes /Vn kSrFixCS
          /Fh ${QVFR_SHADER_OUT}/sr_fix_cs.h ${QVFR_SR_HLSL}
  DEPENDS ${QVFR_SR_HLSL}
  COMMENT "fxc sr.hlsl"
  VERBATIM)
set(QVFR_NR_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/nr.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/nr_pack_cs.h ${QVFR_SHADER_OUT}/nr_unpack_cs.h ${QVFR_SHADER_OUT}/nr_motion_cs.h
         ${QVFR_SHADER_OUT}/nr_depth_cs.h ${QVFR_SHADER_OUT}/nr_unpack4_cs.h ${QVFR_SHADER_OUT}/nr_pack_region_cs.h
         ${QVFR_SHADER_OUT}/nr_unpack_region_cs.h ${QVFR_SHADER_OUT}/nr_upedit_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSPack /Vn kNrPackCS
          /Fh ${QVFR_SHADER_OUT}/nr_pack_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSUnpack /Vn kNrUnpackCS
          /Fh ${QVFR_SHADER_OUT}/nr_unpack_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSUnpack4 /Vn kNrUnpack4CS
          /Fh ${QVFR_SHADER_OUT}/nr_unpack4_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSMotion /Vn kNrMotionCS
          /Fh ${QVFR_SHADER_OUT}/nr_motion_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSDepth /Vn kNrDepthCS
          /Fh ${QVFR_SHADER_OUT}/nr_depth_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSPackRegion /Vn kNrPackRegionCS
          /Fh ${QVFR_SHADER_OUT}/nr_pack_region_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSUnpackRegion /Vn kNrUnpackRegionCS
          /Fh ${QVFR_SHADER_OUT}/nr_unpack_region_cs.h ${QVFR_NR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSUpEdit /Vn kNrUpEditCS
          /Fh ${QVFR_SHADER_OUT}/nr_upedit_cs.h ${QVFR_NR_HLSL}
  DEPENDS ${QVFR_NR_HLSL}
  COMMENT "fxc nr.hlsl"
  VERBATIM)
set(QVFR_MVRPASS_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/mvr_pass.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/mvr_pass_vs.h ${QVFR_SHADER_OUT}/mvr_pass_depth_ps.h ${QVFR_SHADER_OUT}/mvr_pass_mask_ps.h
         ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ps.h ${QVFR_SHADER_OUT}/mvr_pass_blit_ps.h
         ${QVFR_SHADER_OUT}/mvr_pass_color_in_ms_ps.h ${QVFR_SHADER_OUT}/mvr_pass_color_out_ms_ps.h
         ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ms_ps.h ${QVFR_SHADER_OUT}/mvr_pass_depth_ms_ps.h
         ${QVFR_SHADER_OUT}/mvr_pass_composite_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSMain /Vn kMvrPassVS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_vs.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSDepth /Vn kMvrPassDepthPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_depth_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSMask /Vn kMvrPassMaskPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_mask_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSDepthIn /Vn kMvrPassDepthInPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSBlit /Vn kMvrPassBlitPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_blit_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSColorInMs /Vn kMvrPassColorInMsPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_color_in_ms_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSColorOutMs /Vn kMvrPassColorOutMsPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_color_out_ms_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSDepthInMs /Vn kMvrPassDepthInMsPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ms_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSDepthMs /Vn kMvrPassDepthMsPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_depth_ms_ps.h ${QVFR_MVRPASS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSComposite /Vn kMvrPassCompositePS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_composite_ps.h ${QVFR_MVRPASS_HLSL}
  DEPENDS ${QVFR_MVRPASS_HLSL}
  COMMENT "fxc mvr_pass.hlsl"
  VERBATIM)
set(QVFR_MVRMOTION_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/mvr_motion.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/mvr_motion_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSFocusMotion /Vn kMvrMotionCS
          /Fh ${QVFR_SHADER_OUT}/mvr_motion_cs.h ${QVFR_MVRMOTION_HLSL}
  DEPENDS ${QVFR_MVRMOTION_HLSL}
  COMMENT "fxc mvr_motion.hlsl"
  VERBATIM)
set(QVFR_FRAMEGEN_INPUTS_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/framegen_inputs.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/framegen_inputs_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSInputs /Vn kFramegenInputsCS
          /Fh ${QVFR_SHADER_OUT}/framegen_inputs_cs.h ${QVFR_FRAMEGEN_INPUTS_HLSL}
  DEPENDS ${QVFR_FRAMEGEN_INPUTS_HLSL}
  COMMENT "fxc framegen_inputs.hlsl"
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
set(QVFR_WINDSCREEN_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/windscreen.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/windscreen_dilate_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSDilate /Vn kWindscreenDilateCS
          /Fh ${QVFR_SHADER_OUT}/windscreen_dilate_cs.h ${QVFR_WINDSCREEN_HLSL}
  DEPENDS ${QVFR_WINDSCREEN_HLSL}
  COMMENT "fxc windscreen.hlsl"
  VERBATIM)
set(QVFR_IMAGECHECK_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/image_check.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/image_check_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSTiles /Vn kImageCheckCS
          /Fh ${QVFR_SHADER_OUT}/image_check_cs.h ${QVFR_IMAGECHECK_HLSL}
  DEPENDS ${QVFR_IMAGECHECK_HLSL}
  COMMENT "fxc image_check.hlsl"
  VERBATIM)
# Linking this target gives the include directory and builds the headers first (proxy and smoke test).
add_library(qvfr_shaders INTERFACE ${QVFR_SHADER_OUT}/compose_vs.h ${QVFR_SHADER_OUT}/compose_ps.h
            ${QVFR_SHADER_OUT}/sun_fx_vs.h ${QVFR_SHADER_OUT}/sun_fx_ps.h ${QVFR_SHADER_OUT}/dlaa_mask_cs.h
            ${QVFR_SHADER_OUT}/dlaa_cockpit_cs.h ${QVFR_SHADER_OUT}/dlaa_displays_cs.h ${QVFR_SHADER_OUT}/dlaa_fsr_depth_cs.h
            ${QVFR_SHADER_OUT}/mvr_pass_vs.h ${QVFR_SHADER_OUT}/mvr_pass_depth_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_mask_ps.h ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_blit_ps.h ${QVFR_SHADER_OUT}/mvr_pass_color_in_ms_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_color_out_ms_ps.h ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ms_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_depth_ms_ps.h ${QVFR_SHADER_OUT}/mvr_pass_composite_ps.h
            ${QVFR_SHADER_OUT}/mvr_motion_cs.h ${QVFR_SHADER_OUT}/framegen_inputs_cs.h
            ${QVFR_SHADER_OUT}/framegen_warp_vs.h ${QVFR_SHADER_OUT}/framegen_warp_push_ps.h
            ${QVFR_SHADER_OUT}/framegen_warp_ps.h ${QVFR_SHADER_OUT}/framegen_warp_tone_ps.h
            ${QVFR_SHADER_OUT}/framegen_warp_land_cs.h
            ${QVFR_SHADER_OUT}/framegen_warp_turned_ps.h
            ${QVFR_SHADER_OUT}/framegen_warp_flow_cs.h
            ${QVFR_SHADER_OUT}/framegen_warp_want_ps.h
            ${QVFR_SHADER_OUT}/framegen_warp_choose_ps.h ${QVFR_SHADER_OUT}/framegen_warp_reduce_ps.h
            ${QVFR_SHADER_OUT}/sr_vs.h ${QVFR_SHADER_OUT}/sr_color_ps.h ${QVFR_SHADER_OUT}/sr_depth_ps.h
            ${QVFR_SHADER_OUT}/sr_fix_cs.h ${QVFR_SHADER_OUT}/nr_pack_cs.h ${QVFR_SHADER_OUT}/nr_unpack_cs.h ${QVFR_SHADER_OUT}/nr_motion_cs.h
            ${QVFR_SHADER_OUT}/nr_depth_cs.h ${QVFR_SHADER_OUT}/nr_unpack4_cs.h ${QVFR_SHADER_OUT}/nr_pack_region_cs.h
            ${QVFR_SHADER_OUT}/nr_unpack_region_cs.h ${QVFR_SHADER_OUT}/nr_upedit_cs.h
            ${QVFR_SHADER_OUT}/windscreen_dilate_cs.h ${QVFR_SHADER_OUT}/image_check_cs.h)
target_include_directories(qvfr_shaders INTERFACE ${QVFR_SHADER_OUT})

enable_language(ASM_MASM)  # export thunks (generated/thunks.asm)

# The tuning panel (panel_ui.cpp): RmlUi's D3D11 renderer from its backends; its own Windows header defines
# WIN32_LEAN_AND_MEAN again (C4005). The fonts in panel.rc.
set(QVFR_RML_BACKENDS ${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends)
set_source_files_properties(${QVFR_RML_BACKENDS}/RmlUi_Renderer_DX11.cpp PROPERTIES COMPILE_OPTIONS "/wd4005")
file(GLOB QVFR_PANEL_FONTS "${PROJECT_SOURCE_DIR}/third_party/fonts/inter/*.ttf"
     "${PROJECT_SOURCE_DIR}/third_party/fonts/barlowcondensed/*.ttf")
set_source_files_properties(panel.rc PROPERTIES OBJECT_DEPENDS "${QVFR_PANEL_FONTS}")

add_library(qvfr_proxy SHARED
  exports.cpp
  generated/thunks.asm
  wrappers.cpp
  frame.cpp
  experiment.cpp
  focus_geometry.cpp
  focus_cull.cpp
  fwd_rec.cpp
  compose.cpp
  image_check.cpp
  gpu.cpp
  callers.cpp
  clones.cpp
  hooks.cpp
  live_track_mesh.cpp
  resolve.cpp
  hook_prof.cpp
  probe.cpp
  quad.cpp
  shots.cpp
  modern_vr.cpp
  runtime.cpp
  diag.cpp
  dlaa.cpp
  d3d12_bridge.cpp
  fsr.cpp
  sr.cpp
  sr_probe.cpp
  sr_cb.cpp
  nr.cpp
  nr_bridge.cpp
  xr_layer.cpp
  xr_layer_order.cpp
  fps_hud.cpp
  fps_hud_vr.cpp
  framegen.cpp
  framegen_vr.cpp
  framegen_share.cpp
  perf.cpp
  perf_wine.cpp
  sysinfo.cpp
  sky_dither.cpp
  sun_fx.cpp
  samplers.cpp
  mvr_ps.cpp
  mvr_vs.cpp
  mvr_pass.cpp
  mvr_motion.cpp
  framegen_inputs.cpp
  framegen_warp.cpp
  framegen_capture.cpp
  framegen_flow.cpp
  framegen_source.cpp
  far_plane.cpp
  framegen_check.cpp
  taa_views.cpp
  windscreen.cpp
  common.cpp
  settings.cpp
  vr_system.cpp
  render.cpp
  live_cfg.cpp
  panel.cpp
  panel_ui.cpp
  panel_input.cpp
  ${PROJECT_SOURCE_DIR}/src/config/ini_file.cpp
  ${QVFR_RML_BACKENDS}/RmlUi_Renderer_DX11.cpp
  panel.rc
)
target_link_libraries(qvfr_proxy PRIVATE qvfr_shaders qvfr_dxbc nvapi nvof openvr_0912 openxr_headers minhook bcrypt version psapi shell32 ole32 windowscodecs gdi32 pdh
                      RmlUi::Core d3dcompiler delayimp dxguid)
# The tuning panel's renderer compiles its shaders at run time; the system compiler loads only when the panel opens.
target_link_options(qvfr_proxy PRIVATE /DELAYLOAD:d3dcompiler_47.dll)
# The tuning panel saves qvfr.ini with the settings GUI's ini writer (comments and order kept).
target_include_directories(qvfr_proxy PRIVATE ${QVFR_RML_BACKENDS} ${PROJECT_SOURCE_DIR}/src/config)
target_compile_definitions(qvfr_proxy PRIVATE VR_API_EXPORT)
# /EHa instead of the default /EHsc: an SEH fault caught by Guarded/Safe then unwinds C++ objects (lock_guard),
# so no mutex stays locked after a fault in our code. Directory scope: only this target is built here.
string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
target_compile_options(qvfr_proxy PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/EHa>")
# The diagnostic build for beta testers (CI's manual run, build.ps1 -Diagnostic): the test hotkey is on by default.
option(QVFR_DIAG_BUILD "Diagnostic build for beta testers" OFF)
if(QVFR_DIAG_BUILD)
  target_compile_definitions(qvfr_proxy PRIVATE QVFR_DIAG_BUILD)
endif()
# DLAA prototype: the NVIDIA DLSS SDK is optional and stays out of git (its license allows distribution only as object
# code), so the proxy builds DLSS in only when the SDK is unpacked locally in third_party/.
set(QVFR_DLSS_SDK ${PROJECT_SOURCE_DIR}/third_party/dlss-310.9.16)
if(EXISTS ${QVFR_DLSS_SDK}/include/nvsdk_ngx.h AND EXISTS ${QVFR_DLSS_SDK}/lib/nvsdk_ngx_s.lib)
  message(STATUS "DLSS SDK found (${QVFR_DLSS_SDK}): DLAA built into the proxy")
  target_compile_definitions(qvfr_proxy PRIVATE QVFR_HAVE_DLSS QVFR_HAVE_NGX_HEADERS)
  target_include_directories(qvfr_proxy SYSTEM PRIVATE ${QVFR_DLSS_SDK}/include)
  target_link_libraries(qvfr_proxy PRIVATE
    $<IF:$<CONFIG:Debug>,${QVFR_DLSS_SDK}/lib/nvsdk_ngx_s_dbg.lib,${QVFR_DLSS_SDK}/lib/nvsdk_ngx_s.lib>)
  add_custom_command(TARGET qvfr_proxy POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_DLSS_SDK}/bin/nvngx_dlss.dll
            $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/nvngx_dlss.dll
    VERBATIM)
else()
  message(STATUS "DLSS SDK not found in ${QVFR_DLSS_SDK}: the proxy builds without DLAA")
endif()
# AMD FSR as DLAA's second upscaler ([dlaa] upscaler): the SDK's headers and AMD's signed runtime stay out of git
# (tools/fetch_fsr_sdk.ps1). Only fsr.cpp includes AMD's headers; the DLLs are loaded at run time from x64\qvfr.
set(QVFR_FSR_SDK ${PROJECT_SOURCE_DIR}/third_party/fsr-2.4.0)
if(EXISTS ${QVFR_FSR_SDK}/upscalers/include/ffx_upscale.h AND EXISTS ${QVFR_FSR_SDK}/bin/amd_fidelityfx_upscaler_dx12.dll)
  message(STATUS "AMD FSR SDK found (${QVFR_FSR_SDK}): FSR built into the proxy")
  set_property(SOURCE fsr.cpp APPEND PROPERTY INCLUDE_DIRECTORIES ${QVFR_FSR_SDK}/api/include
               ${QVFR_FSR_SDK}/upscalers/include)
  set_property(SOURCE fsr.cpp APPEND PROPERTY COMPILE_DEFINITIONS QVFR_HAVE_FSR)
  add_custom_command(TARGET qvfr_proxy POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_FSR_SDK}/bin/amd_fidelityfx_loader_dx12.dll
            $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/amd_fidelityfx_loader_dx12.dll
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_FSR_SDK}/bin/amd_fidelityfx_upscaler_dx12.dll
            $<TARGET_FILE_DIR:qvfr_proxy>/qvfr/amd_fidelityfx_upscaler_dx12.dll
    VERBATIM)
else()
  message(STATUS "AMD FSR SDK not found in ${QVFR_FSR_SDK}: the proxy builds without FSR")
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
