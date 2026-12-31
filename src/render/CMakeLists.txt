# The render library (qvfr_render): the modules of the quad views that do not depend on OpenVR, OpenXR or the proxy
# (engine patches, focus groups, clones, focus culling, MVR, DLAA/DLSS/FSR, DLSS5, sun effects, windscreen, resolver,
# image check, frame generation inputs). An entry (the proxy) links it and drives it through render.h. OpenVR's and
# OpenXR's headers are not on its include path, so the library cannot use them.
find_program(QVFR_FXC fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" REQUIRED)
set(QVFR_SHADER_OUT ${CMAKE_CURRENT_BINARY_DIR}/generated)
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
  OUTPUT ${QVFR_SHADER_OUT}/dlaa_mask_cs.h ${QVFR_SHADER_OUT}/dlaa_displays_cs.h
         ${QVFR_SHADER_OUT}/dlaa_fsr_depth_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSMask /Vn kDlaaMaskCS
          /Fh ${QVFR_SHADER_OUT}/dlaa_mask_cs.h ${QVFR_DLAA_HLSL}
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
         ${QVFR_SHADER_OUT}/sr_fix_cs.h ${QVFR_SHADER_OUT}/sr_smooth_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSFull /Vn kSrVS
          /Fh ${QVFR_SHADER_OUT}/sr_vs.h ${QVFR_SR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSColor /Vn kSrColorPS
          /Fh ${QVFR_SHADER_OUT}/sr_color_ps.h ${QVFR_SR_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSSmooth /Vn kSrSmoothPS
          /Fh ${QVFR_SHADER_OUT}/sr_smooth_ps.h ${QVFR_SR_HLSL}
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
         ${QVFR_SHADER_OUT}/mvr_pass_composite_ps.h ${QVFR_SHADER_OUT}/mvr_pass_composite_four_ps.h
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
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSCompositeFour /Vn kMvrPassCompositeFourPS
          /Fh ${QVFR_SHADER_OUT}/mvr_pass_composite_four_ps.h ${QVFR_MVRPASS_HLSL}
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
set(QVFR_FOURVIEWS_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/four_views.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/four_views_rows_cs.h ${QVFR_SHADER_OUT}/four_views_sun_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSRows /Vn kFourViewsRowsCS
          /Fh ${QVFR_SHADER_OUT}/four_views_rows_cs.h ${QVFR_FOURVIEWS_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSSun /Vn kFourViewsSunCS
          /Fh ${QVFR_SHADER_OUT}/four_views_sun_cs.h ${QVFR_FOURVIEWS_HLSL}
  DEPENDS ${QVFR_FOURVIEWS_HLSL}
  COMMENT "fxc four_views.hlsl"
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
set(QVFR_WINDSCREEN_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/windscreen.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/windscreen_dilate_cs.h ${QVFR_SHADER_OUT}/windscreen_copy_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSDilate /Vn kWindscreenDilateCS
          /Fh ${QVFR_SHADER_OUT}/windscreen_dilate_cs.h ${QVFR_WINDSCREEN_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSCopy /Vn kWindscreenCopyPS
          /Fh ${QVFR_SHADER_OUT}/windscreen_copy_ps.h ${QVFR_WINDSCREEN_HLSL}
  DEPENDS ${QVFR_WINDSCREEN_HLSL}
  COMMENT "fxc windscreen.hlsl"
  VERBATIM)
set(QVFR_DISPLAYREDRAW_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/display_redraw.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/display_redraw_fill_cs.h ${QVFR_SHADER_OUT}/display_redraw_full_vs.h
         ${QVFR_SHADER_OUT}/display_redraw_depth_ps.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSFill /Vn kDisplayFillCS
          /Fh ${QVFR_SHADER_OUT}/display_redraw_fill_cs.h ${QVFR_DISPLAYREDRAW_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T vs_5_0 /E VSFull /Vn kDisplayFullVS
          /Fh ${QVFR_SHADER_OUT}/display_redraw_full_vs.h ${QVFR_DISPLAYREDRAW_HLSL}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ps_5_0 /E PSDepth /Vn kDisplayDepthPS
          /Fh ${QVFR_SHADER_OUT}/display_redraw_depth_ps.h ${QVFR_DISPLAYREDRAW_HLSL}
  DEPENDS ${QVFR_DISPLAYREDRAW_HLSL}
  COMMENT "fxc display_redraw.hlsl"
  VERBATIM)
set(QVFR_FIXATION_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/shaders/fixation_depth.hlsl)
add_custom_command(
  OUTPUT ${QVFR_SHADER_OUT}/fixation_depth_cs.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${QVFR_SHADER_OUT}
  COMMAND ${QVFR_FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T cs_5_0 /E CSFixation /Vn kFixationDepthCS
          /Fh ${QVFR_SHADER_OUT}/fixation_depth_cs.h ${QVFR_FIXATION_HLSL}
  DEPENDS ${QVFR_FIXATION_HLSL}
  COMMENT "fxc fixation_depth.hlsl"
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
# Linking this target gives the include directory and builds the headers first (library and smoke test).
add_library(qvfr_render_shaders INTERFACE
            ${QVFR_SHADER_OUT}/sun_fx_vs.h ${QVFR_SHADER_OUT}/sun_fx_ps.h ${QVFR_SHADER_OUT}/dlaa_mask_cs.h
            ${QVFR_SHADER_OUT}/dlaa_displays_cs.h
            ${QVFR_SHADER_OUT}/dlaa_fsr_depth_cs.h ${QVFR_SHADER_OUT}/sr_vs.h ${QVFR_SHADER_OUT}/sr_color_ps.h
            ${QVFR_SHADER_OUT}/sr_depth_ps.h ${QVFR_SHADER_OUT}/sr_fix_cs.h ${QVFR_SHADER_OUT}/sr_smooth_ps.h
            ${QVFR_SHADER_OUT}/nr_pack_cs.h
            ${QVFR_SHADER_OUT}/nr_unpack_cs.h ${QVFR_SHADER_OUT}/nr_motion_cs.h ${QVFR_SHADER_OUT}/nr_depth_cs.h
            ${QVFR_SHADER_OUT}/nr_unpack4_cs.h ${QVFR_SHADER_OUT}/nr_pack_region_cs.h
            ${QVFR_SHADER_OUT}/nr_unpack_region_cs.h ${QVFR_SHADER_OUT}/nr_upedit_cs.h
            ${QVFR_SHADER_OUT}/mvr_pass_vs.h ${QVFR_SHADER_OUT}/mvr_pass_depth_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_mask_ps.h ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_blit_ps.h ${QVFR_SHADER_OUT}/mvr_pass_color_in_ms_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_color_out_ms_ps.h ${QVFR_SHADER_OUT}/mvr_pass_depth_in_ms_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_depth_ms_ps.h ${QVFR_SHADER_OUT}/mvr_pass_composite_ps.h
            ${QVFR_SHADER_OUT}/mvr_pass_composite_four_ps.h
            ${QVFR_SHADER_OUT}/four_views_rows_cs.h ${QVFR_SHADER_OUT}/four_views_sun_cs.h
            ${QVFR_SHADER_OUT}/mvr_motion_cs.h ${QVFR_SHADER_OUT}/framegen_inputs_cs.h
            ${QVFR_SHADER_OUT}/windscreen_dilate_cs.h ${QVFR_SHADER_OUT}/windscreen_copy_ps.h
            ${QVFR_SHADER_OUT}/image_check_cs.h
            ${QVFR_SHADER_OUT}/fixation_depth_cs.h
            ${QVFR_SHADER_OUT}/display_redraw_fill_cs.h ${QVFR_SHADER_OUT}/display_redraw_full_vs.h
            ${QVFR_SHADER_OUT}/display_redraw_depth_ps.h)
target_include_directories(qvfr_render_shaders INTERFACE ${QVFR_SHADER_OUT})

add_library(qvfr_render STATIC
  render.cpp
  quad.cpp
  clones.cpp
  focus_cull.cpp
  focus_geometry.cpp
  fwd_rec.cpp
  live_track_mesh.cpp
  mvr_vs.cpp
  mvr_ps.cpp
  mvr_pass.cpp
  mvr_motion.cpp
  four_views.cpp
  dlaa.cpp
  d3d12_bridge.cpp
  fsr.cpp
  sr.cpp
  sr_probe.cpp
  display_redraw.cpp
  eye_consts.cpp
  sr_cb.cpp
  nr.cpp
  nr_bridge.cpp
  sun_fx.cpp
  shadows.cpp
  sky_dither.cpp
  windscreen.cpp
  taa_views.cpp
  samplers.cpp
  far_plane.cpp
  fixation_depth.cpp
  resolve.cpp
  hooks.cpp
  context_hooks.cpp
  hook_prof.cpp
  probe.cpp
  shots.cpp
  image_check.cpp
  framegen_inputs.cpp
  framegen_source.cpp
  framegen_check.cpp
  common.cpp
  old_logs.cpp
  gpu.cpp
  diag.cpp
  sysinfo.cpp
)
# The entry includes the library's headers by name (quad.h, dlaa.h, ...).
target_include_directories(qvfr_render PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(qvfr_render PRIVATE qvfr_render_shaders
                      PUBLIC qvfr_dxbc nvapi minhook bcrypt version psapi shell32 ole32 windowscodecs d3dcompiler dxguid)
# /EHa instead of the default /EHsc: an SEH fault caught by Guarded/Safe then unwinds C++ objects (lock_guard),
# so no mutex stays locked after a fault in our code. Directory scope: only this target is built here.
string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
target_compile_options(qvfr_render PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/EHa>")
set_target_properties(qvfr_render PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib/$<CONFIG>)
# The diagnostic build for beta testers (CI's manual run, build.ps1 -Diagnostic): the test hotkey is on by default.
option(QVFR_DIAG_BUILD "Diagnostic build for beta testers" OFF)
if(QVFR_DIAG_BUILD)
  target_compile_definitions(qvfr_render PUBLIC QVFR_DIAG_BUILD)
endif()
# DLAA: the NVIDIA DLSS SDK is optional and stays out of git (its license allows distribution only as object code), so
# the library builds DLSS in only when the SDK is unpacked locally in third_party/. The entry ships nvngx_dlss.dll.
set(QVFR_DLSS_SDK ${PROJECT_SOURCE_DIR}/third_party/dlss-310.9.16 CACHE INTERNAL "")
if(EXISTS ${QVFR_DLSS_SDK}/include/nvsdk_ngx.h AND EXISTS ${QVFR_DLSS_SDK}/lib/nvsdk_ngx_s.lib)
  message(STATUS "DLSS SDK found (${QVFR_DLSS_SDK}): DLAA built into the render library")
  set(QVFR_HAVE_DLSS_SDK ON CACHE INTERNAL "")
  target_compile_definitions(qvfr_render PUBLIC QVFR_HAVE_DLSS QVFR_HAVE_NGX_HEADERS)
  target_include_directories(qvfr_render SYSTEM PRIVATE ${QVFR_DLSS_SDK}/include)
  target_link_libraries(qvfr_render PUBLIC
    $<IF:$<CONFIG:Debug>,${QVFR_DLSS_SDK}/lib/nvsdk_ngx_s_dbg.lib,${QVFR_DLSS_SDK}/lib/nvsdk_ngx_s.lib>)
else()
  message(STATUS "DLSS SDK not found in ${QVFR_DLSS_SDK}: the render library builds without DLAA")
  set(QVFR_HAVE_DLSS_SDK OFF CACHE INTERNAL "")
endif()
# AMD FSR as DLAA's second upscaler ([dlaa] upscaler): the SDK's headers and AMD's signed runtime stay out of git
# (tools/fetch_fsr_sdk.ps1). Only fsr.cpp includes AMD's headers; the entry ships the DLLs, loaded at run time.
set(QVFR_FSR_SDK ${PROJECT_SOURCE_DIR}/third_party/fsr-2.4.0 CACHE INTERNAL "")
if(EXISTS ${QVFR_FSR_SDK}/upscalers/include/ffx_upscale.h AND EXISTS ${QVFR_FSR_SDK}/bin/amd_fidelityfx_upscaler_dx12.dll)
  message(STATUS "AMD FSR SDK found (${QVFR_FSR_SDK}): FSR built into the render library")
  set(QVFR_HAVE_FSR_SDK ON CACHE INTERNAL "")
  set_property(SOURCE fsr.cpp APPEND PROPERTY INCLUDE_DIRECTORIES ${QVFR_FSR_SDK}/api/include
               ${QVFR_FSR_SDK}/upscalers/include)
  set_property(SOURCE fsr.cpp APPEND PROPERTY COMPILE_DEFINITIONS QVFR_HAVE_FSR)
else()
  message(STATUS "AMD FSR SDK not found in ${QVFR_FSR_SDK}: the render library builds without FSR")
  set(QVFR_HAVE_FSR_SDK OFF CACHE INTERNAL "")
endif()
