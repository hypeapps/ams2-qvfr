# Cross-compiles the project for Windows x64 from Linux: clang-cl + lld-link + llvm-rc + llvm-ml64 against the MSVC
# CRT/STL and Windows SDK unpacked by xwin (https://github.com/Jake-Shadle/xwin):
#   xwin --accept-license splat --use-winsysroot-style --output <dir>
#   ln -s "Windows Kits/10" <dir>/winsdk
# QVFR_XWIN_DIR: that <dir>. The "winsdk" symlink is needed because CMake flag strings and spaces do not mix.
# See tools/linux/build.sh.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

if(NOT QVFR_XWIN_DIR AND DEFINED ENV{QVFR_XWIN_DIR})
  set(QVFR_XWIN_DIR "$ENV{QVFR_XWIN_DIR}")
endif()
if(NOT QVFR_XWIN_DIR OR NOT IS_DIRECTORY "${QVFR_XWIN_DIR}/winsdk")
  message(FATAL_ERROR "QVFR_XWIN_DIR must be an xwin splat with a winsdk symlink, see the top of ${CMAKE_CURRENT_LIST_FILE}")
endif()
set(QVFR_XWIN_DIR "${QVFR_XWIN_DIR}" CACHE PATH "xwin splat (winsysroot style)")
# try_compile projects get the toolchain file again; this passes the directory on to them.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES QVFR_XWIN_DIR)

file(GLOB _msvc_vers LIST_DIRECTORIES true "${QVFR_XWIN_DIR}/VC/Tools/MSVC/*")
list(SORT _msvc_vers)
list(GET _msvc_vers -1 _msvc)
file(GLOB _sdk_vers LIST_DIRECTORIES true "${QVFR_XWIN_DIR}/winsdk/Include/*")
list(SORT _sdk_vers)
list(GET _sdk_vers -1 _sdk_inc)
get_filename_component(_sdk_ver "${_sdk_inc}" NAME)
set(_sdk_lib "${QVFR_XWIN_DIR}/winsdk/Lib/${_sdk_ver}")

set(CMAKE_C_COMPILER clang-cl)
set(CMAKE_CXX_COMPILER clang-cl)
set(CMAKE_C_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_LINKER lld-link)
set(CMAKE_AR llvm-lib)
set(CMAKE_RC_COMPILER llvm-rc)
set(CMAKE_MT llvm-mt)
# llvm-ml64 behind a wrapper that rewrites the one MASM directive it lacks (LABEL), see ml64.sh.
set(CMAKE_ASM_MASM_COMPILER "${CMAKE_CURRENT_LIST_DIR}/ml64.sh")

set(_inc_dirs "${_msvc}/include" "${_sdk_inc}/ucrt" "${_sdk_inc}/um" "${_sdk_inc}/shared" "${_sdk_inc}/winrt")
set(_cl_inc "")
set(_rc_inc "")
foreach(d IN LISTS _inc_dirs)
  string(APPEND _cl_inc " /imsvc ${d}")
  string(APPEND _rc_inc " /I ${d}")
endforeach()
# clang-cl's MSVC version follows the STL in the splat (toolset 14.44 -> compiler 19.44, _MSC_VER 1944).
get_filename_component(_msvc_toolset "${_msvc}" NAME)
string(REGEX REPLACE "^14\\.([0-9]+).*" "19.\\1" _msvc_ver "${_msvc_toolset}")
# -mcx16: under clang the STL's <atomic> gives each of its functions [[gnu::target("cx16")]], and clang does not
# inline a function into a caller with fewer target features, so without it every std::atomic load, store and
# fetch_add is an out-of-line call. Every x64 CPU that runs Windows 8.1 or later has CMPXCHG16B.
set(CMAKE_C_FLAGS_INIT "${_cl_inc} -fms-compatibility-version=${_msvc_ver} -mcx16")
set(CMAKE_CXX_FLAGS_INIT "${_cl_inc} -fms-compatibility-version=${_msvc_ver} -mcx16")
set(CMAKE_RC_FLAGS_INIT "${_rc_inc}")
set(CMAKE_ASM_MASM_FLAGS_INIT "")

set(_libpath "/LIBPATH:${_msvc}/lib/x86_64 /LIBPATH:${_sdk_lib}/ucrt/x86_64 /LIBPATH:${_sdk_lib}/um/x86_64")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_libpath}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_libpath}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_libpath}")

# The splat has no debug CRT (msvcrtd.lib) and lld-link rejects /INCREMENTAL:YES, so compiler checks use Release.
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)

set(CMAKE_FIND_ROOT_PATH "${QVFR_XWIN_DIR}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
