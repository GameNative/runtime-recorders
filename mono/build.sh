#!/usr/bin/env bash
# Builds mono-profiler-gnmethods.dll from gnmethods.c, ginst.c and gnmethods.def, twice:
#   mono-profiler-gnmethods.dll      Windows x64, imports mono-2.0-bdwgc.dll (Unity's runtime)
#   mono-profiler-gnmethods-x86.dll  Windows x86, imports libmono-2.0-x86.dll (Wine Mono's runtime, 32-bit .NET
#                                    Framework games); placed in the game's folder as mono-profiler-gnmethods.dll
# Usage: mono/build.sh [output dir]   (default: mono/out)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
source "$here/../toolchain.sh"
out="$(mkdir -p "${1:-$here/out}" && cd "${1:-$here/out}" && pwd)"
bin="$LLVM_MINGW/bin"
obj="$(mktemp -d)"
trap 'rm -rf "$obj"' EXIT
# host test of the generic instance descriptions and records
cc -std=gnu99 -O2 -Wall -Werror -o "$obj/ginst_test" "$here/tests/ginst_test.c" "$here/ginst.c"
"$obj/ginst_test"
sha() { ( cd "$out" && { command -v sha256sum >/dev/null && sha256sum "$1" || shasum -a 256 "$1"; } | tee "$1.sha256" ); }
# no C runtime: own entry point, KERNEL32 and the Mono import library only
build() {   # build <arch prefix> <runtime dll> <output name> <entry symbol> [extra link inputs...]
  local arch=$1 runtime=$2 name=$3 entry=$4; shift 4
  local o="$obj/$arch"; mkdir -p "$o"
  sed "s/^LIBRARY .*/LIBRARY $runtime/" "$here/gnmethods.def" > "$o/mono.def"
  "$bin/$arch-w64-mingw32-dlltool" -d "$o/mono.def" -l "$o/libmono.a"
  for src in gnmethods ginst; do
    "$bin/$arch-w64-mingw32-clang" -O2 -Wall -Werror -ffreestanding -fno-stack-protector -mno-stack-arg-probe -funwind-tables \
      -ffile-prefix-map="$here"=. -c "$here/$src.c" -o "$o/$src.o"
  done
  "$bin/$arch-w64-mingw32-clang" -shared -nostdlib -s -o "$out/$name" "$o/gnmethods.o" "$o/ginst.o" \
    "$o/libmono.a" -lkernel32 "$@" -Wl,-e,"$entry" -Wl,--dynamicbase -Wl,--exclude-all-symbols -Wl,--no-insert-timestamp
  sha "$name"
}
build x86_64 mono-2.0-bdwgc.dll mono-profiler-gnmethods.dll DllEntry
# 32-bit: 64-bit division and the like come from compiler-rt's builtins (no C runtime)
build i686 libmono-2.0-x86.dll mono-profiler-gnmethods-x86.dll DllEntry@12 "$("$bin/i686-w64-mingw32-clang" -print-libgcc-file-name)"
