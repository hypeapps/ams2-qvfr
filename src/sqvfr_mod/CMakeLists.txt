# The Sim-QVFR mod: sim-qvfr-ams2-qvfr.dll with its mod.json in build/mods/<Config>/ams2-qvfr/ (the folder Sim-QVFR's
# developer mode points at: its developer_folder is build/mods/<Config>). The zip a player adds:
#   cmake --build --preset release --target sqvfr_mod_zip_ams2_qvfr  ->  build/sqvfr-mod-ams2-qvfr-<version>.zip
include(${PROJECT_SOURCE_DIR}/third_party/sqvfr-sdk-2.0.4/cmake/SqvfrMod.cmake)

# mod.json in the source has no version: the mod's version is the project's.
set(QVFR_MOD_MANIFEST ${CMAKE_CURRENT_SOURCE_DIR}/mod.json)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${QVFR_MOD_MANIFEST})
file(READ ${QVFR_MOD_MANIFEST} qvfr_mod_manifest)
string(JSON qvfr_mod_manifest SET "${qvfr_mod_manifest}" version "\"${QVFR_VERSION_FULL}\"")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/mod.json.new "${qvfr_mod_manifest}\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/mod.json.new ${CMAKE_CURRENT_BINARY_DIR}/mod.json COPYONLY)

# settings.json: the Rendering and Upscaling cards, on Sim-QVFR's own Picture tab (their sections' "tab"; without a
# layout.json the game keeps the core's Picture and Headset tabs, and the launcher adds the mod's sections to them).
sqvfr_add_mod(ams2_qvfr
  SOURCES mod_entry.cpp checks.cpp views.cpp atlas.cpp settings.cpp status.cpp
  MANIFEST ${CMAKE_CURRENT_BINARY_DIR}/mod.json
  SETTINGS settings.json)
target_compile_definitions(sqvfr_mod_ams2_qvfr PRIVATE QVFR_MOD_VERSION="${QVFR_VERSION_FULL}"
                           QVFR_SQVFR_SDK_VERSION="${SQVFR_SDK_VERSION}")
# The render library: the engine patches, the focus groups and their clones (the same as the standalone proxy's).
target_link_libraries(sqvfr_mod_ams2_qvfr PRIVATE qvfr_render bcrypt d3d11 dxgi)
# The upscalers' runtime files beside the mod's DLL (qvfr::SetRuntimeDir), as the proxy has them in x64\qvfr.
if(QVFR_HAVE_DLSS_SDK)
  add_custom_command(TARGET sqvfr_mod_ams2_qvfr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_DLSS_SDK}/bin/nvngx_dlss.dll
            $<TARGET_FILE_DIR:sqvfr_mod_ams2_qvfr>/nvngx_dlss.dll
    VERBATIM)
endif()
if(QVFR_HAVE_FSR_SDK)
  add_custom_command(TARGET sqvfr_mod_ams2_qvfr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_FSR_SDK}/bin/amd_fidelityfx_loader_dx12.dll
            $<TARGET_FILE_DIR:sqvfr_mod_ams2_qvfr>/amd_fidelityfx_loader_dx12.dll
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QVFR_FSR_SDK}/bin/amd_fidelityfx_upscaler_dx12.dll
            $<TARGET_FILE_DIR:sqvfr_mod_ams2_qvfr>/amd_fidelityfx_upscaler_dx12.dll
    VERBATIM)
endif()
# DLSS5's loader: the player's nvngx_dlssnr.dll goes beside it (mod.json keepFiles keeps it through updates).
add_dependencies(sqvfr_mod_ams2_qvfr qvfr_nr_forwarder)
add_custom_command(TARGET sqvfr_mod_ams2_qvfr POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:qvfr_nr_forwarder>
          $<TARGET_FILE_DIR:sqvfr_mod_ams2_qvfr>/$<TARGET_FILE_NAME:qvfr_nr_forwarder>
  VERBATIM)

# A stand-in for a proxy older than the pass-through: openvr_api.dll in old_proxy\ beside the test.
add_library(qvfr_sqvfr_mod_test_old_proxy SHARED test/old_proxy.cpp)
set_target_properties(qvfr_sqvfr_mod_test_old_proxy PROPERTIES OUTPUT_NAME openvr_api
                      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/old_proxy)

# Test without the game: the mod's sizes and atlas layout, then loads the mod DLL and calls sqvfr_mod_entry and
# qvfr_start with a stand-in host, alone, beside the standalone proxy (rendering, passing through, older) and beside
# OpenComposite.
add_executable(qvfr_sqvfr_mod_test test/main.cpp views.cpp settings.cpp status.cpp)
target_include_directories(qvfr_sqvfr_mod_test PRIVATE ${SQVFR_SDK_INCLUDE} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(qvfr_sqvfr_mod_test PRIVATE QVFR_MOD_VERSION="${QVFR_VERSION_FULL}"
                           QVFR_TEST_MOD_DLL="$<TARGET_FILE:sqvfr_mod_ams2_qvfr>"
                           QVFR_TEST_SETTINGS_JSON="${CMAKE_CURRENT_SOURCE_DIR}/settings.json"
                           QVFR_TEST_PROXY_DLL="$<TARGET_FILE:qvfr_proxy>"
                           QVFR_TEST_OLD_PROXY_DLL="$<TARGET_FILE:qvfr_sqvfr_mod_test_old_proxy>"
                           QVFR_TEST_OPENCOMPOSITE_DLL="${PROJECT_SOURCE_DIR}/third_party/opencomposite-1.0.1539/bin/win64/openvr_api.dll")
target_compile_options(qvfr_sqvfr_mod_test PRIVATE /W4)
add_dependencies(qvfr_sqvfr_mod_test sqvfr_mod_ams2_qvfr qvfr_proxy qvfr_sqvfr_mod_test_old_proxy)
