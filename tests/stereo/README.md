# `tests/stereo` — minimal D3D11 scene for the stereo-mode fork

`cube_d3d11.cpp` is the smallest forward-rendered D3D11 app that exercises the
fork's stereo path: every draw goes through a render target **and** a D24S8
depth buffer with depth test `LESS` (so the "geometry pass" rule triggers),
and the scene has vertical edges at clearly different depths so a
side-by-side frame is verifiable by eye.

| object | position (LH, camera at origin looking +Z) | spin |
|---|---|---|
| checkerboard ground | y = -1, x in [-10, 10], z in [0, 30] | none |
| near cube (red, 1 unit) | (-1, 0, **2.5**) | 0.5 rad/s |
| mid cube (green, 1.6 units) | (1.5, 0, **6**) | 0.3 rad/s |
| far tall box (blue, 0.8 x 6 x 0.8) | (0, 1, **15**) | 0.2 rad/s |

Vertical FOV 60°, near 0.1, far 100, 1280x720 client window, BLT-model
swapchain (`DXGI_SWAP_EFFECT_DISCARD`, 1 buffer, `R8G8B8A8_UNORM`), feature
level 11_0 (falls back to 10_1 / 10_0). Shaders are embedded HLSL compiled at
runtime with `D3DCompile`. No DirectXMath, no third-party code.

Plus the **instancing oracle** (see below): an 8x8 field of 0.3-unit cubes on
the ground at z = 8..22, drawn with one `DrawIndexedInstanced`, and the **SRV
vertex-fetch oracle**: a row of 6 boxes at z = 11 whose vertex shader reads
everything but position from buffer SRVs.

Env vars: `CUBE_FRAMES=N` exits after N presented frames (headless capture
runs; default infinite), `CUBE_VSYNC=0|1` (default 1), `CUBE_STATIC=1` (freeze
rotation), `CUBE_INSTANCED=0|1` (default 1; 0 drops the instanced field),
`CUBE_SRVFETCH=0|1` (default 1; 0 drops the SRV-fetched row). ESC
or closing the window exits cleanly. The title bar shows `cube_d3d11 — stereo test [frame N]`,
updated every 60 frames.

## Build (Linux or macOS host, mingw-w64)

```sh
# Debian/Ubuntu: apt install g++-mingw-w64-x86-64      macOS: brew install mingw-w64
./build-mingw.sh              # -> cube_d3d11.exe (D3DCompile via -ld3dcompiler)
./build-mingw.sh --dynamic    # -> same, but D3DCompile resolved with LoadLibrary
```

The exact line the script runs:

```sh
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -municode -mwindows cube_d3d11.cpp \
    -o cube_d3d11.exe -ld3d11 -ldxgi -ld3dcompiler -ldxguid -lgdi32 -luser32 \
    -static-libgcc -static-libstdc++ -static
```

* `-municode` ⇒ the entry point is `wWinMain`.
* `-ldxguid` is required: the plain `IID_ID3D11Texture2D` symbol lives in
  `libdxguid.a` (the link fails without it).
* `-ld3dcompiler` is mingw-w64's import library for `d3dcompiler_47.dll`
  (ships with mingw-w64 13; under Wine it resolves to the builtin
  `d3dcompiler_47`). `--dynamic` builds with `-DCUBE_DYNAMIC_D3DCOMPILER`
  instead, which `LoadLibrary`s `d3dcompiler_47.dll` (then `_43`) at runtime —
  no import-table dependency, and a clear error if the DLL is missing.
* `-static` is on top of `-static-libgcc -static-libstdc++`: a posix-thread
  mingw toolchain otherwise leaves a `libwinpthread-1.dll` import that a Wine
  prefix does not have, so the exe would not even start.

## Run under Wine / Proton with the fork's DLLs

Copy the fork's 64-bit `d3d11.dll` and `dxgi.dll` next to the exe (they are
`build.w64/src/d3d11/d3d11.dll` and `build.w64/src/dxgi/dxgi.dll` after a
`meson` build, or the `x64/` folder of a `package-release.sh` tarball), then:

```sh
WINEDLLOVERRIDES="d3d11,dxgi=n,b" DXVK_STEREO=1 \
DXVK_CONFIG="d3d11.stereoSeparation=0.03;d3d11.stereoConvergence=4.0" \
wine cube_d3d11.exe
```

* `WINEDLLOVERRIDES="d3d11,dxgi=n,b"` makes Wine prefer the native DLLs next
  to the exe over its builtin ones (and over a system-installed DXVK).
