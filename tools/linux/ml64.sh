#!/usr/bin/env bash
# llvm-ml64 for src/proxy/generated/thunks.asm: llvm-ml has no "name LABEL type" directive, so the source is copied next
# to the object with such lines turned into "name:" (every use of qvfr_thunk_table gives its size with QWORD PTR, so the
# type is not needed). The other arguments go to llvm-ml64 unchanged; the source is the last one (CMake's rule).
set -euo pipefail
[ $# -ge 1 ] || exec llvm-ml64
src="${!#}"
out=""
prev=""
for a in "$@"; do
  case "$a" in
    -Fo*|/Fo*) [ ${#a} -gt 3 ] && out="${a:3}" ;;
  esac
  [ "$prev" = "-Fo" ] || [ "$prev" = "/Fo" ] && out="$a"
  prev="$a"
done
[ -n "$out" ] || { echo "ml64.sh: no -Fo output in: $*" >&2; exit 2; }
tmp="$out.compat.asm"
sed -E 's/^([A-Za-z_@$?][A-Za-z0-9_@$?]*)[[:space:]]+LABEL[[:space:]]+[A-Za-z]+[[:space:]]*(;.*)?$/\1:/' "$src" > "$tmp"
args=("${@:1:$#-1}")
exec llvm-ml64 "${args[@]}" "$tmp"
