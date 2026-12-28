#!/bin/bash
# Builds the Neptune guest driver (d3d11.dll, dxgi.dll, d3d12.dll, PE) with llvm-mingw into build/client (or build/client-i386 when ARCH=i386).
# LLVM_MINGW: the llvm-mingw folder (Voile downloads it, see its sources.json). Needs meson and ninja.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
: "${LLVM_MINGW:?set LLVM_MINGW to the llvm-mingw folder}"
ARCH="${ARCH:-x86_64}"
case "$ARCH" in
  x86_64)
    TRIPLET="x86_64-w64-mingw32"
    CPU_FAMILY="x86_64"
    CPU="x86_64"
    B="$HERE/build/client"
    ;;
  i386|x86)
    TRIPLET="i686-w64-mingw32"
    CPU_FAMILY="x86"
    CPU="i686"
    B="$HERE/build/client-i386"
    ;;
  *)
    echo "unsupported ARCH=$ARCH (expected x86_64 or i386)" >&2
    exit 2
    ;;
esac
mkdir -p "$B"
cat > "$B/cross-mingw.txt" <<CROSS
[binaries]
c = '$LLVM_MINGW/bin/${TRIPLET}-clang'
cpp = '$LLVM_MINGW/bin/${TRIPLET}-clang++'
ar = '$LLVM_MINGW/bin/${TRIPLET}-ar'
strip = '$LLVM_MINGW/bin/${TRIPLET}-strip'
windres = '$LLVM_MINGW/bin/${TRIPLET}-windres'
pkg-config = 'false'

[host_machine]
system = 'windows'
cpu_family = '$CPU_FAMILY'
cpu = '$CPU'
endian = 'little'

[properties]
needs_exe_wrapper = true
CROSS
[ -f "$B/build.ninja" ] || meson setup "$B" "$HERE/mesa" --cross-file="$B/cross-mingw.txt" \
  -Dbuildtype=release -Db_lto=false -Dexpat=disabled -Dgallium-drivers= -Dglx=disabled -Dneptune=true \
  -Dopengl=false -Dplatforms= -Dvulkan-drivers= -Dwrap_mode=nodownload -Dxmlconfig=disabled -Dzlib=disabled \
  -Dzstd=disabled -Dnpt_wsi=wsd
ninja -j "${JOBS:-4}" -C "$B" src/virtio/neptune/d3d11.dll src/virtio/neptune/dxgi.dll src/virtio/neptune/d3d12.dll
ls -l "$B"/src/virtio/neptune/*.dll