* `DXVK_CONFIG` takes `key=value;key=value` pairs and overrides `dxvk.conf`
  (fork defaults: `d3d11.stereoSeparation=0.02`, `d3d11.stereoConvergence=2.0`,
  `d3d11.stereoOutput=sbs`; `DXVK_STEREO=1` is the env override for
  `d3d11.stereo`).
  `stereoSeparation` is the eye offset in world units (the scene is in
  metres-ish units: cube sizes 1–1.6, so 0.03–0.06 is a sane range);
  `stereoConvergence` is the zero-parallax plane distance (4.0 sits between
  the near cube at 2.5 and the mid cube at 6).
* Proton: put the same two DLLs next to the exe and run with
  `WINEDLLOVERRIDES="d3d11,dxgi=n,b"` in the launch environment (Steam launch
  options: `WINEDLLOVERRIDES="d3d11,dxgi=n,b" DXVK_STEREO=1 DXVK_CONFIG="..." %command%`).
  Proton bundles its own DXVK, so the override is mandatory there too.
* `DXVK_HUD=1` confirms the fork's DLL is the one that loaded (version string
  in the HUD); `DXVK_LOG_LEVEL=info` prints the parsed `d3d11.stereo*` options.

## What a correct side-by-side frame looks like

With `DXVK_STEREO=1` and SBS output, the 1280x720 window shows **two half-width
copies** of the scene (each squeezed to 640x720): left eye on the left, right
eye on the right. Compare the two halves:

1. **The near red cube (z = 2.5) is displaced the most** between the halves.
   It is in front of the convergence plane (4.0): with the fork's
   `x += sep * (w - convergence)` rule (`sep` = -separation for the left eye,
   +separation for the right) the left-eye copy moves **right** and the
   right-eye copy moves **left**, i.e. the two red cubes sit *closer to the
   seam* between the halves than the mono position (negative parallax).
2. **The mid green cube (z = 6)** is behind the plane and shifts the other way
   (left copy left, right copy right: toward the outer edges), by less.
3. **The far blue box (z = 15)** shifts the most *in absolute terms* of the
   behind-plane objects (|w - c| = 11) but, being far, its screen-space
   disparity is small: its vertical edges are the "far reference".
4. **The checkerboard** shows the gradient: cells near the bottom of the frame
   (close) are offset, cells near the horizon line up.

If both halves are identical the stereo path did not engage (check the HUD
version string and the overrides); if objects shift but the far box shifts
*more* than the near cube, the separation sign or the convergence math is
wrong (near and far objects must move in opposite directions); if only half
the window is drawn, the viewport/scissor duplication is
not covering the second eye.

### A/B with single-eye output

```sh
DXVK_CONFIG="d3d11.stereoSeparation=0.03;d3d11.stereoConvergence=4.0;d3d11.stereoOutput=left"  wine cube_d3d11.exe
DXVK_CONFIG="d3d11.stereoSeparation=0.03;d3d11.stereoConvergence=4.0;d3d11.stereoOutput=right" wine cube_d3d11.exe
```

`stereoOutput=left` / `right` renders one full-size eye each; diff the two
captures (`compare -compose src left.png right.png diff.png` with ImageMagick)
and the disparity shows up as red bands whose width is largest around the red
cube and smallest around the blue box. `stereoSeparation=0` must reproduce the
mono image exactly.

## Screenshots

Deterministic captures: run with `CUBE_FRAMES=300` so the app exits by itself,
grab the screen before it does, and keep the window un-resized (the viewport
follows the client size, so a resized window changes the framing):

```sh
CUBE_FRAMES=300 WINEDLLOVERRIDES="d3d11,dxgi=n,b" DXVK_STEREO=1 \
DXVK_CONFIG="d3d11.stereoSeparation=0.03;d3d11.stereoConvergence=4.0" wine cube_d3d11.exe &
sleep 3
import -window root sbs.png           # ImageMagick, X11 / XWayland
# alternatives: scrot sbs.png | grim sbs.png (Wayland) | gnome-screenshot -f sbs.png
```

Under Steam/Proton the F12 Steam screenshot works as usual. `CUBE_VSYNC=0`
removes the present wait if the capture tool needs the frame counter to move
fast (the title bar counter is the sanity check that the app is rendering).

## Measuring the eye shift exactly

Run with `CUBE_STATIC=1` so every box is square-on and frozen, then measure the
horizontal position of one vertical edge of each box in the left and right halves
of an SBS frame at the window's native size. With camera at the origin, half-width
`W/2` pixels per eye half and `k = 1 / (aspect * tan(fov/2))`, the between-eye
shift of a point at view depth `w` is

    dx_px = 2 * sep * (1 - conv / w) * k * (W/2) / 2      (right minus left)

