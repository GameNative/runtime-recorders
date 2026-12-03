# runtime-recorders
Two small Windows x64 libraries that list the managed methods a game's runtime compiled, written to a local file:
`gn-clr-recorder.dll` for .NET (CoreCLR 6 and later) and `mono-profiler-gnmethods.dll` for Mono.

Build: `dotnet/build.sh` and `mono/build.sh` (Linux x86-64 or macOS; each fetches the pinned llvm-mingw toolchain).
