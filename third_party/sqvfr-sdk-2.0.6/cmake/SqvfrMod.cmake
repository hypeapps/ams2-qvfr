# sqvfr_add_mod: builds a Sim-QVFR game mod and the zip a player adds it with (Settings > Mods > Add a mod…, or the
# zip dropped on the launcher window).
#
#   include(path/to/sdk/cmake/SqvfrMod.cmake)
#   sqvfr_add_mod(<name>
#     SOURCES <files...>
#     MANIFEST <mod.json>         # its "id", "version" and "dll" name the DLL, the mod folder and the zip
#     [ID <mod id>]               # optional: when given, must be mod.json's "id"
#     [VERSION <version>]         # optional: when given, must be mod.json's "version"
#     [SETTINGS <settings.json>]  # the Game tab's settings for it (schemas/settings.schema.json)
#     [FILES <more files...>])    # anything else the mod folder holds: layout.json, images, shaders
#
# mod.json is the one place for the id and version: a mismatch with ID or VERSION, or a "dll" other than
# sim-qvfr-<id>.dll, stops the configure with what to fix.
#
# Targets: sqvfr_mod_<name> (the DLL, sim-qvfr-<id>.dll, with mod.json and the other files beside it in
# <build>/mods/<config>/<id>/) and sqvfr_mod_zip_<name> (<build>/sqvfr-mod-<id>-<version>.zip: the mod folder's files at
# the zip's root). Editing mod.json, settings.json or any FILES entry and building again copies it, even when the DLL
# itself didn't change.
#
# The built mod.json is mod.json with "sdk" and "abi" added, written out again by CMake: its keys come out sorted and
# re-indented (the launcher doesn't mind). A file taken out of FILES stays in the mod folder until you delete it (the
# zip lists only the current files).
#
# Needs CMake 3.21 or newer (cmake_minimum_required(VERSION 3.21) or later in your CMakeLists.txt). Built and tested with
# MSVC and the Visual Studio generator (-A x64). With a single-config generator (Ninja), set CMAKE_BUILD_TYPE=Release.
#
# The headers: SQVFR_SDK_INCLUDE when it is set, else the SDK's include\ (a packaged SDK), else the repository's
# src\mod_api (this file inside the Sim-QVFR repository).
include_guard(GLOBAL)

if(CMAKE_VERSION VERSION_LESS 3.21)
  message(FATAL_ERROR "SqvfrMod.cmake needs CMake 3.21 or newer (this is ${CMAKE_VERSION})")
endif()
# The static C runtime (MSVC_RUNTIME_LIBRARY below) needs policy CMP0091, which cmake_minimum_required(VERSION 3.15)
# or later in the including project sets.
cmake_policy(GET CMP0091 _sqvfr_cmp0091)
if(NOT _sqvfr_cmp0091 STREQUAL "NEW")
  message(FATAL_ERROR "SqvfrMod.cmake: your CMakeLists.txt needs cmake_minimum_required(VERSION 3.21) or later (policy "
                      "CMP0091, the mod's static C runtime)")
endif()