so a box at `w == conv` must show zero shift: run `d3d11.stereoConvergence=2.5`
(near box still), `6.0` (mid box still) and `15.0` (far box still) as the oracle.
The instanced field never sits in front of the three boxes' front faces (it is
to the left/right of the blue bar and behind the red/green cubes), so these
measurement rows are unaffected by it; the same holds for the SRV-fetched row
(z = 11, low, x = ±0.75 at the closest — clear of the square-on blue bar).

## Instancing oracle

Why: a fork that renders every geometry pass with Vulkan multiview
(`viewMask 0b11`) showed instanced meshes as black garbage on Intel ANV. The
suspect is the driver lowering multiview to instancing — doubling the instance
count and feeding the *raw* instance index to the vertex fetch, so per-instance
attributes and `SV_InstanceID` come out wrong. The three boxes are
non-instanced and could never show it; this field does.

Setup (`CUBE_INSTANCED=1`, the default):

* 64 instances of one 0.15-half-extent cube mesh in **one**
  `DrawIndexedInstanced(36, 64, start, 0, 0)` call.
* Slot 0 = the shared per-vertex buffer (`POSITION`/`NORMAL`/`COLOR`); slot 1
  = a 64 x 28-byte instance buffer with `float3 INSTOFFSET` (offset 0) and
  `float4 INSTCOLOR` (offset 12), both `D3D11_INPUT_PER_INSTANCE_DATA`, step
  rate 1. A second vertex shader (`vs_inst`) and input layout are used; the
  pixel shader is the shared one.
* `instOffset` = grid position: rows z = 8, 10, …, 22 (back-to-front index
  `i / 8`), columns x = -4.5, -3.5, -2.5, -1.5, 1.5, 2.5, 3.5, 4.5 (`i % 8`),
  y = -0.85 (resting on the ground). `instColor` = fully saturated hue
  `i / 64` (red at the front-left, through yellow/green/cyan/blue, magenta at
  the back-right), never black.
* The shader adds `instOffset` to the object-space position (world = identity)
  **and** multiplies the colour by `((iid + iid / 8) & 1) ? 1.0 : 0.5` from
  `SV_InstanceID`, so the instance-rate attribute fetch and the system value
  are both exercised in the same draw. Output = `instColor * lambert`, like
  every other object.

Expected: a regular 8x8 grid of small cubes, each a different hue sweeping
through the spectrum, alternating full/half brightness in a checker (true
checker, not stripes — adjacent cubes in both x and z differ), identical in
both eyes except for the stereo shift (all behind the default convergence
plane, so they shift outward, less than the green cube and about as much as
the blue bar).

