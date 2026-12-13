#!/usr/bin/env bash
# fxc for the Linux build: runs the Windows SDK's x64 fxc.exe under Wine. tools/linux/build.sh gives it to CMake as
# QVFR_FXC.
#   QVFR_FXC_EXE         fxc.exe, from bin/<version>/x64/ of a Windows 10/11 SDK. d3dcompiler_47.dll from the same folder
#                        must be next to it, so the bytecode comes from the SDK's compiler as on Windows (Wine's
#                        built-in d3dcompiler_47 is a different compiler).
#   QVFR_FXC_WINEPREFIX  the Wine prefix, made on first use (build.sh puts it in the build directory)
# fxc reads any argument that starts with "/" as a switch, so Linux absolute paths are rewritten to Z:\... form.
set -euo pipefail
: "${QVFR_FXC_EXE:?set QVFR_FXC_EXE to fxc.exe}"
: "${QVFR_FXC_WINEPREFIX:?set QVFR_FXC_WINEPREFIX to a Wine prefix for fxc}"
export WINEPREFIX="$QVFR_FXC_WINEPREFIX"
export WINEDEBUG=-all
# The native d3dcompiler_47.dll next to fxc.exe; no Mono or Gecko prompts and no menu entries in the new prefix.
export WINEDLLOVERRIDES="d3dcompiler_47=n;mscoree,mshtml,winemenubuilder.exe="
unset DISPLAY WAYLAND_DISPLAY
args=()
for a in "$@"; do
  # A Linux absolute path has at least two components and an existing parent directory; switches (/T, /Fh) do not.
  if [[ "$a" == /*/* && -d "$(dirname -- "$a")" ]]; then
    a="Z:${a//\//\\}"
  fi
  args+=("$a")
done
exec wine "$QVFR_FXC_EXE" "${args[@]}"
