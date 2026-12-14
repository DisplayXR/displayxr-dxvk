#!/usr/bin/env bash
# Build tests/stereo/cube_d3d11.exe with mingw-w64 (Linux or macOS host).
#
#   ./build-mingw.sh              # static import of d3dcompiler_47 (-ld3dcompiler)
#   ./build-mingw.sh --dynamic    # resolve D3DCompile via LoadLibrary at runtime
#   CXX=x86_64-w64-mingw32-g++-posix ./build-mingw.sh   # pick a specific driver
#
# Notes:
#  * -municode  => the entry point is wWinMain (what cube_d3d11.cpp defines).
#  * -ldxguid   => REQUIRED: the plain IID_ID3D11Texture2D symbol lives in
#                  libdxguid.a (verified: without it the link fails with an
#                  undefined reference to IID_ID3D11Texture2D).
#  * -ld3dcompiler => mingw-w64 ships libd3dcompiler.a (an import library for
#                  d3dcompiler_47.dll; verified on mingw-w64 13 / GCC 15).
#                  Under Wine that resolves to the builtin d3dcompiler_47.
#  * -static    => on top of -static-libgcc/-static-libstdc++: a posix-thread
#                  mingw toolchain otherwise leaves a libwinpthread-1.dll import
#                  the Wine prefix does not have, and the exe will not start.
set -euo pipefail
cd "$(dirname "$0")"

CXX="${CXX:-x86_64-w64-mingw32-g++}"
DEFS=()
if [[ "${1:-}" == "--dynamic" ]]; then DEFS+=(-DCUBE_DYNAMIC_D3DCOMPILER); LIBCOMPILER=(); else LIBCOMPILER=(-ld3dcompiler); fi

set -x
"$CXX" -std=c++17 -O2 -Wall -Wextra -municode -mwindows "${DEFS[@]}" cube_d3d11.cpp -o cube_d3d11.exe \
    -ld3d11 -ldxgi "${LIBCOMPILER[@]}" -ldxguid -lgdi32 -luser32 \
    -static-libgcc -static-libstdc++ -static
set +x
echo "built: $(pwd)/cube_d3d11.exe"
