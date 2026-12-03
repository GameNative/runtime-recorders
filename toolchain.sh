# Sourced by the build scripts: sets LLVM_MINGW to the pinned llvm-mingw release.
# Set LLVM_MINGW yourself to use an existing install of the same version.
LLVM_MINGW_VERSION=20260922
if [ -z "${LLVM_MINGW:-}" ]; then
  case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) asset=llvm-mingw-$LLVM_MINGW_VERSION-ucrt-ubuntu-22.04-x86_64
                  sha=bb7bb7654b33d5aa8712acb837c963b2e0c56352560c76105270a3268c665c21 ;;
    Darwin-*)     asset=llvm-mingw-$LLVM_MINGW_VERSION-ucrt-macos-universal
                  sha=52e5f5a7b131021d0c39a37a38fa380a1da7885cd04bd61afd0cd4ecfb8bc1f3 ;;
    *) echo "set LLVM_MINGW to an llvm-mingw $LLVM_MINGW_VERSION (ucrt) install" >&2; exit 1 ;;
  esac
  tc="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/.toolchain"
  if [ ! -x "$tc/$asset/bin/x86_64-w64-mingw32-clang" ]; then
    mkdir -p "$tc"
    curl -fsSL -o "$tc/$asset.tar.xz" \
      "https://github.com/mstorsjo/llvm-mingw/releases/download/$LLVM_MINGW_VERSION/$asset.tar.xz"
    got=$( (command -v sha256sum >/dev/null && sha256sum "$tc/$asset.tar.xz" || shasum -a 256 "$tc/$asset.tar.xz") | cut -d' ' -f1)
    [ "$got" = "$sha" ] || { echo "checksum mismatch for $asset" >&2; exit 1; }
    tar -xJf "$tc/$asset.tar.xz" -C "$tc"
    rm "$tc/$asset.tar.xz"
  fi
  LLVM_MINGW=$tc/$asset
fi
