#!/usr/bin/env bash
# Builds gn-clr-recorder.dll (Windows x86-64 CoreCLR profiler).
# Usage: dotnet/build.sh [output dir]   (default: dotnet/out)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
source "$here/../toolchain.sh"
out="$(mkdir -p "${1:-$here/out}" && cd "${1:-$here/out}" && pwd)"
cd "$here"
CXX="$LLVM_MINGW/bin/x86_64-w64-mingw32-clang++"

# Host unit test of the file writer.
obj="$(mktemp -d)"
trap 'rm -rf "$obj"' EXIT
c++ -std=c++17 -O1 -Wall tests/writer_test.cpp src/writer.cpp -o "$obj/writer_test"
"$obj/writer_test"

# No C runtime: src/mini_crt.cpp supplies memcpy/memset/strlen/qsort and DllMain is the entry point,
# so the only import is KERNEL32. Exports (src/gn-clr-recorder.def): DllGetClassObject, DllCanUnloadNow.
FLAGS=(-std=c++17 -O2 -Ithird_party/dotnet-runtime -Isrc -fno-exceptions -fno-rtti
       -fno-asynchronous-unwind-tables -fno-stack-protector -ffile-prefix-map="$here"=.
       -Wall -Wno-unknown-pragmas -Wno-unused-parameter)
"$CXX" "${FLAGS[@]}" -c src/recorder.cpp -o "$obj/recorder.o"
"$CXX" "${FLAGS[@]}" -c src/writer.cpp -o "$obj/writer.o"
"$CXX" "${FLAGS[@]}" -c third_party/dotnet-runtime/corprof_i.cpp -o "$obj/corprof_i.o"
"$CXX" "${FLAGS[@]}" -fno-builtin -c src/mini_crt.cpp -o "$obj/mini_crt.o"
"$CXX" -shared -nostdlib -s -o "$out/gn-clr-recorder.dll" \
  "$obj/recorder.o" "$obj/writer.o" "$obj/corprof_i.o" "$obj/mini_crt.o" src/gn-clr-recorder.def \
  -Wl,-e,DllMain -Wl,--no-insert-timestamp \
  -luuid -lkernel32 "$("$CXX" -print-libgcc-file-name)"
( cd "$out" && { command -v sha256sum >/dev/null && sha256sum gn-clr-recorder.dll || shasum -a 256 gn-clr-recorder.dll; } \
  | tee gn-clr-recorder.dll.sha256 )
