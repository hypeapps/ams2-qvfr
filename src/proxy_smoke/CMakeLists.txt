# Proxy test without the game: loads build/bin/<Config>/proxy/openvr_api.dll the way AMS2 does (VR_Init 0.9.12).
# --xr-layer and --openxr-path test the OpenXR path (xr_smoke.cpp), --framegen frame generation.
# --shots, --quad-compose, --image-check, --focus-geometry, --focus-cull and --clones test the proxy's shot, composition,
# image check, focus geometry, focus culling and clones modules directly, so their sources are compiled in here as well.
add_executable(qvfr_proxy_smoke main.cpp xr_smoke.cpp xr_order_smoke.cpp framegen_smoke.cpp framegen_picture_smoke.cpp framegen_headset.cpp framegen_openvr_headset.cpp ../proxy/framegen.cpp ../proxy/framegen_vr.cpp ../proxy/modern_vr.cpp ../proxy/framegen_share.cpp ../proxy/xr_layer_order.cpp sun_fx_smoke.cpp mvr_vs_smoke.cpp mvr_ps_smoke.cpp mvr_pass_smoke.cpp mvr_forward_smoke.cpp mvr_motion_smoke.cpp framegen_inputs_smoke.cpp framegen_warp_smoke.cpp ../proxy/framegen_inputs.cpp ../proxy/framegen_warp.cpp ../proxy/framegen_capture.cpp ../proxy/framegen_flow.cpp framegen_replay.cpp ../proxy/framegen_check.cpp far_plane_smoke.cpp ../proxy/far_plane.cpp dlaa_displays_smoke.cpp windscreen_smoke.cpp sr_carry_smoke.cpp taa_fix_smoke.cpp jitter_seq_smoke.cpp nr_bridge_smoke.cpp ../proxy/nr_bridge.cpp samplers_smoke.cpp ../proxy/samplers.cpp ../proxy/shots.cpp ../proxy/compose.cpp ../proxy/image_check.cpp ../proxy/focus_geometry.cpp
               ../proxy/focus_cull.cpp ../proxy/fwd_rec.cpp ../proxy/common.cpp ../proxy/settings.cpp ../proxy/live_cfg.cpp ../proxy/clones.cpp ../proxy/hooks.cpp ../proxy/live_track_mesh.cpp live_track_mesh_smoke.cpp ../proxy/resolve.cpp ../proxy/hook_prof.cpp ../proxy/sysinfo.cpp ../proxy/diag.cpp
               ../proxy/sun_fx.cpp ../proxy/sky_dither.cpp ../proxy/sr_probe.cpp ../proxy/sr_cb.cpp ../proxy/mvr_vs.cpp ../proxy/mvr_ps.cpp ../proxy/mvr_pass.cpp ../proxy/mvr_motion.cpp ../proxy/taa_views.cpp ../proxy/windscreen.cpp ../proxy/gpu.cpp
               panel_smoke.cpp ../proxy/panel_ui.cpp ${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends/RmlUi_Renderer_DX11.cpp
               ../proxy/panel.rc ../proxy/fps_hud.cpp perf_overlay_smoke.cpp
               ../proxy/perf_wine.cpp perf_wine_smoke.cpp)
target_include_directories(qvfr_proxy_smoke PRIVATE ../proxy)
target_link_libraries(qvfr_proxy_smoke PRIVATE qvfr_shaders qvfr_dxbc nvapi nvof openvr_0912 openxr_headers minhook d3d11 dxgi d3dcompiler windowscodecs ole32 shell32
                      bcrypt version psapi RmlUi::Core gdi32 dbghelp)
target_include_directories(qvfr_proxy_smoke PRIVATE ${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends)
set_source_files_properties(${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends/RmlUi_Renderer_DX11.cpp PROPERTIES
                            COMPILE_OPTIONS "/wd4005")
target_compile_options(qvfr_proxy_smoke PRIVATE /W4)
add_dependencies(qvfr_proxy_smoke qvfr_proxy)
# The NR bridge's NGX code needs only the DLSS SDK's headers (it calls the driver's core through GetProcAddress).
set(QVFR_SMOKE_DLSS_SDK ${PROJECT_SOURCE_DIR}/third_party/dlss-310.9.16)
if(EXISTS ${QVFR_SMOKE_DLSS_SDK}/include/nvsdk_ngx.h)
  set_source_files_properties(../proxy/nr_bridge.cpp PROPERTIES COMPILE_DEFINITIONS QVFR_HAVE_NGX_HEADERS)
  target_include_directories(qvfr_proxy_smoke SYSTEM PRIVATE ${QVFR_SMOKE_DLSS_SDK}/include)
endif()