Failure signatures (the fork's multiview path mishandles instance data):

* cubes **missing** or only some of the 64 present — instance count / index
  range wrong per view;
* **all 64 at one position** (a single cube, or 64 z-fighting cubes at the
  origin of the field) — the per-instance `INSTOFFSET` fetch reads a constant
  (e.g. instance index 0 or the raw doubled index clamped);
* **black** cubes — `INSTCOLOR` reads zeros (out-of-range instance index);
* **wrong colours** / wrong checker (stripes, or a checker that differs between
  the two eyes) — `SV_InstanceID` is the raw lowered index, not the logical one;
* any of the above in **one eye only** — the second view's instances are the
  ones off by the view count.

`CUBE_INSTANCED=0` removes the field for an A/B against the three-box scene.

## SRV vertex-fetch oracle

Why: a game's base-pass draw of exactly this shape — a **position-only** vertex
stream, a vertex shader that reads its other attributes from **four buffer
SRVs** (an engine's "manual vertex fetch" path), one instance — renders
**black** under the fork's Vulkan multiview, while the IA-fed cubes above
(attributes and instance data from the input assembler) render fine. The
instancing oracle cannot show that; this row does, and covers both
`SV_VertexID`- and `SV_InstanceID`-indexed buffer reads in one draw.

Setup (`CUBE_SRVFETCH=1`, the default; needs feature level 11_0 — on 10.x the
row is skipped with a message on stderr, since structured buffers in a vertex
shader are a `vs_5_0` feature):

* 6 instances of one 0.25-half-extent box mesh in **one**
  `DrawIndexedInstanced(36, 6, start, BaseVertexLocation = base, StartInstanceLocation = 3)`
  — **draw parameters are exercised**: the box is the last mesh appended to
  the shared vertex buffer, so `base` (its first vertex) is nonzero, and its
  indices are stored relative (0..23) so the draw needs that base; the
  instances start at 3. D3D semantics the fork must preserve under
  multiview: `SV_VertexID` = the index value **without BaseVertexLocation**
  (DXVK computes `gl_VertexIndex - gl_BaseVertex`), `SV_InstanceID` = 0-based,
  **StartInstanceLocation not included** (DXVK subtracts `gl_BaseInstance`).
* IA: slot 0 = a **position-only** vertex buffer (`POSITION`,
  `R32G32B32_FLOAT`, stride 12 — a copy of the shared buffer's positions, so
  the shared `R32_UINT` index buffer is used unchanged) + the index buffer.
  The input layout has that one element and nothing else; no instance-rate
  stream.
* The vertex shader also carries the engine's instanced-stereo gate:
  `uint instancedStereoFlag` in the frame cbuffer (always 0 here),
  `eye = flag ? (SV_InstanceID & 1) : 0`, and `if (flag && eye == 1)` emit a
  degenerate position. Inert, but the compiled SPIR-V has the same control
  flow as the game's shader.
* Vertex shader `vs_srv` (`vs_5_0`), four VS shader resources:

  | slot | HLSL | D3D11 buffer | SRV | indexed by |
  |---|---|---|---|---|
  | t0 | `StructuredBuffer<float3> gNormals` | `MISC_BUFFER_STRUCTURED`, stride 12 | `DIMENSION_BUFFER`, `FORMAT_UNKNOWN`, `NumElements` = vertex count | `SV_VertexID` |
  | t1 | `StructuredBuffer<float4> gColors` | `MISC_BUFFER_STRUCTURED`, stride 16 | same, `NumElements` = vertex count | `SV_VertexID` |
  | t2 | `StructuredBuffer<float4> gInstOffsetScale` | `MISC_BUFFER_STRUCTURED`, stride 16 | same, `NumElements` = 9 | `SV_InstanceID` |
  | t3 | `Buffer<float4> gInstColor` | plain `BIND_SHADER_RESOURCE` | `DIMENSION_BUFFER`, `R32G32B32A32_FLOAT`, `NumElements` = 9 | `SV_InstanceID` |

  All four are `USAGE_IMMUTABLE`, bound with one `VSSetShaderResources(0, 4)`
  and unbound after the draw. The per-vertex buffers are laid out like the
  shared vertex buffer: only the box's 24 slots (`base` .. `base + 23`) carry
  real normals/colours, every other slot is a **black sentinel** (zero normal,
  black colour). The per-instance buffers hold the 6 real instances at 0..5
  and **black sentinels at 6..8** (same row, continuing to the right, scale
  1.0). The per-vertex buffers hold the mesh's normals/colours in slots 0..23
  (the rebased index values) and black sentinels elsewhere. So a `SV_VertexID`
  that folds the base vertex in reads base..base+23 = black, and a
  `SV_InstanceID` that leaks the start instance reads 3..8 = the right three
  boxes plus three black ones further right, the left three gone.
* Data: position = `pos * scale + offset` (world = identity), offsets
  x = -3.75, -2.25, -0.75, 0.75, 2.25, 3.75, y = -0.75, z = 11 (behind the
  green cube, in front of the blue bar, between the instanced field's rows at
  z = 10 and 12); scale = 0.8, 0.9, 1.0, 1.1, 1.2, 1.3 (left to right).
  Per-vertex colours = the six face colours (-Z red, +Z green, +X blue,
  -X yellow, +Y cyan, -Y magenta, never black); per-instance colours = the six
  saturated hues red, yellow, green, cyan, blue, magenta. Output colour =
  `gColors[vid] * gInstColor[iid] * lambert(gNormals[vid])`, lit in the vertex
  shader with the shared light; the pass-through to the shared pixel shader
  carries the light direction as the normal so `ps_main` multiplies by exactly
  1.0.

Expected: six lit, coloured boxes of slightly increasing size in a low row at
z = 11 — e.g. the leftmost (red instance) shows a red front face with a dark
red top (cyan × red = black-ish, lit) and a dark side; the second (yellow)
shows a red front, yellow side; the third (green) a green top-ish mix, and so
on — identical in both eyes except for the stereo shift (behind the default
convergence plane, so outward, between the green cube's and the blue bar's
shift).

Failure signatures:

* **black** boxes (silhouettes in the clear colour's place, or black faces) —
  the structured / typed buffer reads return zeros under multiview: the SRV
  bindings (or the SRV→descriptor translation) do not survive the stereo
  path, or `SV_VertexID` / `SV_InstanceID` are out of range. Six black boxes
  **at the right places and sizes** = the per-vertex reads are the broken
  ones (`SV_VertexID` lost `BaseVertexLocation`, landing in the sentinel
  slots) while the per-instance reads are fine;
* boxes **missing** — the position-only stream or the index range is wrong
  per view, or the draw was dropped;
* boxes **misplaced** or all at one spot / one size — the `SV_InstanceID`-
  indexed offset/scale reads a constant (raw lowered instance index, or
  index 0); **three correct boxes + three black ones shifted right** (x = 5.25
  .. 8.25) with the left three gone = `SV_InstanceID` includes
  `StartInstanceLocation` (the `gl_BaseInstance` subtraction was lost);
* right colours but **wrong per-instance tint** (all red, or the same hue on
  every box) — the typed `Buffer<float4>` read is the broken one, the
  structured reads are fine (or vice versa, if sizes vary but tints don't);
* any of the above in **one eye only** — the second view's draw is the one
  losing its resources.

`CUBE_SRVFETCH=0` removes the row for an A/B against the IA-fed scene.

## D3D12 oracle (`cube_d3d12.cpp`) — for the vkd3d-proton stereo fork

The same scene, measurement rows and env knobs as `cube_d3d11.cpp` (camera at
the origin looking +Z, vFOV 60, near 0.1 / far 100 forward-Z with clear 1.0 and
`LESS`, checker ground, red 0.5 box at (-1, 0, 2.5), green 0.8 at (1.5, 0, 6),
blue tall bar at (0, 1, 15), the 8x8 instanced field, the SRV-fetch row;
`CUBE_STATIC=1`, `CUBE_FRAMES`, `CUBE_VSYNC`, `CUBE_INSTANCED`, `CUBE_SRVFETCH`),
so the frozen-scene convergence rows above (`conv = 2.5 / 6.0 / 15.0` → the
matching box shows zero shift) are measured identically — but assembled from
the D3D12 patterns a fork of vkd3d-proton must survive when it (a) gives every
screen-shaped RT/DS/UAV a twin image outside the app's heaps, (b) swaps per-eye
SRV/UAV descriptors through a shadow descriptor heap, (c) injects a clip-space
shift at the last `SV_Position` write and (d) replays every geometry draw twice.
Title bar: `cube_d3d12 — stereo test [frame N]`; ESC / close exits.

| # | pattern | what the app does | bisect knob |
|---|---|---|---|
| P1 | placed resources + aliasing | one 64 MB `D3D12_HEAP_TYPE_DEFAULT` heap (`ALLOW_ONLY_RT_DS_TEXTURES`); the scene depth (`D32_FLOAT`, DSV + SRV) placed at offset 0, the intermediate colour target (`R8G8B8A8_UNORM`, RTV + SRV) at the next 64 KB boundary, and a second colour texture ("alias") placed at the **intermediate's** offset. Per frame: aliasing barrier alias→inter, geometry pass into inter + the placed depth, full-screen pass inter→back buffer, aliasing barrier inter→alias, a small orange marker box rendered into alias, alias's top-left 256x160 px copied onto the back buffer | `CUBE_D3D12_NO_ALIAS=1` (placed resources stay; no alias texture / barriers / pass; the marker is drawn in the main pass instead, so the final image is unchanged) |
| P2 | bindless SRV heap | one shader-visible `CBV_SRV_UAV` heap of 1024; every SRV is reached through SM 5.1 unbounded arrays (`Texture2D gTex[] : register(t0, space1)`, …, seven ranges in one table, **all at table offset 0**, so a shader index is a heap index). Materials (4x4 procedural red / green / blue / checker) at **7 / 300 / 513 / 900**, selected by a root constant; the placed intermediate is sampled by the full-screen pass at **777** and the fog mask at **778**; the placed depth is read by compute at **100**; world matrices at 5 + frame, instance buffer at 50, SRV-fetch-row buffers at 40–43; UAV table = 640 (fog) / 641 (indirect args) | — (always on) |
| P3 | ExecuteIndirect | the instanced field is one `ExecuteIndirect` whose argument buffer is **written by a compute shader** (raw UAV) every frame. **Default:** a `DRAW_INDEXED`-only command signature (stride 20 = `sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)`, no root signature); the per-instance data sits at indices 0..63 and `StartInstanceLocation` is 0, so no instance base is needed (`SV_InstanceID` excludes `StartInstanceLocation` anyway). **Opt-in** `CUBE_D3D12_EI_TEMPLATE=1`: the `{ root constant instBase → param 0 DWORD 3, DrawIndexedInstanced }` signature (stride 24), which needs vkd3d-proton's state-template / DGC path — **stock vkd3d-proton silently drops that draw on the test box** (`d3d12_command_list_execute_indirect`: "Temporary workaround … cannot parse non-draw arguments yet", debug label `DGC skip`), a known limitation, so it is the A/B for whether the fork's DGC path changes anything, not the baseline. The compute shader writes both layouts (plain at byte 0, template at byte 32) | `CUBE_D3D12_NO_INDIRECT=1` (plain `DrawIndexedInstanced(36, 64, …)`); `CUBE_D3D12_EI_TEMPLATE=1` (template signature) |
| P4 | compute UAV pass | `cs_fog` reads the placed depth (SRV 100) and writes a screen-sized `R8_UNORM` **UAV-only** (no RT bind) fog mask = `0.6 + 0.4 * saturate(viewZ / 20)`; the full-screen pass multiplies the colour by it | — (always on) |
| P5 | bundle | the three boxes are drawn from a bundle recorded once at init (same root signature; the per-frame root CBV is inherited from the parent) | `CUBE_D3D12_NO_BUNDLE=1` |
| P6 | plain | one direct queue, 2 frames in flight on one fence, root signature = 4 root constants (texIdx, worldIdx, flags, instBase) + root CBV (viewProj …) + SRV table + UAV table + static point sampler, shaders as **SM 6.0 DXIL from `CUBE_DXIL_DIR`** (built by `build-dxil.sh`, the normal path under Proton — see below) or else `D3DCompile` at runtime (`vs_5_1` / `ps_5_1` / `cs_5_1`), DXGI `FLIP_DISCARD` x 2 buffers (vkd3d-proton requires flip model) | — |

### Build (mingw-w64, Linux or macOS host)

```sh
./build-mingw-d3d12.sh        # -> cube_d3d12.exe
```

The exact line the script runs (verified clean with `-Wall -Wextra` on
mingw-w64 13.0.0 / GCC 15.2, Homebrew macOS):

```sh
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -municode -mwindows cube_d3d12.cpp \
    -o cube_d3d12.exe -ld3d12 -ldxgi -ld3dcompiler -ldxguid -lgdi32 -luser32 \
    -static-libgcc -static-libstdc++ -static
```

mingw-w64 ships everything needed in its sysroot
(`x86_64-w64-mingw32-g++ -print-sysroot`, then `x86_64-w64-mingw32/{include,lib}`):
`d3d12.h` (through `ID3D12GraphicsCommandList7`), `dxgi1_6.h`, `d3dcompiler.h`,
`libd3d12.a`, `libdxgi.a`, `libd3dcompiler.a` (→ `d3dcompiler_47.dll`),
`libdxguid.a` (the `IID_ID3D12*` / `IID_IDXGI*` symbols). The resulting import
table is `d3d12.dll`, `dxgi.dll`, `D3DCOMPILER_47.dll`, `KERNEL32`, `USER32` and
the UCRT `api-ms-win-crt-*` set — no `libwinpthread` / `libstdc++` DLLs. One
ABI point: mingw's `d3d12.h` defines `WIDL_EXPLICIT_AGGREGATE_RETURNS` by
default on x86_64 (`_mingw_mac.h`), which gives `GetDesc`,
`Get{CPU,GPU}DescriptorHandleForHeapStart` and `GetResourceAllocationInfo` the
MSVC hidden-return-pointer ABI that vkd3d-proton implements; the app relies on
the inline by-value wrappers, so do not undefine it.

### Run under Proton / Wine with the fork's vkd3d-proton

vkd3d-proton ships **two** DLLs, `d3d12.dll` and `d3d12core.dll` (plus a `dxgi.dll`
from DXVK in a Proton tree); put the fork's 64-bit copies next to the exe and
override all of them:

```sh
WINEDLLOVERRIDES="d3d12,d3d12core,dxgi=n,b" wine cube_d3d12.exe
# Steam launch options under Proton:
#   WINEDLLOVERRIDES="d3d12,d3d12core,dxgi=n,b" <fork stereo env> %command%
```

Headless capture / frozen measurement work exactly as for the D3D11 oracle
(`CUBE_FRAMES=300 CUBE_STATIC=1 …`, grab the screen before it exits).
`VKD3D_DEBUG=info` logs the loaded build; `VKD3D_SHADER_DUMP_PATH=<dir>` dumps
every DXIL/DXBC blob the fork translates (eight here: `vs_main`, `vs_inst`,
`vs_srv`, `ps_main`, `vs_fs`, `ps_fs`, `cs_fog`, `cs_args`). A first run against
**stock** vkd3d-proton is the mono baseline every pattern must reproduce.

### Shaders: SM 6.0 DXIL via `build-dxil.sh` — the normal way to run under Proton

`cube_d3d12.exe` loads its eight shaders from `CUBE_DXIL_DIR` when that is set
and only falls back to `D3DCompile` (SM 5.1, at runtime) when it is not. Under
Proton the fallback does **not** work: `d3dcompiler_47` there is Wine's
built-in HLSL compiler, and it aborts on the SM 5.1 unbounded resource arrays
the bindless heap (P2) is made of —

    E5017: Aborting due to not yet implemented feature: Unbounded resource arrays

— so every PSO fails at startup. Because the exe is linked `-mwindows` its
stderr is invisible, and with `CUBE_FRAMES` set the error MessageBox is
suppressed, which made this a silent exit until the log file below existed.
SM 6.0 DXIL is also the right input for the thing under test: modern D3D12
titles ship DXIL, which vkd3d-proton translates through dxil-spirv — where the
fork's clip-space shift injection lives — whereas DXBC takes the legacy
vkd3d-shader path.

Build the DXIL set once with Microsoft's DirectX Shader Compiler (the Linux
release of DXC, or the Vulkan SDK's `dxc`; `DXC=/path/to/dxc` overrides):

```sh
./build-dxil.sh            # -> ./dxil/<entry>.dxil
./build-dxil.sh /tmp/dxil  # any output directory
```

The script extracts the HLSL from `cube_d3d12.cpp` (the single raw string
literal between `/*HLSL-BEGIN*/` and `/*HLSL-END*/`), reads the bindless slot
numbers from the `kIdx*` enum (the same values `loadShader` passes to
`D3DCompile`), and runs, per entry:

```sh
dxc -T vs_6_0 -E vs_main -D IDX_NRM=40 -D IDX_COL=41 -D IDX_INSTOS=42 -D IDX_INSTCOL=43 \
    -D IDX_DEPTH=100 -D IDX_INTER=777 -D IDX_FOG=778 -Fo dxil/vs_main.dxil cube12.hlsl
```

(`vs_6_0` for `vs_main` / `vs_inst` / `vs_srv` / `vs_fs`, `ps_6_0` for `ps_main`
/ `ps_fs`, `cs_6_0` for `cs_fog` / `cs_args`; each line is echoed with a `+`
prefix.) Any failing entry makes the script exit non-zero. Rebuild after any
edit to the HLSL — the exe does not check staleness. Then run with the
directory in the environment, as a path the **exe** can open, so under Wine a
`Z:` path or one relative to the working directory:

```sh
CUBE_DXIL_DIR=./dxil WINEDLLOVERRIDES="d3d12,d3d12core,dxgi=n,b" wine cube_d3d12.exe
# Steam launch options under Proton:
#   CUBE_DXIL_DIR=Z:/home/<you>/dxil WINEDLLOVERRIDES="d3d12,d3d12core,dxgi=n,b" <fork stereo env> %command%
```

A missing, truncated or non-`DXBC` `<entry>.dxil` is reported by path and is
fatal; the app does **not** fall back to `D3DCompile` once `CUBE_DXIL_DIR` is
set, so a stale directory cannot silently change which compiler produced the
shaders. There is no `CUBE_HLSL_SM=5_1|6_0` switch, deliberately: `D3DCompile`
(FXC) cannot emit SM 6.0, so the fallback is always SM 5.1 and the DXIL path
is always SM 6.0 — the shader model follows from the path. On real Windows the
fallback works (Microsoft's `d3dcompiler_47` handles SM 5.1 unbounded arrays),
but prefer the DXIL path there too so both OSes exercise the dxil-spirv route.

#### Log file: `cube_d3d12.log`

Everything the app prints to stderr also goes to `cube_d3d12.log`, written next
to the exe (or into `CUBE_LOG_DIR` if set) and truncated on every start: which
shader path was taken and each shader's byte count / source file, the full
`D3DCompile` error text with its HRESULT, the ExecuteIndirect signature in use,
every `… failed (hr=0x…)` diagnostic, the placed-heap layout and the exit line.
A fatal error ends the log with one `fatal: <what> — exit code 1` line and the
process exits 1 (the MessageBox still appears unless `CUBE_FRAMES` is set).
When the window never appears, read the log first:

```sh
cat cube_d3d12.log      # next to cube_d3d12.exe, or $CUBE_LOG_DIR/cube_d3d12.log
```

### Expected image

The D3D11 oracle's scene — checker ground, red / green / blue boxes, the 8x8
hue-swept instanced field, the six-box SRV-fetch row at z = 11 — **plus**:

* the **fog tint**: near things darker (red cube x 0.65, green x 0.72, blue bar
  x 0.90, instanced field / SRV row ≈ x 0.8–0.9, sky and far ground x 1.0). It
  never moves an edge, so every measurement row is unchanged;
* a small **orange marker box** at (-4.2, 2.3, 5.0) — top-left of the frame
  (around pixel 115, 72 at 1280x720), inside the 256x160 region the alias pass
  copies back. That region is pure clear colour in the D3D11 image and clear of
  every measurement row (red cube's leftmost edge is at x ≈ 266, the blue bar's
  top at y ≈ 194).

Under the fork, both halves of an SBS frame must show all of that with the
stereo shifts of the D3D11 section (the marker is in front of the default
convergence plane only when `conv > 5`).

### Failure signatures per pattern

* **P1 placed + aliasing** — the twin's lifetime across
  `D3D12_RESOURCE_BARRIER_TYPE_ALIASING` is the thing under test.
  *Top-left 256x160 region wrong in one eye* (black, garbage, or a stale copy
  of that eye's scene corner instead of sky + marker) = the alias twin was not
  (re)activated / discarded after the aliasing barrier; *marker missing in one
  eye* = the alias twin's clear or draw was not replayed; *the whole scene
  wrong in eye 1 but right in eye 0* (or vice versa) = the intermediate's twin
  was clobbered when the alias twin was written (both twins must live outside
  the app heap, at distinct addresses); *everything right but the depth
  ordering wrong in one eye* (boxes drawn through the ground) = the placed
  depth's twin was not bound / cleared for that eye. `CUBE_D3D12_NO_ALIAS=1`
  removes the aliasing barriers while keeping the placed resources: if the
  image is then correct, the aliasing handling is the bug, not placement.
* **P2 bindless heap** — *the full-screen pass shows the same eye twice*
  (both halves identical even though a `stereoOutput=left`/`right` A/B of the
  geometry differs) = slot 777 (the intermediate's SRV) was not swapped to the
  twin in the shadow heap; *fog halo offset from the objects in one eye*
  (dark silhouettes beside the boxes) = slot 778 / the fog UAV at 640 was not
  swapped, so eye 1 is tinted by eye 0's fog (or the compute pass read eye 0's
  depth at slot 100); *wrong material colours* (boxes swapping colours, a
  checker box) = the shadow half's material descriptors (7/300/513/900) were
  not copied, i.e. a non-stereo descriptor missing from the second half;
  *black boxes* = descriptors at those indices are empty in the second half.
* **P3 ExecuteIndirect** — with the default `DRAW_INDEXED`-only signature the
  8x8 field **must render under stock vkd3d-proton**; that is the baseline.
  *The instanced field missing in one eye* = the indirect draw was not
  replayed; *field missing in both eyes* = the UAV-written argument buffer was
  read before the compute write, i.e. the UAV→INDIRECT_ARGUMENT barrier was
  not duplicated for the replay. `CUBE_D3D12_NO_INDIRECT=1` is the A/B against
  a plain draw. With `CUBE_D3D12_EI_TEMPLATE=1` (the `{CONSTANT, DRAW_INDEXED}`
  signature) the field is **absent even under stock** on the test box's
  driver / vkd3d-proton pair — `d3d12_command_list_execute_indirect` logs
  "Temporary workaround … cannot parse non-draw arguments yet" and skips the
  draw (`DGC skip`); that is a known vkd3d-proton limitation, not a fork bug.
  Its value is as a probe: if the fork's DGC / state-template path changes
  anything, this is where it shows. *Field drawn but every cube at the
  field's first position, or the wrong 64* = the root-constant argument
  (`instBase`) was not re-applied on the replay.
* **P4 compute UAV pass** — *no fog tint at all* = the UAV-only texture was
  not stereo-tagged and the pass was skipped / wrote nothing; *tint in one eye
  only* = the dispatch was not replayed for eye 1; *tint offset* as in P2.
* **P5 bundle** — *the three boxes missing in one eye* (ground, field and SRV
  row still there) = `ExecuteBundle` was not replayed per eye; *missing in both
  eyes* = the inherited root CBV did not survive the bundle's
  `SetGraphicsRootSignature` under the fork. `CUBE_D3D12_NO_BUNDLE=1` records
  the same draws directly.
* **P6** — *only half the window drawn* / *identical halves* / *far box
  shifting more than the near cube*: see the D3D11 section (same rules).
* The instancing and SRV-fetch oracles keep their D3D11 failure signatures
  (black boxes, wrong `SV_InstanceID` checker, three boxes + three black ones
  shifted right) — here the buffers are read through the bindless heap
  (40–43, 50), so a wrong read also points at the shadow half.

Semantics the fork must preserve, unchanged from D3D11: `SV_VertexID` excludes
`BaseVertexLocation`, `SV_InstanceID` excludes `StartInstanceLocation` (the
SRV-fetch row draws with base vertex ≠ 0 and start instance 3).
