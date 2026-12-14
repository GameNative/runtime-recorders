# runtime-recorders
Two small Windows x64 libraries that list the managed methods a game's runtime compiled, written to a local file:
`gn-clr-recorder.dll` for .NET (CoreCLR 6 and later) and `mono-profiler-gnmethods.dll` for Mono.
The Mono recorder also writes the type arguments of each generic method instance it saw compiled (format in
`mono/ginst.h`). It is built twice: `mono-profiler-gnmethods.dll` (x64, imports Unity's `mono-2.0-bdwgc.dll`) and
`mono-profiler-gnmethods-x86.dll` (x86, imports Wine Mono's `libmono-2.0-x86.dll`, for 32-bit .NET Framework games;
it goes in the game's folder under the name `mono-profiler-gnmethods.dll`, with `MONO_PROFILE=gnmethods:<dir>`).

Build: `dotnet/build.sh` and `mono/build.sh` (Linux x86-64 or macOS; each fetches the pinned llvm-mingw toolchain).
