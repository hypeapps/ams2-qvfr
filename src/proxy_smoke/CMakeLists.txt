# Proxy test without the game: loads build/bin/<Config>/proxy/openvr_api.dll the way AMS2 does (VR_Init 0.9.12).
# --xr-layer and --openxr-path test the OpenXR path (xr_smoke.cpp), --framegen frame generation.
# --shots, --quad-compose, --image-check, --focus-geometry, --focus-cull and --clones test the shot, composition, image
# check, focus geometry, focus culling and clones modules directly: the render library is linked, the proxy's modules
# the tests use are compiled in.
add_executable(qvfr_proxy_smoke main.cpp xr_smoke.cpp gaze_sync_smoke.cpp gaze_thread_smoke.cpp
               ../proxy/gaze_thread.cpp cpu_isolation_smoke.cpp ../proxy/cpu_isolation.cpp xr_order_smoke.cpp framegen_smoke.cpp
               framegen_picture_smoke.cpp framegen_headset.cpp framegen_openvr_headset.cpp
               ../proxy/framegen.cpp ../proxy/framegen_vr.cpp
               ../proxy/modern_vr.cpp ../proxy/framegen_share.cpp ../proxy/xr_layer_order.cpp sun_fx_smoke.cpp
               mvr_vs_smoke.cpp mvr_ps_smoke.cpp mvr_pass_smoke.cpp mvr_forward_smoke.cpp mvr_motion_smoke.cpp
               mvr_lock_smoke.cpp
               framegen_inputs_smoke.cpp framegen_warp_smoke.cpp ../proxy/framegen_warp.cpp
               ../proxy/framegen_capture.cpp ../proxy/framegen_flow.cpp framegen_replay.cpp far_plane_smoke.cpp mirror_rate_smoke.cpp
               dlaa_displays_smoke.cpp windscreen_smoke.cpp game_sharpen_smoke.cpp fixation_smoke.cpp sr_carry_smoke.cpp taa_fix_smoke.cpp eye_consts_smoke.cpp four_views_smoke.cpp jitter_seq_smoke.cpp
               nr_bridge_smoke.cpp samplers_smoke.cpp context_hooks_smoke.cpp ../proxy/compose.cpp ../proxy/ini_config.cpp ../proxy/live_cfg.cpp
               live_track_mesh_smoke.cpp panel_smoke.cpp ../proxy/panel_ui.cpp
               ${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends/RmlUi_Renderer_DX11.cpp ../proxy/panel.rc
               ../proxy/fps_hud.cpp perf_overlay_smoke.cpp ../proxy/perf_wine.cpp perf_wine_smoke.cpp
               resolve_match_smoke.cpp vectorxr_switch_smoke.cpp ../proxy/vectorxr_switch.cpp
               cpu_profile_smoke.cpp ../proxy/cpu_profile.cpp
               view_crop_smoke.cpp ../proxy/view_crop.cpp ../proxy/vr_system.cpp
               ${PROJECT_SOURCE_DIR}/src/config/ini_file.cpp ${PROJECT_SOURCE_DIR}/src/config/json.cpp)
target_include_directories(qvfr_proxy_smoke PRIVATE ../proxy ${PROJECT_SOURCE_DIR}/src/config)
target_link_libraries(qvfr_proxy_smoke PRIVATE qvfr_render qvfr_render_shaders qvfr_proxy_shaders qvfr_dxbc nvapi nvof openvr_0912
                      openxr_headers minhook d3d11 dxgi
                      d3dcompiler windowscodecs ole32 shell32
                      bcrypt version psapi RmlUi::Core gdi32 dbghelp)
target_include_directories(qvfr_proxy_smoke PRIVATE ${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends)
set_source_files_properties(${PROJECT_SOURCE_DIR}/third_party/rmlui-6.3/Backends/RmlUi_Renderer_DX11.cpp PROPERTIES
                            COMPILE_OPTIONS "/wd4005")
target_compile_options(qvfr_proxy_smoke PRIVATE /W4)
add_dependencies(qvfr_proxy_smoke qvfr_proxy)

# --passthrough's stand-in backend: smoke_fake/openvr_api.dll beside the test.
add_library(qvfr_smoke_fake_backend SHARED fake_backend.cpp)
set_target_properties(qvfr_smoke_fake_backend PROPERTIES OUTPUT_NAME openvr_api
                      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/smoke_fake)
add_dependencies(qvfr_proxy_smoke qvfr_smoke_fake_backend)
