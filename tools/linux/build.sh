#!/usr/bin/env bash
# Cross-builds the Windows x64 binaries on Linux (clang-cl + lld-link, MSVC CRT/SDK from xwin, fxc under Wine).
# Usage: tools/linux/build.sh [--reconfigure] [--diagnostic] [ninja targets...]
#   default targets: qvfr_proxy qvfr_config qvfr_nr_forwarder (the release zip ships all three); "all" builds the tests
#   too. Output: build-linux/bin/Release/ (game layout under proxy/).
# Environment:
#   QVFR_XWIN_DIR    required: the xwin splat (see toolchain-clang-cl.cmake)
#   QVFR_FXC_EXE     required: the Windows SDK's x64 fxc.exe, with d3dcompiler_47.dll next to it (see fxc.sh)
#   QVFR_BUILD_DIR   the build directory, build-linux/ in the repository by default
# Needs on PATH: cmake, ninja, clang-cl, lld-link, llvm-lib, llvm-rc, llvm-mt, llvm-ml64 and wine.
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build="${QVFR_BUILD_DIR:-$repo/build-linux}"

reconfigure=0
diag=OFF
targets=()
for a in "$@"; do
  case "$a" in
    --reconfigure) reconfigure=1 ;;
    --diagnostic) diag=ON ;;
    -h|--help) sed -n '2,10p' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) targets+=("$a") ;;
  esac
done
[ ${#targets[@]} -eq 0 ] && targets=(qvfr_proxy qvfr_config qvfr_nr_forwarder)

[ -n "${QVFR_XWIN_DIR:-}" ] || { echo "build.sh: set QVFR_XWIN_DIR to the xwin splat (see toolchain-clang-cl.cmake)" >&2; exit 2; }
[ -f "${QVFR_FXC_EXE:-}" ] || { echo "build.sh: set QVFR_FXC_EXE to fxc.exe from the Windows SDK (see fxc.sh)" >&2; exit 2; }
# fxc.sh runs fxc.exe in a Wine prefix of its own inside the build directory, never ~/.wine.
export QVFR_FXC_EXE
export QVFR_FXC_WINEPREFIX="$build/fxc-wineprefix"

cache="$build/CMakeCache.txt"
if [ $reconfigure = 1 ] || [ ! -f "$cache" ] || ! grep -q "^QVFR_DIAG_BUILD:BOOL=$diag\$" "$cache"; then
  # Ninja Multi-Config with only Release (the splat has no debug CRT): the same bin/Release/ layout as the preset.
  cmake -S "$repo" -B "$build" -G "Ninja Multi-Config" \
    -DCMAKE_TOOLCHAIN_FILE="$repo/tools/linux/toolchain-clang-cl.cmake" \
    -DCMAKE_CONFIGURATION_TYPES=Release \
    -DQVFR_XWIN_DIR="$QVFR_XWIN_DIR" \
    -DQVFR_FXC="$repo/tools/linux/fxc.sh" \
    -DQVFR_DIAG_BUILD=$diag
fi
status=0
cmake --build "$build" --config Release --target "${targets[@]}" || status=$?
# fxc runs under Wine: stop its wineserver so nothing outlives the build.
WINEPREFIX="$QVFR_FXC_WINEPREFIX" wineserver -k 2>/dev/null || true
[ $status = 0 ] && echo "OK: $build/bin/Release"
exit $status
