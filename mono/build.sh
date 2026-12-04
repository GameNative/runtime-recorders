#!/usr/bin/env bash
# Builds mono-profiler-gnmethods.dll (Windows x64) from gnmethods.c, ginst.c and gnmethods.def.
# Usage: mono/build.sh [output dir]   (default: mono/out)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
source "$here/../toolchain.sh"
out="$(mkdir -p "${1:-$here/out}" && cd "${1:-$here/out}" && pwd)"
bin="$LLVM_MINGW/bin"
obj="$(mktemp -d)"
trap 'rm -rf "$obj"' EXIT
"$bin/x86_64-w64-mingw32-dlltool" -d "$here/gnmethods.def" -l "$obj/libmono-2.0-bdwgc.a"
# host test of the generic instance descriptions and records
cc -std=gnu99 -O2 -Wall -Werror -o "$obj/ginst_test" "$here/tests/ginst_test.c" "$here/ginst.c"
"$obj/ginst_test"
# no C runtime: own entry point, KERNEL32 and the Mono import library only
for src in gnmethods ginst; do
  "$bin/x86_64-w64-mingw32-clang" -O2 -Wall -Werror -ffreestanding -fno-stack-protector -mno-stack-arg-probe -funwind-tables \
    -ffile-prefix-map="$here"=. -c "$here/$src.c" -o "$obj/$src.o"
done
"$bin/x86_64-w64-mingw32-clang" -shared -nostdlib -s -o "$out/mono-profiler-gnmethods.dll" "$obj/gnmethods.o" "$obj/ginst.o" \
  "$obj/libmono-2.0-bdwgc.a" -lkernel32 -Wl,-e,DllEntry -Wl,--dynamicbase -Wl,--exclude-all-symbols -Wl,--no-insert-timestamp
( cd "$out" && { command -v sha256sum >/dev/null && sha256sum mono-profiler-gnmethods.dll || shasum -a 256 mono-profiler-gnmethods.dll; } \
  | tee mono-profiler-gnmethods.dll.sha256 )
