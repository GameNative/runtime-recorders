#!/usr/bin/env bash
# Builds mono-profiler-gnmethods.dll (Windows x64) from gnmethods.c and gnmethods.def.
# Usage: mono/build.sh [output dir]   (default: mono/out)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
source "$here/../toolchain.sh"
out="$(mkdir -p "${1:-$here/out}" && cd "${1:-$here/out}" && pwd)"
bin="$LLVM_MINGW/bin"
obj="$(mktemp -d)"
trap 'rm -rf "$obj"' EXIT
"$bin/x86_64-w64-mingw32-dlltool" -d "$here/gnmethods.def" -l "$obj/libmono-2.0-bdwgc.a"
"$bin/x86_64-w64-mingw32-clang" -O2 -Wall -Werror -ffile-prefix-map="$here"=. -c "$here/gnmethods.c" -o "$obj/gnmethods.o"
"$bin/x86_64-w64-mingw32-clang" -shared -static -s -o "$out/mono-profiler-gnmethods.dll" "$obj/gnmethods.o" \
  "$obj/libmono-2.0-bdwgc.a" -Wl,--exclude-all-symbols -Wl,--no-insert-timestamp
( cd "$out" && { command -v sha256sum >/dev/null && sha256sum mono-profiler-gnmethods.dll || shasum -a 256 mono-profiler-gnmethods.dll; } \
  | tee mono-profiler-gnmethods.dll.sha256 )
