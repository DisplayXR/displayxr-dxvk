#!/bin/sh
# build-dxil.sh — compile the HLSL embedded in cube_d3d12.cpp to SM 6.0 DXIL
# with dxc, one <entry>.dxil per shader entry, for CUBE_DXIL_DIR.
#
#   ./build-dxil.sh [outdir]            # default ./dxil
#   DXC=/opt/dxc/bin/dxc ./build-dxil.sh
#
# Why this exists: under Proton, D3DCompile is Wine's built-in HLSL compiler,
# which aborts on the SM 5.1 unbounded resource arrays the bindless heap (P2)
# is made of ("E5017: Aborting due to not yet implemented feature: Unbounded
# resource arrays"), so the runtime-compile path dies at startup. Microsoft's
# DXC (Linux release, or the Vulkan SDK's dxc) builds every entry as SM 6.0
# DXIL — which is also the path modern titles take through dxil-spirv, where
# the fork's shift injection lives. See README.md, "D3D12 oracle".
#
# The HLSL is ONE raw string literal between /*HLSL-BEGIN*/ and /*HLSL-END*/
# in cube_d3d12.cpp (the marker lines carry the R"hlsl( / )hlsl"; delimiters);
# the bindless slot defines are read from the kIdx* enum so they cannot drift.
set -eu
cd "$(dirname "$0")"

SRC=cube_d3d12.cpp
OUT=${1:-dxil}
DXC=${DXC:-dxc}

if ! command -v "$DXC" >/dev/null 2>&1; then
    echo "build-dxil.sh: dxc not found (DXC=$DXC) — install Microsoft's DirectXShaderCompiler release or set DXC=/path/to/dxc" >&2
    exit 1
fi

TMP=$(mktemp -d "${TMPDIR:-/tmp}/cube12-hlsl.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
HLSL="$TMP/cube12.hlsl"

# Lines strictly between the two marker lines == the shader text, byte for byte.
# Each marker must occur exactly once (a comment spelling it out would open the
# range early and leak the R"hlsl( delimiter into the HLSL).
for m in 'HLSL-BEGIN' 'HLSL-END'; do
    c=$(grep -c "/\*$m\*/" "$SRC")
    if [ "$c" -ne 1 ]; then
        echo "build-dxil.sh: expected exactly one /*$m*/ marker in $SRC, found $c" >&2
        exit 1
    fi
done
sed -n '/\/\*HLSL-BEGIN\*\//,/\/\*HLSL-END\*\//p' "$SRC" | sed '1d;$d' > "$HLSL"
if ! [ -s "$HLSL" ] || ! grep -q 'vs_main' "$HLSL"; then
    echo "build-dxil.sh: could not extract the HLSL between /*HLSL-BEGIN*/ and /*HLSL-END*/ in $SRC" >&2
    exit 1
fi

# -D IDX_*=<slot> from the kIdx* enum (the same values compileShader passes to D3DCompile).
DEFS=
for pair in IDX_NRM:kIdxNrm IDX_COL:kIdxCol IDX_INSTOS:kIdxInstOS IDX_INSTCOL:kIdxInstCol \
            IDX_DEPTH:kIdxDepth IDX_INTER:kIdxInter IDX_FOG:kIdxFog; do
    macro=${pair%%:*}; sym=${pair#*:}
    v=$(sed -n "s/.*[^A-Za-z0-9_]$sym *= *\([0-9][0-9]*\).*/\1/p" "$SRC" | head -n 1)
    if [ -z "$v" ]; then
        echo "build-dxil.sh: $sym = <number> not found in $SRC" >&2
        exit 1
    fi
    DEFS="$DEFS -D $macro=$v"
done

mkdir -p "$OUT"
status=0
for spec in vs_main:vs vs_inst:vs vs_srv:vs ps_main:ps vs_fs:vs ps_fs:ps cs_fog:cs cs_args:cs; do
    entry=${spec%%:*}; stage=${spec#*:}
    echo "+ $DXC -T ${stage}_6_0 -E $entry$DEFS -Fo $OUT/$entry.dxil $HLSL"
    # shellcheck disable=SC2086  # $DEFS is a word list on purpose (POSIX sh: no arrays)
    if ! "$DXC" -T "${stage}_6_0" -E "$entry" $DEFS -Fo "$OUT/$entry.dxil" "$HLSL"; then
        echo "build-dxil.sh: dxc failed for $entry (${stage}_6_0)" >&2
        status=1
    elif ! [ -s "$OUT/$entry.dxil" ]; then
        echo "build-dxil.sh: dxc produced no output for $entry" >&2
        status=1
    fi
done
[ "$status" -eq 0 ] || exit "$status"
echo "built: $OUT/{vs_main,vs_inst,vs_srv,ps_main,vs_fs,ps_fs,cs_fog,cs_args}.dxil — run with CUBE_DXIL_DIR=$OUT"