if(NOT SQVFR_SDK_INCLUDE)
  if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../include/mod_api.h")
    set(SQVFR_SDK_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../include")
  else()
    set(SQVFR_SDK_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../src/mod_api")
  endif()
endif()
if(NOT EXISTS "${SQVFR_SDK_INCLUDE}/mod_api.h")
  message(FATAL_ERROR "SqvfrMod.cmake: no mod_api.h in '${SQVFR_SDK_INCLUDE}'. Include this file from the SDK's cmake\\ "
                      "folder, or set SQVFR_SDK_INCLUDE to the folder holding mod_api.h and mod.hpp.")
endif()

# The SDK's version (VERSION, written into the SDK zip by package.ps1; "dev" in the repository) and the mod ABI of its
# mod_api.h: stamped into each mod's mod.json ("sdk", "abi"), which the launcher's mods list shows.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../VERSION")
  file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" SQVFR_SDK_VERSION LIMIT_COUNT 1)
endif()
if(NOT SQVFR_SDK_VERSION)
  set(SQVFR_SDK_VERSION "dev")
endif()
file(STRINGS "${SQVFR_SDK_INCLUDE}/mod_api.h" _sqvfr_abi_line REGEX "^#define SQVFR_ABI_VERSION [0-9]+")
string(REGEX MATCH "[0-9]+" SQVFR_SDK_ABI "${_sqvfr_abi_line}")

function(sqvfr_add_mod name)
  cmake_parse_arguments(MOD "" "ID;VERSION;MANIFEST;SETTINGS" "SOURCES;FILES" ${ARGN})
  if(NOT MOD_SOURCES OR NOT MOD_MANIFEST)
    message(FATAL_ERROR "sqvfr_add_mod(${name}): SOURCES and MANIFEST are needed")
  endif()
  # A single-config generator (Ninja, NMake) with no build type would put the mod in mods/<nothing>/<id>.
  get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(NOT multi_config AND NOT CMAKE_BUILD_TYPE)
    message(FATAL_ERROR "sqvfr_add_mod(${name}): with the ${CMAKE_GENERATOR} generator, configure with "
                        "-DCMAKE_BUILD_TYPE=Release (or use the Visual Studio generator)")
  endif()
  # Paths relative to the calling CMakeLists.txt, whatever folder the build runs in.
  foreach(var MANIFEST SETTINGS)
    if(MOD_${var})
      get_filename_component(MOD_${var} "${MOD_${var}}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
  endforeach()
  set(extra "")
  foreach(file IN LISTS MOD_FILES)
    get_filename_component(file "${file}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND extra "${file}")
  endforeach()
  foreach(file IN LISTS MOD_MANIFEST MOD_SETTINGS extra)
    if(NOT EXISTS "${file}")
      message(FATAL_ERROR "sqvfr_add_mod(${name}): no such file: ${file}")
    endif()
  endforeach()

  # mod.json: the id, version and DLL name come from it.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MOD_MANIFEST}")
  file(READ "${MOD_MANIFEST}" manifest)
  string(JSON manifest_type ERROR_VARIABLE json_error TYPE "${manifest}")
  if(json_error OR NOT manifest_type STREQUAL "OBJECT")
    message(FATAL_ERROR "sqvfr_add_mod(${name}): ${MOD_MANIFEST} isn't a JSON object (check its commas and quotes): "
                        "${json_error}")
  endif()
  foreach(key id version dll)
    string(JSON manifest_${key} ERROR_VARIABLE missing GET "${manifest}" ${key})
    if(missing)
      message(FATAL_ERROR "sqvfr_add_mod(${name}): ${MOD_MANIFEST} has no \"${key}\"")
    endif()
  endforeach()
  if(DEFINED MOD_ID AND NOT "${MOD_ID}" STREQUAL "${manifest_id}")
    message(FATAL_ERROR "sqvfr_add_mod(${name}): ID is '${MOD_ID}' but mod.json's \"id\" is '${manifest_id}'. Make "
                        "them the same, or leave ID out (mod.json's is used).")
  endif()
  if(DEFINED MOD_VERSION AND NOT "${MOD_VERSION}" STREQUAL "${manifest_version}")
    message(FATAL_ERROR "sqvfr_add_mod(${name}): VERSION is '${MOD_VERSION}' but mod.json's \"version\" is "
                        "'${manifest_version}'. Make them the same, or leave VERSION out (mod.json's is used).")
  endif()
  set(MOD_ID "${manifest_id}")
  set(MOD_VERSION "${manifest_version}")
  string(LENGTH "${MOD_ID}" id_length)
  if(NOT MOD_ID MATCHES "^[a-z0-9_-]+$" OR id_length GREATER 32)
    message(FATAL_ERROR "sqvfr_add_mod(${name}): mod.json's \"id\" '${MOD_ID}' isn't a mod id (a-z, 0-9, _ and -, up "
                        "to 32)")
  endif()
  if(NOT MOD_VERSION MATCHES "^[0-9A-Za-z.+-]+$")
    message(FATAL_ERROR "sqvfr_add_mod(${name}): mod.json's \"version\" '${MOD_VERSION}' can't name the zip: use "
                        "digits, letters, dots, + and - only (0.2.0, 1.0.0-beta)")
  endif()
  if(NOT manifest_dll STREQUAL "sim-qvfr-${MOD_ID}.dll")
    message(FATAL_ERROR "sqvfr_add_mod(${name}): mod.json's \"dll\" is '${manifest_dll}': it must be "
                        "'sim-qvfr-${MOD_ID}.dll' (the DLL this builds)")
  endif()

  set(target sqvfr_mod_${name})
  set(folder "${CMAKE_BINARY_DIR}/mods/$<CONFIG>/${MOD_ID}")
  add_library(${target} SHARED ${MOD_SOURCES})
  target_include_directories(${target} PRIVATE "${SQVFR_SDK_INCLUDE}")
  target_compile_features(${target} PRIVATE cxx_std_17)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
  endif()
  # The C runtime linked in: a mod loads with only its own folder and System32 searched for DLLs.
  set_target_properties(${target} PROPERTIES
    OUTPUT_NAME "sim-qvfr-${MOD_ID}"
    PREFIX ""
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${folder}")

  # mod.json with the SDK it was built with ("sdk", "abi"), rewritten only when it changes.
  string(JSON manifest SET "${manifest}" sdk "\"${SQVFR_SDK_VERSION}\"")
  string(JSON manifest SET "${manifest}" abi "${SQVFR_SDK_ABI}")
  set(stamped "${CMAKE_CURRENT_BINARY_DIR}/sqvfr_mod_${name}/mod.json")
  file(WRITE "${stamped}.new" "${manifest}\n")
  configure_file("${stamped}.new" "${stamped}" COPYONLY)
  set(files "${stamped}")
  if(MOD_SETTINGS)
    list(APPEND files "${MOD_SETTINGS}")
  endif()
  list(APPEND files ${extra})

  # Each file copied into the mod folder as a build output of its own, so an edit to it lands at the next build.
  set(names "sim-qvfr-${MOD_ID}.dll")
  set(copies "")
  foreach(file IN LISTS files)
    get_filename_component(base "${file}" NAME)
    if(base IN_LIST names)
      message(FATAL_ERROR "sqvfr_add_mod(${name}): two files named ${base} (${file}): the mod folder is flat, so each "
                          "file needs a name of its own")
    endif()
    list(APPEND names "${base}")
    list(APPEND copies "${folder}/${base}")
    add_custom_command(OUTPUT "${folder}/${base}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${folder}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${file}" "${folder}/${base}"
      DEPENDS "${file}"
      COMMENT "Mod folder: ${base}"
      VERBATIM)
  endforeach()
  add_custom_target(sqvfr_mod_files_${name} ALL DEPENDS ${copies})
  add_dependencies(${target} sqvfr_mod_files_${name})

  set(zip "${CMAKE_BINARY_DIR}/sqvfr-mod-${MOD_ID}-${MOD_VERSION}.zip")
  add_custom_target(sqvfr_mod_zip_${name}
    COMMAND ${CMAKE_COMMAND} -E rm -f "${zip}"
    COMMAND ${CMAKE_COMMAND} -E tar cf "${zip}" --format=zip ${names}
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>"
    COMMENT "Zipping the ${MOD_ID} mod: ${zip}"
    VERBATIM)
  add_dependencies(sqvfr_mod_zip_${name} ${target} sqvfr_mod_files_${name})
endfunction()
