#!/usr/bin/env bash
# Build tests/stereo/cube_d3d12.exe with mingw-w64 (Linux or macOS host).
#
#   ./build-mingw-d3d12.sh                                   # -> cube_d3d12.exe
#   CXX=x86_64-w64-mingw32-g++-posix ./build-mingw-d3d12.sh  # pick a specific driver
#
# Notes (verified on mingw-w64 13.0.0 / GCC 15.2, macOS Homebrew):
#  * Headers d3d12.h, dxgi1_6.h, d3dcompiler.h and import libs libd3d12.a,
#    libdxgi.a, libd3dcompiler.a (d3dcompiler_47.dll), libdxguid.a all ship in
#    the sysroot (`$CXX -print-sysroot`/x86_64-w64-mingw32/{include,lib}).
#  * -municode  => the entry point is wWinMain.
#  * -ldxguid   => the IID_ID3D12*/IID_IDXGI* symbols live in libdxguid.a.
#  * mingw's d3d12.h defines WIDL_EXPLICIT_AGGREGATE_RETURNS by default on
#    x86_64 (_mingw_mac.h), so the by-value GetDesc / Get*DescriptorHandle-
#    ForHeapStart / GetResourceAllocationInfo wrappers use the MSVC hidden-
#    pointer ABI that vkd3d-proton implements. Do NOT undefine it.
#  * -static    => no libwinpthread-1.dll / libstdc++ DLL imports in a Wine
#                  prefix (same reason as build-mingw.sh).
set -euo pipefail
cd "$(dirname "$0")"

CXX="${CXX:-x86_64-w64-mingw32-g++}"

set -x
"$CXX" -std=c++17 -O2 -Wall -Wextra -municode -mwindows cube_d3d12.cpp -o cube_d3d12.exe \
    -ld3d12 -ldxgi -ld3dcompiler -ldxguid -lgdi32 -luser32 \
    -static-libgcc -static-libstdc++ -static
set +x
echo "built: $(pwd)/cube_d3d12.exe"
