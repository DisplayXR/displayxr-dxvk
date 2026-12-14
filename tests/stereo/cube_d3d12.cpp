// cube_d3d12.cpp — the D3D12 twin of cube_d3d11.cpp: the SAME scene (camera at
// the origin looking +Z, vFOV 60, near 0.1 / far 100 forward-Z, clear 1.0,
// depth LESS, checker ground, red 0.5 box at (-1,0,2.5), green 0.8 at (1.5,0,6),
// blue tall bar at (0,1,15), the 8x8 instanced field, the SRV-fetch row) so the
// frozen-scene convergence rows of tests/stereo/README.md measure identically —
// but built from exactly the D3D12 patterns a stereo fork of vkd3d-proton must
// survive (twin images outside the app's heaps, per-eye shadow descriptor
// heap, clip-space shift at the last SV_Position write, draw replay):
//
//  P1  PLACED RESOURCES + ALIASING: one 64 MB DEFAULT heap (RT/DS textures
//      only); the scene depth (D32, DSV+SRV) and the intermediate colour target
//      (RGBA8, RTV+SRV) are PLACED in it at fixed offsets, and a second colour
//      texture ("alias") is placed at the INTERMEDIATE'S offset. Per frame:
//      aliasing barrier (alias->inter), geometry pass into inter + placed depth,
//      full-screen copy pass inter -> back buffer, aliasing barrier
//      (inter->alias), a marker box rendered into alias, and alias's top-left
//      256x160 copied onto the back buffer. CUBE_D3D12_NO_ALIAS=1 keeps the
//      placed resources but drops the alias texture/barriers/pass (the marker
//      is then drawn in the main pass so the final image is unchanged).
//  P2  BINDLESS SRV HEAP: ONE shader-visible CBV_SRV_UAV heap of 1024; every
//      SRV is reached through SM 5.1 unbounded arrays (`gTex[] : t0,space1`,
//      ...) whose descriptor ranges all start at heap slot 0, so a shader index
//      IS a heap index: materials at 7/300/513/900 (root constant), the placed
//      intermediate at 777 and the fog mask at 778 (the full-screen pass), the
//      placed depth at 100 (compute), world matrices / instance / SRV-row
//      buffers at 5-6 / 50 / 40-43. UAV table: fog 640, indirect args 641.
//  P3  EXECUTEINDIRECT: the instanced field is ONE ExecuteIndirect whose
//      argument buffer is WRITTEN BY A COMPUTE SHADER (raw UAV) every frame.
//      Default: a DRAW_INDEXED-only command signature (stride 20 =
//      sizeof D3D12_DRAW_INDEXED_ARGUMENTS; per-instance data sits at indices
//      0..63 and StartInstanceLocation is 0, so no instance base is needed).
//      CUBE_D3D12_EI_TEMPLATE=1 = the {root constant instBase, DrawIndexed-
//      Instanced} signature (stride 24, needs vkd3d-proton's state-template /
//      DGC path) — STOCK vkd3d-proton silently DROPS that draw on the test
//      box ("Temporary workaround ... cannot parse non-draw arguments yet",
//      debug label "DGC skip"), so it is opt-in: the A/B for whether the
//      fork's DGC path changes anything. CUBE_D3D12_NO_INDIRECT=1 draws the
//      field with a plain DrawIndexedInstanced.
//  P4  COMPUTE UAV PASS: cs_fog reads the placed depth (SRV 100) and writes a
//      screen-sized R8_UNORM UAV-only "fog" mask (nearness tint); the
//      full-screen pass multiplies the colour by it.
//  P5  BUNDLE: the three boxes are drawn from a bundle recorded once at init
//      (CUBE_D3D12_NO_BUNDLE=1 records the same draws directly).
//  P6  plain: one direct queue, 2 frames in flight (one fence), root signature
//      = 4 root constants (texIdx, worldIdx, flags, instBase) + root CBV
//      (viewProj etc.) + SRV table + UAV table + static point sampler,
//      shaders as SM 6.0 DXIL from CUBE_DXIL_DIR (build-dxil.sh / dxc) or else
//      D3DCompile vs_5_1/ps_5_1/cs_5_1 at runtime, DXGI FLIP_DISCARD x2
//      (vkd3d-proton needs flip model).
//
// Env:  CUBE_FRAMES=N, CUBE_VSYNC=0|1, CUBE_STATIC=1, CUBE_INSTANCED=0|1,
//       CUBE_SRVFETCH=0|1 (as cube_d3d11) + the three CUBE_D3D12_NO_* knobs
//       + CUBE_D3D12_EI_TEMPLATE=1 (see P3);
//       CUBE_DXIL_DIR=<dir> loads <dir>/<entry>.dxil instead of D3DCompile
//       (under Proton D3DCompile is Wine's compiler, which aborts on SM 5.1
//       unbounded resource arrays: "E5017 ... Unbounded resource arrays");
//       CUBE_LOG_DIR=<dir> places cube_d3d12.log (default: next to the exe).
// Log:  every diagnostic goes to stderr AND cube_d3d12.log — a -mwindows exe
//       has no visible stderr under Proton and CUBE_FRAMES suppresses the
//       MessageBox; a fatal error ends the log with "fatal: ..." and exits 1.
// Keys: ESC / close exit. Title: "cube_d3d12 — stereo test [frame N]".
// Build: build-mingw-d3d12.sh (mingw-w64; d3d12/dxgi/d3dcompiler/dxguid);
//        build-dxil.sh (dxc) for the DXIL set.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

// ---------------------------------------------------------------------------
// Matrix helpers — identical to cube_d3d11.cpp: row-major, row-vector math
// (world * view * proj), left-handed, TRANSPOSED on upload for HLSL's default
// column_major packing (StructuredBuffer<float4x4> packs the same way).
// ---------------------------------------------------------------------------
struct Mat4 { float m[4][4]; };
static Mat4 matIdentity() { Mat4 r = {}; r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f; return r; }
static Mat4 matMul(const Mat4& a, const Mat4& b) {
    Mat4 r = {};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
static Mat4 matTranspose(const Mat4& a) { Mat4 r; for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) r.m[i][j] = a.m[j][i]; return r; }
static Mat4 matTranslate(float x, float y, float z) { Mat4 r = matIdentity(); r.m[3][0] = x; r.m[3][1] = y; r.m[3][2] = z; return r; }
static Mat4 matRotY(float a) {
    Mat4 r = matIdentity(); const float c = std::cos(a), s = std::sin(a);
    r.m[0][0] = c; r.m[0][2] = -s; r.m[2][0] = s; r.m[2][2] = c; return r;
}
static Mat4 matPerspectiveFovLH(float fovY, float aspect, float zn, float zf) {   // z=zn -> 0, z=zf -> 1
    const float ys = 1.0f / std::tan(fovY * 0.5f); Mat4 r = {};
    r.m[0][0] = ys / aspect; r.m[1][1] = ys; r.m[2][2] = zf / (zf - zn); r.m[2][3] = 1.0f; r.m[3][2] = -zn * zf / (zf - zn);
    return r;
}

// ---------------------------------------------------------------------------
// Geometry (as cube_d3d11 + a UV): one shared VB/IB. Boxes get corner UVs
// (their textures are flat colours); the ground gets world-derived UVs so one
// 4x4 checker texel == one 2x2-unit cell with the D3D11 light/dark parity.
// ---------------------------------------------------------------------------
struct Vertex { float pos[3]; float nrm[3]; float col[3]; float uv[2]; };
struct Mesh   { UINT indexStart, indexCount; };
static std::vector<Vertex> g_verts;
static std::vector<UINT>   g_indices;

static void appendQuad(const float c[3], const float u[3], const float v[3], const float col[3], bool groundUV) {
    const float n[3] = { -(u[1] * v[2] - u[2] * v[1]), -(u[2] * v[0] - u[0] * v[2]), -(u[0] * v[1] - u[1] * v[0]) };
    const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    const float su[4] = { -1, -1, 1, 1 }, sv[4] = { -1, 1, 1, -1 };
    const UINT base = (UINT)g_verts.size();
    for (int i = 0; i < 4; ++i) {
        Vertex vtx;
        for (int k = 0; k < 3; ++k) { vtx.pos[k] = c[k] + su[i] * u[k] + sv[i] * v[k]; vtx.nrm[k] = n[k] / nl; vtx.col[k] = col[k]; }
        if (groundUV) { vtx.uv[0] = (vtx.pos[0] + 10.0f) / 8.0f; vtx.uv[1] = vtx.pos[2] / 8.0f; }
        else          { vtx.uv[0] = (su[i] + 1.0f) * 0.5f;       vtx.uv[1] = (sv[i] + 1.0f) * 0.5f; }
        g_verts.push_back(vtx);
    }
    const UINT idx[6] = { 0, 1, 2, 0, 2, 3 };               // CW seen from the normal side = front
    for (UINT i : idx) g_indices.push_back(base + i);
}
static Mesh appendBox(float hx, float hy, float hz, const float col[3]) {
    Mesh mesh = { (UINT)g_indices.size(), 0 };
    const float faces[6][3][3] = {
        { { 0, 0, -hz }, {  hx, 0, 0 }, { 0, hy, 0 } }, { { 0, 0, hz }, { -hx, 0, 0 }, { 0, hy, 0 } },
        { { hx, 0, 0 }, { 0, 0,  hz }, { 0, hy, 0 } }, { { -hx, 0, 0 }, { 0, 0, -hz }, { 0, hy, 0 } },
        { { 0, hy, 0 }, { hx, 0, 0 }, { 0, 0, hz } },  { { 0, -hy, 0 }, { hx, 0, 0 }, { 0, 0, -hz } },
    };
    for (const auto& f : faces) appendQuad(f[0], f[1], f[2], col, false);
    mesh.indexCount = (UINT)g_indices.size() - mesh.indexStart; return mesh;
}
static Mesh appendGround() {                               // y=-1, x [-10,10], z [0,30], 2x2 cells
    Mesh mesh = { (UINT)g_indices.size(), 0 };
    const float white[3] = { 1, 1, 1 }, u[3] = { 1, 0, 0 }, v[3] = { 0, 0, 1 };
    for (int iz = 0; iz < 15; ++iz) for (int ix = 0; ix < 10; ++ix) {
        const float c[3] = { -9.0f + 2.0f * ix, -1.0f, 1.0f + 2.0f * iz };
        appendQuad(c, u, v, white, true);
    }
    mesh.indexCount = (UINT)g_indices.size() - mesh.indexStart; return mesh;
}

// Instanced field (P3): 64 x {float3 off; float4 col} in a StructuredBuffer
// (stride 28) indexed by instBase + SV_InstanceID. Same grid/hues as D3D11.
struct Inst { float off[3]; float col[4]; };
static const UINT kInstCount = 64;
static void buildInstances(Inst out[kInstCount]) {
    for (UINT i = 0; i < kInstCount; ++i) {
        const UINT c = i & 7, r = i >> 3;
        out[i].off[0] = (c < 4) ? -4.5f + 1.0f * (float)c : 1.5f + 1.0f * (float)(c - 4);
        out[i].off[1] = -0.85f; out[i].off[2] = 8.0f + 2.0f * (float)r;
        const float h = 6.0f * (float)i / (float)kInstCount; const int s = (int)h; const float f = h - (float)s;
        const float rgb[6][3] = { { 1, f, 0 }, { 1 - f, 1, 0 }, { 0, 1, f }, { 0, 1 - f, 1 }, { f, 0, 1 }, { 1, 0, 1 - f } };
        for (int k = 0; k < 3; ++k) out[i].col[k] = rgb[s][k];
        out[i].col[3] = 1.0f;
    }
}

// ---------------------------------------------------------------------------
// Bindless heap slot map (P2). The HLSL sees the same numbers via macros.
// ---------------------------------------------------------------------------
enum : UINT {
    kHeapSize   = 1024,
    kIdxWorld0  = 5,      // + frame index: StructuredBuffer<float4x4> (per frame in flight)
    kIdxTexRed  = 7, kIdxTexGreen = 300, kIdxTexBlue = 513, kIdxTexChecker = 900,   // materials
    kIdxNrm = 40, kIdxCol = 41, kIdxInstOS = 42, kIdxInstCol = 43,                // SRV-fetch row (t0..t3 of D3D11)
    kIdxInst    = 50,     // instanced field StructuredBuffer<Inst>
    kIdxDepth   = 100,    // placed depth as R32_FLOAT SRV (compute)
    kIdxFogUAV  = 640, kIdxArgsUAV = 641,   // UAV table base = 640 (u0 = fog, u1 = indirect args)
    kIdxInter   = 777,    // the PLACED intermediate (the descriptor a shadow heap must swap)
    kIdxFog     = 778,    // fog mask SRV
};
enum { kSlotGround = 0, kSlotRed, kSlotGreen, kSlotBlue, kSlotMarker, kSlotIdentity, kWorldSlots = 8 };
enum { kFlagUntextured = 1 };

// ONE contiguous raw string literal between the two HLSL-BEGIN / HLSL-END
// marker comments: build-dxil.sh extracts the lines strictly between the marker
// lines and feeds them to dxc, so keep the R"hlsl( / )hlsl"; delimiters ON the
// marker lines, the HLSL between them, and the marker spelling unique in this file.
static const char kShaderSrc[] = /*HLSL-BEGIN*/ R"hlsl(
cbuffer Frame : register(b0) {           // root CBV, one per frame in flight
    float4x4 viewProj;                   // uploaded transposed
    uint worldBufIdx, instBufIdx, instancedStereoFlag, fieldIndexCount;
    uint fieldIndexStart, fieldInstances; float zNear, zFar;
};
cbuffer Draw : register(b1) {            // 4 root constants
    uint texIdx, worldIdx, flags, instBase;
};
struct Inst { float3 off; float4 col; };
// P2: every range below starts at heap slot 0 -> shader index == heap index.
Texture2D<float4>          gTex[]      : register(t0, space1);
StructuredBuffer<float4x4> gWorlds[]   : register(t0, space2);
StructuredBuffer<Inst>     gInst[]     : register(t0, space3);
Texture2D<float>           gTexF[]     : register(t0, space4);   // depth (100), fog (778)
StructuredBuffer<float3>   gNrmBuf[]   : register(t0, space5);
StructuredBuffer<float4>   gF4Buf[]    : register(t0, space6);
Buffer<float4>             gTypedBuf[] : register(t0, space7);
RWTexture2D<float>         gFogOut     : register(u0);          // heap 640
RWByteAddressBuffer        gArgsOut    : register(u1);          // heap 641
SamplerState               gPoint      : register(s0);

struct VSIn  { float3 pos : POSITION; float3 nrm : NORMAL; float3 col : COLOR; float2 uv : TEXCOORD; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; float3 col : COLOR; float2 uv : TEXCOORD; };
VSOut vs_main(VSIn i) {
    VSOut o; float4x4 world = gWorlds[worldBufIdx][worldIdx];
    o.pos = mul(mul(float4(i.pos, 1.0), world), viewProj);
    o.nrm = mul(float4(i.nrm, 0.0), world).xyz; o.col = i.col; o.uv = i.uv; return o;
}
// P3: per-instance data from the bindless structured buffer. instBase is the
// root constant: 0 on the default DRAW_INDEXED-only path (SV_InstanceID = 0..63
// since StartInstanceLocation is 0), written by the indirect argument only
// under CUBE_D3D12_EI_TEMPLATE=1; checker from SV_InstanceID as in D3D11.
VSOut vs_inst(VSIn i, uint iid : SV_InstanceID) {
    VSOut o; Inst inst = gInst[instBufIdx][instBase + iid];
    o.pos = mul(float4(i.pos + inst.off, 1.0), viewProj);
    o.nrm = i.nrm; o.col = inst.col.rgb * ((((iid + (iid >> 3)) & 1) != 0) ? 1.0 : 0.5); o.uv = 0; return o;
}
// SRV vertex-fetch row — same semantics as cube_d3d11's vs_srv: SV_VertexID
// excludes BaseVertexLocation, SV_InstanceID excludes StartInstanceLocation.
struct VSSrvIn { float3 pos : POSITION; uint vid : SV_VertexID; uint iid : SV_InstanceID; };
VSOut vs_srv(VSSrvIn i) {
    VSOut o; o.uv = 0;
    uint eye = instancedStereoFlag > 0 ? (i.iid & 1) : 0;
    if (instancedStereoFlag > 0 && eye == 1) { o.pos = 0; o.nrm = 0; o.col = 0; return o; }
    float4 os = gF4Buf[IDX_INSTOS][i.iid];
    o.pos = mul(float4(i.pos * os.w + os.xyz, 1.0), viewProj);
    float3 n = normalize(gNrmBuf[IDX_NRM][i.vid]);
    float  d = saturate(dot(n, normalize(float3(-0.4, 0.8, -0.6)))) * 0.75 + 0.25;
    o.nrm = float3(-0.4, 0.8, -0.6);
    o.col = gF4Buf[IDX_COL][i.vid].rgb * gTypedBuf[IDX_INSTCOL][i.iid].rgb * d; return o;
}
float4 ps_main(VSOut i) : SV_Target {
    float3 n = normalize(i.nrm), l = normalize(float3(-0.4, 0.8, -0.6));
    float  d = saturate(dot(n, l)) * 0.75 + 0.25;
    float3 t = (flags & 1) ? float3(1, 1, 1) : gTex[texIdx].Sample(gPoint, i.uv).rgb;   // P2: root-constant index
    return float4(t * i.col * d, 1.0);
}
// Full-screen pass: the placed intermediate (777) x the UAV-written fog (778).
float4 vs_fs(uint vid : SV_VertexID) : SV_Position {
    float2 p = float2((vid << 1) & 2, vid & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps_fs(float4 pos : SV_Position) : SV_Target {
    int3 px = int3(int2(pos.xy), 0);
    return float4(gTex[IDX_INTER].Load(px).rgb * gTexF[IDX_FOG].Load(px), 1.0);
}
// P4: nearness tint from the placed depth (forward-Z: d = 0 near, 1 far).
[numthreads(8, 8, 1)]
void cs_fog(uint3 id : SV_DispatchThreadID) {
    uint w, h; gTexF[IDX_DEPTH].GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float d  = gTexF[IDX_DEPTH].Load(int3(id.xy, 0));
    float vz = zNear * zFar / (zFar - d * (zFar - zNear));
    gFogOut[id.xy] = 0.6 + 0.4 * saturate(vz / 20.0);    // red 0.65, green 0.72, blue 0.90, sky 1.0
}
// P3: GPU-written indirect arguments, both layouts every frame:
//   bytes  0..19  plain DrawIndexedInstanced args (the default DRAW_INDEXED-only
//                 signature; StartInstanceLocation 0 -> SV_InstanceID = 0..63),
//   bytes 32..55  { instBase root constant, DrawIndexedInstanced args } for the
//                 CUBE_D3D12_EI_TEMPLATE=1 {CONSTANT, DRAW_INDEXED} signature.
[numthreads(1, 1, 1)]
void cs_args(uint3 id : SV_DispatchThreadID) {
    gArgsOut.Store(0, fieldIndexCount); gArgsOut.Store(4, fieldInstances); gArgsOut.Store(8, fieldIndexStart);
    gArgsOut.Store(12, 0u); gArgsOut.Store(16, 0u);
    gArgsOut.Store(32, 0u); gArgsOut.Store(36, fieldIndexCount); gArgsOut.Store(40, fieldInstances);
    gArgsOut.Store(44, fieldIndexStart); gArgsOut.Store(48, 0u); gArgsOut.Store(52, 0u);
}
)hlsl"; /*HLSL-END*/

// ---------------------------------------------------------------------------
// Application state.
// ---------------------------------------------------------------------------
struct CBFrame {
    Mat4 viewProj; uint32_t worldBufIdx, instBufIdx, instancedStereoFlag, fieldIndexCount;
    uint32_t fieldIndexStart, fieldInstances; float zNear, zFar; float pad[40];   // 256 B
};
struct Object { Mesh mesh; float x, y, z; float rate; UINT slot; UINT texIdx; };
static const UINT kFrames = 2, kSrvInstCount = 6, kSrvStartInst = 3, kSrvInstElems = 9;
static const UINT64 kHeapBytes = 64ull << 20, kUploadBytes = 256 + kWorldSlots * 64;
static const UINT kMarkerW = 256, kMarkerH = 160;         // alias-pass copy region (sky in the D3D11 image)

static struct App {
    HWND hwnd = nullptr; UINT width = 1280, height = 720;
    bool running = true, resizePending = false, vsync = true, instanced = true, srvfetch = true;
    bool useBundle = true, useIndirect = true, useAlias = true;
    bool eiTemplate = false;   // CUBE_D3D12_EI_TEMPLATE=1: {CONSTANT, DRAW_INDEXED} signature instead of DRAW_INDEXED-only
    uint64_t maxFrames = 0;
    IDXGIFactory4*            factory = nullptr;
    ID3D12Device*             dev = nullptr;
    ID3D12CommandQueue*       queue = nullptr;
    IDXGISwapChain3*          swap = nullptr;
    ID3D12Fence*              fence = nullptr; HANDLE fenceEvent = nullptr; uint64_t fenceNext = 1, fenceVal[kFrames] = {};
    ID3D12CommandAllocator*   alloc[kFrames] = {}, *bundleAlloc = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr, *bundle = nullptr;
    ID3D12DescriptorHeap*     rtvHeap = nullptr, *dsvHeap = nullptr, *srvHeap = nullptr;
    UINT                      rtvInc = 0, srvInc = 0;
    ID3D12RootSignature*      rs = nullptr;
    ID3D12PipelineState*      psoScene = nullptr, *psoInst = nullptr, *psoSrv = nullptr, *psoFs = nullptr, *psoFog = nullptr, *psoArgs = nullptr;
    ID3D12CommandSignature*   cmdSig = nullptr;
    ID3D12Resource*           vb = nullptr, *ib = nullptr, *vbPos = nullptr, *instBuf = nullptr, *srvBuf[4] = {}, *tex[4] = {}, *args = nullptr;
    ID3D12Resource*           upload[kFrames] = {}; uint8_t* uploadPtr[kFrames] = {};
    D3D12_VERTEX_BUFFER_VIEW  vbv = {}, vbvPos = {}; D3D12_INDEX_BUFFER_VIEW ibv = {};
    // Sized set (recreated on resize). P1: heap + 3 placed resources; P4: fog.
    ID3D12Heap*               heap = nullptr;
    ID3D12Resource*           back[kFrames] = {}, *depth = nullptr, *inter = nullptr, *alias = nullptr, *fog = nullptr;
    D3D12_RESOURCE_STATES     backState[kFrames] = {}, depthState = {}, interState = {}, aliasState = {}, fogState = {}, argsState = {};
    bool                      aliasActive = false;    // alias was the last occupant of the shared offset
    std::vector<IUnknown*>    objs;                   // everything not in the sized set, released in reverse
} g;

template <typename T> static void safeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }
template <typename T> static T* track(T* p) { if (p) g.objs.push_back(p); return p; }

// ---------------------------------------------------------------------------
// Logging. Every diagnostic goes to stderr AND to cube_d3d12.log (next to the
// exe, or in CUBE_LOG_DIR): the exe is -mwindows, so under Proton its stderr is
// invisible, and CUBE_FRAMES suppresses the MessageBox — without the file a
// startup failure is a silent exit. fail() records the message; fatalExit()
// ends the log with one "fatal: ..." line and yields exit code 1.
// ---------------------------------------------------------------------------
static FILE* g_log = nullptr;
static char  g_lastFail[512] = "unknown error";
static bool  g_failed = false;
#if defined(__MINGW_PRINTF_FORMAT)
__attribute__((format(__MINGW_PRINTF_FORMAT, 1, 2)))
#elif defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
static void logLine(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt); std::vfprintf(stderr, fmt, ap); va_end(ap); std::fputc('\n', stderr); std::fflush(stderr);
    if (!g_log) return;
    va_start(ap, fmt); std::vfprintf(g_log, fmt, ap); va_end(ap); std::fputc('\n', g_log); std::fflush(g_log);
}
static void openLog() {
    wchar_t path[1024];
    const wchar_t* dir = _wgetenv(L"CUBE_LOG_DIR");
    if (dir && *dir) {
        const size_t n = wcslen(dir); const bool sep = dir[n - 1] == L'\\' || dir[n - 1] == L'/';
        swprintf(path, 1024, L"%ls%lscube_d3d12.log", dir, sep ? L"" : L"\\");
    } else {
        const DWORD n = GetModuleFileNameW(nullptr, path, 1024 - 16);   // room for the file name
        wchar_t* slash = nullptr;
        for (DWORD i = 0; i < n; ++i) if (path[i] == L'\\' || path[i] == L'/') slash = path + i;
        wcscpy(slash ? slash + 1 : path, L"cube_d3d12.log");
    }
    g_log = _wfopen(path, L"w");
    if (!g_log) std::fprintf(stderr, "cube_d3d12: cannot open log file %ls (errno %d: %s)\n", path, errno, std::strerror(errno));
    else logLine("cube_d3d12: log file %ls", path);
}
static bool fail(const char* what, HRESULT hr) {
    std::snprintf(g_lastFail, sizeof g_lastFail, "%s failed (hr=0x%08lx)", what, (unsigned long)hr);
    g_failed = true;
    logLine("cube_d3d12: %s", g_lastFail);
    if (!g.maxFrames) MessageBoxA(g.hwnd, g_lastFail, "cube_d3d12", MB_OK | MB_ICONERROR);
    return false;
}
static int fatalExit() {
    logLine("fatal: %s — exit code 1", g_lastFail);
    if (g_log) { std::fclose(g_log); g_log = nullptr; }
    return 1;
}
static D3D12_CPU_DESCRIPTOR_HANDLE cpuAt(UINT i) { auto h = g.srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * g.srvInc; return h; }
static D3D12_GPU_DESCRIPTOR_HANDLE gpuAt(UINT i) { auto h = g.srvHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (UINT64)i * g.srvInc; return h; }
static D3D12_CPU_DESCRIPTOR_HANDLE rtvAt(UINT i) { auto h = g.rtvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * g.rtvInc; return h; }
static D3D12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE t) { D3D12_HEAP_PROPERTIES p = {}; p.Type = t; return p; }
static D3D12_RESOURCE_DESC bufDesc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d = {}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = bytes; d.Height = 1;
    d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = flags; return d;
}
static D3D12_RESOURCE_DESC texDesc(DXGI_FORMAT f, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d = {}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h;
    d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1; d.Flags = flags; return d;
}
// Transition barrier that only fires on a real state change (states tracked per resource).
static void transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES next) {
    if (cur == next) return;
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur; b.Transition.StateAfter = next; g.cmd->ResourceBarrier(1, &b); cur = next;
}
static void aliasingBarrier(ID3D12Resource* before, ID3D12Resource* after) {   // P1
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    b.Aliasing.pResourceBefore = before; b.Aliasing.pResourceAfter = after; g.cmd->ResourceBarrier(1, &b);
}
static void waitIdle() {
    const uint64_t v = g.fenceNext++;
    g.queue->Signal(g.fence, v);
    if (g.fence->GetCompletedValue() < v) { g.fence->SetEventOnCompletion(v, g.fenceEvent); WaitForSingleObject(g.fenceEvent, INFINITE); }
}

static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_KEYDOWN: if (wp == VK_ESCAPE) DestroyWindow(h); return 0;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED && LOWORD(lp) && HIWORD(lp)) { g.width = LOWORD(lp); g.height = HIWORD(lp); g.resizePending = true; }
        return 0;
    case WM_DESTROY: g.running = false; PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Shaders / root signature / PSOs.
// ---------------------------------------------------------------------------
static const char* g_dxilDir = nullptr;   // CUBE_DXIL_DIR: load <dir>/<entry>.dxil (SM 6.0, built by build-dxil.sh)

// Shader bytecode for one entry: a prebuilt DXIL file when CUBE_DXIL_DIR is set
// (no silent fallback — a missing file is reported by path and is fatal), else
// D3DCompile at the SM 5.1 target. Both the error blob text and the HRESULT go
// to the log.
static bool loadShader(const char* entry, const char* target, std::vector<uint8_t>& out) {
    if (g_dxilDir) {
        const size_t n = std::strlen(g_dxilDir);
        const bool sep = n && (g_dxilDir[n - 1] == '\\' || g_dxilDir[n - 1] == '/');
        char path[1024]; std::snprintf(path, sizeof path, "%s%s%s.dxil", g_dxilDir, sep ? "" : "\\", entry);
        FILE* f = std::fopen(path, "rb");
        if (!f) {
            logLine("cube_d3d12: shader %s: cannot open %s (errno %d: %s) — build the DXIL set with tests/stereo/build-dxil.sh, or unset CUBE_DXIL_DIR",
                    entry, path, errno, std::strerror(errno));
            return false;
        }
        std::fseek(f, 0, SEEK_END); const long len = std::ftell(f); std::fseek(f, 0, SEEK_SET);
        out.resize(len > 0 ? (size_t)len : 0);
        const bool read = len > 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
        std::fclose(f);
        if (!read) { logLine("cube_d3d12: shader %s: cannot read %s (%ld bytes)", entry, path, len); return false; }
        if (out.size() < 4 || std::memcmp(out.data(), "DXBC", 4) != 0) { logLine("cube_d3d12: shader %s: %s is not a DXBC/DXIL container", entry, path); return false; }
        logLine("cube_d3d12: shader %s: %lu bytes of DXIL from %s", entry, (unsigned long)out.size(), path);
        return true;
    }
    char nrm[8], col[8], ios[8], icol[8], dep[8], inter[8], fog[8];
    std::snprintf(nrm, 8, "%u", kIdxNrm); std::snprintf(col, 8, "%u", kIdxCol); std::snprintf(ios, 8, "%u", kIdxInstOS);
    std::snprintf(icol, 8, "%u", kIdxInstCol); std::snprintf(dep, 8, "%u", kIdxDepth); std::snprintf(inter, 8, "%u", kIdxInter);
    std::snprintf(fog, 8, "%u", kIdxFog);
    const D3D_SHADER_MACRO defs[] = { { "IDX_NRM", nrm }, { "IDX_COL", col }, { "IDX_INSTOS", ios }, { "IDX_INSTCOL", icol },
                                      { "IDX_DEPTH", dep }, { "IDX_INTER", inter }, { "IDX_FOG", fog }, { nullptr, nullptr } };
    ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
    const HRESULT hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, "cube12.hlsl", defs, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    const char* msg = err ? (const char*)err->GetBufferPointer() : nullptr;
    if (FAILED(hr) || !code) {
        logLine("cube_d3d12: D3DCompile(%s, %s) failed (hr=0x%08lx):\n%s", entry, target, (unsigned long)hr, msg ? msg : "(no error blob)");
        if (err) err->Release();
        if (code) code->Release();
        return false;
    }
    if (msg && *msg) logLine("cube_d3d12: D3DCompile(%s, %s) warnings:\n%s", entry, target, msg);
    const uint8_t* b = (const uint8_t*)code->GetBufferPointer();
    out.assign(b, b + code->GetBufferSize());
    logLine("cube_d3d12: shader %s: %lu bytes from D3DCompile %s", entry, (unsigned long)out.size(), target);
    if (err) err->Release();
    code->Release();
    return true;
}

static bool createRootSignature() {
    // [0] 4 root constants b1 | [1] root CBV b0 | [2] SRV table: 7 unbounded ranges
    // (t0 space1..7) ALL at table offset 0 (P2) | [3] UAV table u0..u1 | static s0.
    D3D12_DESCRIPTOR_RANGE srvRanges[7] = {}, uavRange = {};
    for (UINT s = 0; s < 7; ++s) {
        srvRanges[s].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; srvRanges[s].NumDescriptors = UINT_MAX;   // unbounded
        srvRanges[s].BaseShaderRegister = 0; srvRanges[s].RegisterSpace = s + 1; srvRanges[s].OffsetInDescriptorsFromTableStart = 0;
    }
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; uavRange.NumDescriptors = 2; uavRange.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER p[4] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[0].Constants.ShaderRegister = 1; p[0].Constants.Num32BitValues = 4;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[1].Descriptor.ShaderRegister = 0;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[2].DescriptorTable.NumDescriptorRanges = 7; p[2].DescriptorTable.pDescriptorRanges = srvRanges;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[3].DescriptorTable.NumDescriptorRanges = 1; p[3].DescriptorTable.pDescriptorRanges = &uavRange;
    for (auto& rp : p) rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC smp = {};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT; smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    smp.MaxLOD = D3D12_FLOAT32_MAX; smp.ShaderRegister = 0; smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 4; rsd.pParameters = p; rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &smp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) { logLine("cube_d3d12: D3D12SerializeRootSignature: %s", err ? (const char*)err->GetBufferPointer() : "(no error blob)"); safeRelease(err); return fail("D3D12SerializeRootSignature", hr); }
    hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_ID3D12RootSignature, (void**)&g.rs);
    blob->Release(); if (FAILED(hr)) return fail("CreateRootSignature", hr);
    track(g.rs); return true;
}

static bool createPSOs() {
    // The eight entries, in the order build-dxil.sh emits them (the SM 5.1 target
    // is the D3DCompile fallback only; a .dxil file carries its own SM 6.0 target).
    struct Shader { const char* entry; const char* target; std::vector<uint8_t> code; };
    Shader sh[8] = { { "vs_main", "vs_5_1", {} }, { "vs_inst", "vs_5_1", {} }, { "vs_srv", "vs_5_1", {} }, { "ps_main", "ps_5_1", {} },
                     { "vs_fs", "vs_5_1", {} },   { "ps_fs", "ps_5_1", {} },   { "cs_fog", "cs_5_1", {} }, { "cs_args", "cs_5_1", {} } };
    bool ok = true;
    for (Shader& s : sh) ok = loadShader(s.entry, s.target, s.code) && ok;   // load them all so every failure is logged
    if (!ok) return fail("shader load/compile (see cube_d3d12.log)", E_FAIL);
    const auto bc = [&sh](int i) { D3D12_SHADER_BYTECODE b = { sh[i].code.data(), sh[i].code.size() }; return b; };

    const D3D12_INPUT_ELEMENT_DESC ied[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = g.rs;
    d.VS = bc(0); d.PS = bc(3);
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL; d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK; d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;                       // forward-Z, clear 1.0, LESS
    d.InputLayout = { ied, 4 }; d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1; d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.SampleDesc.Count = 1;
    HRESULT hr = g.dev->CreateGraphicsPipelineState(&d, IID_ID3D12PipelineState, (void**)&g.psoScene); track(g.psoScene);
    d.VS = bc(1);
    if (SUCCEEDED(hr)) { hr = g.dev->CreateGraphicsPipelineState(&d, IID_ID3D12PipelineState, (void**)&g.psoInst); track(g.psoInst); }
    d.VS = bc(2); d.InputLayout = { ied, 1 };   // POSITION only
    if (SUCCEEDED(hr)) { hr = g.dev->CreateGraphicsPipelineState(&d, IID_ID3D12PipelineState, (void**)&g.psoSrv); track(g.psoSrv); }
    // Full-screen pass: no IA, no depth, cull none, back-buffer format.
    d.VS = bc(4); d.PS = bc(5);
    d.InputLayout = { nullptr, 0 }; d.DepthStencilState.DepthEnable = FALSE; d.DSVFormat = DXGI_FORMAT_UNKNOWN;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    if (SUCCEEDED(hr)) { hr = g.dev->CreateGraphicsPipelineState(&d, IID_ID3D12PipelineState, (void**)&g.psoFs); track(g.psoFs); }
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {}; cd.pRootSignature = g.rs;
    cd.CS = bc(6);
    if (SUCCEEDED(hr)) { hr = g.dev->CreateComputePipelineState(&cd, IID_ID3D12PipelineState, (void**)&g.psoFog); track(g.psoFog); }
    cd.CS = bc(7);
    if (SUCCEEDED(hr)) { hr = g.dev->CreateComputePipelineState(&cd, IID_ID3D12PipelineState, (void**)&g.psoArgs); track(g.psoArgs); }
    if (FAILED(hr)) return fail("Create*PipelineState", hr);

    // P3: command signature. Default = DRAW_INDEXED only (stride 20, no root
    // signature needed — the instance base is 0 and the data lives at 0..63).
    // CUBE_D3D12_EI_TEMPLATE=1 = {root constant -> param 0 DWORD 3 (instBase),
    // DrawIndexedInstanced} (stride 24): stock vkd3d-proton drops this draw
    // ("DGC skip") on the test box, so it is the opt-in A/B, not the default.
    D3D12_INDIRECT_ARGUMENT_DESC ia[2] = {};
    D3D12_COMMAND_SIGNATURE_DESC cs = {}; cs.pArgumentDescs = ia;
    if (g.eiTemplate) {
        ia[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT; ia[0].Constant.RootParameterIndex = 0;
        ia[0].Constant.DestOffsetIn32BitValues = 3; ia[0].Constant.Num32BitValuesToSet = 1;
        ia[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        cs.ByteStride = 4 + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS); cs.NumArgumentDescs = 2;
    } else {
        ia[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        cs.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS); cs.NumArgumentDescs = 1;
    }
    if (FAILED(hr = g.dev->CreateCommandSignature(&cs, g.eiTemplate ? g.rs : nullptr, IID_ID3D12CommandSignature, (void**)&g.cmdSig))) return fail("CreateCommandSignature", hr);
    track(g.cmdSig);
    logLine("cube_d3d12: ExecuteIndirect signature = %s", g.eiTemplate ? "{CONSTANT instBase, DRAW_INDEXED} stride 24 (CUBE_D3D12_EI_TEMPLATE=1)" : "{DRAW_INDEXED} stride 20 (default)");
    return true;
}

// ---------------------------------------------------------------------------
// Static resources: default-heap buffers/textures filled through upload
// buffers recorded on g.cmd (executed once in initD3D), bindless descriptors.
// ---------------------------------------------------------------------------
static std::vector<ID3D12Resource*> g_staging;              // released after the init submit

static ID3D12Resource* createUpload(const void* data, UINT64 bytes) {
    ID3D12Resource* r = nullptr; const D3D12_HEAP_PROPERTIES hp = heapProps(D3D12_HEAP_TYPE_UPLOAD); const D3D12_RESOURCE_DESC rd = bufDesc(bytes);
    if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_ID3D12Resource, (void**)&r))) return nullptr;
    void* p = nullptr; const D3D12_RANGE none = { 0, 0 };
    if (data && SUCCEEDED(r->Map(0, &none, &p))) { std::memcpy(p, data, (size_t)bytes); r->Unmap(0, nullptr); }
    g_staging.push_back(r); return r;
}
static ID3D12Resource* createDefaultBuffer(const void* data, UINT64 bytes, D3D12_RESOURCE_STATES finalState, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    ID3D12Resource* r = nullptr; const D3D12_HEAP_PROPERTIES hp = heapProps(D3D12_HEAP_TYPE_DEFAULT); const D3D12_RESOURCE_DESC rd = bufDesc(bytes, flags);
    if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_ID3D12Resource, (void**)&r))) return nullptr;
    track(r);
    if (data) { if (ID3D12Resource* up = createUpload(data, bytes)) g.cmd->CopyBufferRegion(r, 0, up, 0, bytes); }
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST; transition(r, st, finalState);
    return r;
}
// 4x4 RGBA8 procedural material texture at bindless slot `idx`.
static bool createTexture4x4(int which, const uint8_t px[64], UINT idx) {
    const D3D12_HEAP_PROPERTIES hp = heapProps(D3D12_HEAP_TYPE_DEFAULT); const D3D12_RESOURCE_DESC rd = texDesc(DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, D3D12_RESOURCE_FLAG_NONE);
    HRESULT hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_ID3D12Resource, (void**)&g.tex[which]);
    if (FAILED(hr)) return fail("CreateCommittedResource(tex)", hr);
    track(g.tex[which]);
    uint8_t rows[4 * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT] = {};                  // 256-byte row pitch
    for (int r = 0; r < 4; ++r) std::memcpy(rows + r * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, px + r * 16, 16);
    ID3D12Resource* up = createUpload(rows, sizeof rows); if (!up) return fail("createUpload(tex)", E_FAIL);
    D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
    dst.pResource = g.tex[which]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT };
    g.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST; transition(g.tex[which], st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
    g.dev->CreateShaderResourceView(g.tex[which], &sd, cpuAt(idx));
    return true;
}
static void bufferSrv(ID3D12Resource* r, UINT idx, UINT elems, UINT stride, DXGI_FORMAT typedFmt) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = typedFmt; sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.FirstElement = 0; sd.Buffer.NumElements = elems; sd.Buffer.StructureByteStride = (typedFmt == DXGI_FORMAT_UNKNOWN) ? stride : 0;
    g.dev->CreateShaderResourceView(r, &sd, cpuAt(idx));
}

static Mesh g_srvMesh; static UINT g_srvBase = 0;
// SRV-fetch row data: exactly cube_d3d11's layout (black sentinels outside 0..23 / 6..8).
static bool createSrvRow() {
    const UINT n = (UINT)g_verts.size(), base = g_srvBase;
    std::vector<float> pos(n * 3), nrm(n * 3, 0.0f), col(n * 4, 0.0f);
    const float faceCol[6][3] = { { 1, 0.2f, 0.2f }, { 0.2f, 1, 0.2f }, { 0.3f, 0.4f, 1 }, { 1, 1, 0.2f }, { 0.2f, 1, 1 }, { 1, 0.2f, 1 } };
    for (UINT i = 0; i < n; ++i) {
        for (int k = 0; k < 3; ++k) pos[i * 3 + k] = g_verts[i].pos[k];
        col[i * 4 + 3] = 1.0f;
        if (i < 24) for (int k = 0; k < 3; ++k) { nrm[i * 3 + k] = g_verts[base + i].nrm[k]; col[i * 4 + k] = faceCol[i / 4][k]; }
    }
    float instOS[kSrvInstElems][4], instCol[kSrvInstElems][4];
    const float hues[kSrvInstCount][3] = { { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 0, 0, 1 }, { 1, 0, 1 } };
    for (UINT i = 0; i < kSrvInstElems; ++i) {
        instOS[i][0] = -3.75f + 1.5f * (float)i; instOS[i][1] = -0.75f; instOS[i][2] = 11.0f;
        instOS[i][3] = (i < kSrvInstCount) ? 0.8f + 0.1f * (float)i : 1.0f;
        for (int k = 0; k < 3; ++k) instCol[i][k] = (i < kSrvInstCount) ? hues[i][k] : 0.0f;
        instCol[i][3] = 1.0f;
    }
    const D3D12_RESOURCE_STATES srvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;   // read in the VS
    g.vbPos = createDefaultBuffer(pos.data(), n * 12, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    g.srvBuf[0] = createDefaultBuffer(nrm.data(), n * 12, srvState);  g.srvBuf[1] = createDefaultBuffer(col.data(), n * 16, srvState);
    g.srvBuf[2] = createDefaultBuffer(instOS, sizeof instOS, srvState); g.srvBuf[3] = createDefaultBuffer(instCol, sizeof instCol, srvState);
    if (!g.vbPos || !g.srvBuf[0] || !g.srvBuf[1] || !g.srvBuf[2] || !g.srvBuf[3]) return fail("createDefaultBuffer(srv row)", E_FAIL);
    g.vbvPos = { g.vbPos->GetGPUVirtualAddress(), n * 12, 12 };
    bufferSrv(g.srvBuf[0], kIdxNrm, n, 12, DXGI_FORMAT_UNKNOWN);  bufferSrv(g.srvBuf[1], kIdxCol, n, 16, DXGI_FORMAT_UNKNOWN);
    bufferSrv(g.srvBuf[2], kIdxInstOS, kSrvInstElems, 16, DXGI_FORMAT_UNKNOWN);
    bufferSrv(g.srvBuf[3], kIdxInstCol, kSrvInstElems, 16, DXGI_FORMAT_R32G32B32A32_FLOAT);   // typed
    return true;
}

// ---------------------------------------------------------------------------
// Sized set: P1 heap + placed depth/inter/alias, P4 fog, back-buffer RTVs.
// RTV heap: 0..1 back buffers, 2 inter, 3 alias. DSV heap: 0 depth.
// ---------------------------------------------------------------------------
static void destroySized() {
    for (UINT i = 0; i < kFrames; ++i) safeRelease(g.back[i]);
    safeRelease(g.fog); safeRelease(g.alias); safeRelease(g.inter); safeRelease(g.depth); safeRelease(g.heap);
}
static bool createSized() {
    HRESULT hr;
    for (UINT i = 0; i < kFrames; ++i) {
        if (FAILED(hr = g.swap->GetBuffer(i, IID_ID3D12Resource, (void**)&g.back[i]))) return fail("IDXGISwapChain::GetBuffer", hr);
        g.dev->CreateRenderTargetView(g.back[i], nullptr, rtvAt(i)); g.backState[i] = D3D12_RESOURCE_STATE_PRESENT;
    }
    // P1: the app heap. ALLOW_ONLY_RT_DS_TEXTURES, 64 MB, default (64 KB) alignment.
    D3D12_HEAP_DESC hd = {}; hd.SizeInBytes = kHeapBytes; hd.Properties = heapProps(D3D12_HEAP_TYPE_DEFAULT);
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
    if (FAILED(hr = g.dev->CreateHeap(&hd, IID_ID3D12Heap, (void**)&g.heap))) return fail("CreateHeap", hr);
    const D3D12_RESOURCE_DESC depthDesc = texDesc(DXGI_FORMAT_D32_FLOAT, g.width, g.height, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const D3D12_RESOURCE_DESC colorDesc = texDesc(DXGI_FORMAT_R8G8B8A8_UNORM, g.width, g.height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_RESOURCE_ALLOCATION_INFO di = g.dev->GetResourceAllocationInfo(0, 1, &depthDesc);   // mingw: WIDL_EXPLICIT_AGGREGATE_RETURNS wrapper
    const D3D12_RESOURCE_ALLOCATION_INFO ci = g.dev->GetResourceAllocationInfo(0, 1, &colorDesc);
    const UINT64 depthOff = 0, colorOff = (di.SizeInBytes + 0xFFFF) & ~0xFFFFull;   // fixed offsets; alias == inter's
    if (colorOff + ci.SizeInBytes > kHeapBytes) return fail("placed resources exceed the 64 MB heap (window too large)", E_OUTOFMEMORY);
    D3D12_CLEAR_VALUE dcv = {}; dcv.Format = DXGI_FORMAT_D32_FLOAT; dcv.DepthStencil.Depth = 1.0f;
    D3D12_CLEAR_VALUE ccv = {}; ccv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ccv.Color[0] = 0.08f; ccv.Color[1] = 0.09f; ccv.Color[2] = 0.12f; ccv.Color[3] = 1.0f;
    if (FAILED(hr = g.dev->CreatePlacedResource(g.heap, depthOff, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dcv, IID_ID3D12Resource, (void**)&g.depth))) return fail("CreatePlacedResource(depth)", hr);
    if (FAILED(hr = g.dev->CreatePlacedResource(g.heap, colorOff, &colorDesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &ccv, IID_ID3D12Resource, (void**)&g.inter))) return fail("CreatePlacedResource(inter)", hr);
    if (g.useAlias && FAILED(hr = g.dev->CreatePlacedResource(g.heap, colorOff, &colorDesc, D3D12_RESOURCE_STATE_COPY_SOURCE, &ccv, IID_ID3D12Resource, (void**)&g.alias))) return fail("CreatePlacedResource(alias)", hr);
    g.depthState = D3D12_RESOURCE_STATE_DEPTH_WRITE; g.interState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; g.aliasState = D3D12_RESOURCE_STATE_COPY_SOURCE; g.aliasActive = false;
    logLine("cube_d3d12: heap 64 MB, depth @0 (%llu B), inter+alias @%llu (%llu B)",
            (unsigned long long)di.SizeInBytes, (unsigned long long)colorOff, (unsigned long long)ci.SizeInBytes);
    // P4: fog mask — committed, UAV-only (no RT bind), R8_UNORM.
    const D3D12_HEAP_PROPERTIES hp = heapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC fogDesc = texDesc(DXGI_FORMAT_R8_UNORM, g.width, g.height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &fogDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_ID3D12Resource, (void**)&g.fog))) return fail("CreateCommittedResource(fog)", hr);
    g.fogState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    // Views: DSV, RTVs, and the bindless slots 100 / 777 / 778 / 640 (P2).
    D3D12_DEPTH_STENCIL_VIEW_DESC dsd = {}; dsd.Format = DXGI_FORMAT_D32_FLOAT; dsd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g.dev->CreateDepthStencilView(g.depth, &dsd, g.dsvHeap->GetCPUDescriptorHandleForHeapStart());
    g.dev->CreateRenderTargetView(g.inter, nullptr, rtvAt(2));
    if (g.alias) g.dev->CreateRenderTargetView(g.alias, nullptr, rtvAt(3));
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
    sd.Format = DXGI_FORMAT_R32_FLOAT;      g.dev->CreateShaderResourceView(g.depth, &sd, cpuAt(kIdxDepth));
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; g.dev->CreateShaderResourceView(g.inter, &sd, cpuAt(kIdxInter));
    sd.Format = DXGI_FORMAT_R8_UNORM;       g.dev->CreateShaderResourceView(g.fog, &sd, cpuAt(kIdxFog));
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_R8_UNORM; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.dev->CreateUnorderedAccessView(g.fog, nullptr, &ud, cpuAt(kIdxFogUAV));
    return true;
}

// P5: the three boxes recorded once. Inherits the parent's root CBV (param 1)
// — same root signature, so inherited root arguments survive; sets its own heaps,
// table, PSO, IA state and per-draw root constants.
static bool recordBundle(const Object* boxes, UINT count) {
    HRESULT hr = g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, g.bundleAlloc, g.psoScene, IID_ID3D12GraphicsCommandList, (void**)&g.bundle);
    if (FAILED(hr)) return fail("CreateCommandList(bundle)", hr);
    track(g.bundle);
    g.bundle->SetDescriptorHeaps(1, &g.srvHeap);
    g.bundle->SetGraphicsRootSignature(g.rs);
    g.bundle->SetGraphicsRootDescriptorTable(2, gpuAt(0));
    g.bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.bundle->IASetVertexBuffers(0, 1, &g.vbv); g.bundle->IASetIndexBuffer(&g.ibv);
    for (UINT i = 0; i < count; ++i) {
        const UINT consts[4] = { boxes[i].texIdx, boxes[i].slot, 0, 0 };
        g.bundle->SetGraphicsRoot32BitConstants(0, 4, consts, 0);
        g.bundle->DrawIndexedInstanced(boxes[i].mesh.indexCount, 1, boxes[i].mesh.indexStart, 0, 0);
    }
    if (FAILED(hr = g.bundle->Close())) return fail("bundle Close", hr);
    return true;
}

static bool initD3D(const Object* boxes, UINT boxCount) {
    HRESULT hr;
    if (FAILED(hr = CreateDXGIFactory2(0, IID_IDXGIFactory4, (void**)&g.factory))) return fail("CreateDXGIFactory2", hr);
    track(g.factory);
    if (FAILED(hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device, (void**)&g.dev))) return fail("D3D12CreateDevice", hr);
    track(g.dev);
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = g.dev->CreateCommandQueue(&qd, IID_ID3D12CommandQueue, (void**)&g.queue))) return fail("CreateCommandQueue", hr);
    track(g.queue);
    // P6: flip-model swap chain, 2 buffers (vkd3d-proton requires flip model).
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = g.width; sd.Height = g.height; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = kFrames; sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(hr = g.factory->CreateSwapChainForHwnd(g.queue, g.hwnd, &sd, nullptr, nullptr, &sc1))) return fail("CreateSwapChainForHwnd", hr);
    hr = sc1->QueryInterface(IID_IDXGISwapChain3, (void**)&g.swap); sc1->Release();
    if (FAILED(hr)) return fail("QueryInterface(IDXGISwapChain3)", hr);
    track(g.swap);
    if (FAILED(hr = g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void**)&g.fence))) return fail("CreateFence", hr);
    track(g.fence); g.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 4;
    if (FAILED(hr = g.dev->CreateDescriptorHeap(&hd, IID_ID3D12DescriptorHeap, (void**)&g.rtvHeap))) return fail("CreateDescriptorHeap(rtv)", hr);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1;
    if (FAILED(hr = g.dev->CreateDescriptorHeap(&hd, IID_ID3D12DescriptorHeap, (void**)&g.dsvHeap))) return fail("CreateDescriptorHeap(dsv)", hr);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kHeapSize; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;   // P2
    if (FAILED(hr = g.dev->CreateDescriptorHeap(&hd, IID_ID3D12DescriptorHeap, (void**)&g.srvHeap))) return fail("CreateDescriptorHeap(srv)", hr);
    track(g.rtvHeap); track(g.dsvHeap); track(g.srvHeap);
    g.rtvInc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.srvInc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (!createRootSignature() || !createPSOs()) return false;

    for (UINT i = 0; i < kFrames; ++i) {
        if (FAILED(hr = g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void**)&g.alloc[i]))) return fail("CreateCommandAllocator", hr);
        track(g.alloc[i]);
    }
    if (FAILED(hr = g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_ID3D12CommandAllocator, (void**)&g.bundleAlloc))) return fail("CreateCommandAllocator(bundle)", hr);
    track(g.bundleAlloc);
    if (FAILED(hr = g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0], nullptr, IID_ID3D12GraphicsCommandList, (void**)&g.cmd))) return fail("CreateCommandList", hr);
    track(g.cmd);   // left open: the init uploads below record into it

    // Per-frame upload buffer: [0,256) frame CBV, [256,...) world matrices (StructuredBuffer at slot 5+f).
    for (UINT f = 0; f < kFrames; ++f) {
        const D3D12_HEAP_PROPERTIES hp = heapProps(D3D12_HEAP_TYPE_UPLOAD); const D3D12_RESOURCE_DESC rd = bufDesc(kUploadBytes);
        if (FAILED(hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_ID3D12Resource, (void**)&g.upload[f]))) return fail("CreateCommittedResource(upload)", hr);
        track(g.upload[f]); const D3D12_RANGE none = { 0, 0 };
        if (FAILED(hr = g.upload[f]->Map(0, &none, (void**)&g.uploadPtr[f]))) return fail("Map(upload)", hr);
        D3D12_SHADER_RESOURCE_VIEW_DESC wd = {}; wd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; wd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        wd.Buffer.FirstElement = 4; wd.Buffer.NumElements = kWorldSlots; wd.Buffer.StructureByteStride = 64;   // element 4 = byte 256
        g.dev->CreateShaderResourceView(g.upload[f], &wd, cpuAt(kIdxWorld0 + f));
    }

    // Static geometry + textures (uploaded on g.cmd, executed once below).
    g.vb = createDefaultBuffer(g_verts.data(), g_verts.size() * sizeof(Vertex), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    g.ib = createDefaultBuffer(g_indices.data(), g_indices.size() * sizeof(UINT), D3D12_RESOURCE_STATE_INDEX_BUFFER);
    if (!g.vb || !g.ib) return fail("createDefaultBuffer(vb/ib)", E_FAIL);
    g.vbv = { g.vb->GetGPUVirtualAddress(), (UINT)(g_verts.size() * sizeof(Vertex)), sizeof(Vertex) };
    g.ibv = { g.ib->GetGPUVirtualAddress(), (UINT)(g_indices.size() * sizeof(UINT)), DXGI_FORMAT_R32_UINT };
    Inst insts[kInstCount]; buildInstances(insts);
    g.instBuf = createDefaultBuffer(insts, sizeof insts, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (!g.instBuf) return fail("createDefaultBuffer(inst)", E_FAIL);
    bufferSrv(g.instBuf, kIdxInst, kInstCount, sizeof(Inst), DXGI_FORMAT_UNKNOWN);
    if (!createSrvRow()) return false;
    // P3: the GPU-written indirect argument buffer (raw UAV, slot 641; plain args at 0, template args at 32).
    g.args = createDefaultBuffer(nullptr, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!g.args) return fail("createDefaultBuffer(args)", E_FAIL);
    g.argsState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 64; ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g.dev->CreateUnorderedAccessView(g.args, nullptr, &ud, cpuAt(kIdxArgsUAV));
    // Materials: red/green/blue flat (the D3D11 per-vertex colours) + the ground checker (D3D11 light/dark).
    uint8_t px[4][64];
    const uint8_t flat[3][4] = { { 230, 64, 51, 255 }, { 64, 217, 77, 255 }, { 77, 115, 255, 255 } };
    for (int t = 0; t < 3; ++t) for (int i = 0; i < 16; ++i) std::memcpy(px[t] + i * 4, flat[t], 4);
    const uint8_t light[4] = { 204, 204, 199, 255 }, dark[4] = { 56, 56, 71, 255 };
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) std::memcpy(px[3] + (r * 4 + c) * 4, ((c + r) & 1) ? light : dark, 4);
    const UINT texIdx[4] = { kIdxTexRed, kIdxTexGreen, kIdxTexBlue, kIdxTexChecker };
    for (int t = 0; t < 4; ++t) if (!createTexture4x4(t, px[t], texIdx[t])) return false;

    if (FAILED(hr = g.cmd->Close())) return fail("Close(init)", hr);
    ID3D12CommandList* lists[] = { g.cmd }; g.queue->ExecuteCommandLists(1, lists);
    waitIdle();
    for (ID3D12Resource* r : g_staging) r->Release();
    g_staging.clear();

    if (!createSized()) return false;
    if (g.useBundle && !recordBundle(boxes, boxCount)) return false;
    return true;
}

static void shutdownD3D() {
    if (g.queue && g.fence) waitIdle();
    destroySized();
    for (UINT f = 0; f < kFrames; ++f) if (g.upload[f]) g.upload[f]->Unmap(0, nullptr);
    for (size_t i = g.objs.size(); i-- > 0;) g.objs[i]->Release();
    g.objs.clear();
    if (g.fenceEvent) CloseHandle(g.fenceEvent);
}

static void setConsts(UINT texIdx, UINT worldSlot, UINT flags, UINT instBase) {
    const UINT c[4] = { texIdx, worldSlot, flags, instBase }; g.cmd->SetGraphicsRoot32BitConstants(0, 4, c, 0);
}
static void drawMesh(const Mesh& m) { g.cmd->DrawIndexedInstanced(m.indexCount, 1, m.indexStart, 0, 0); }

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    openLog();
    if (const char* e = std::getenv("CUBE_DXIL_DIR")) { if (*e) g_dxilDir = e; }
    if (const char* e = std::getenv("CUBE_FRAMES"))    g.maxFrames = std::strtoull(e, nullptr, 10);
    if (const char* e = std::getenv("CUBE_VSYNC"))     g.vsync = std::atoi(e) != 0;
    if (const char* e = std::getenv("CUBE_INSTANCED")) g.instanced = std::atoi(e) != 0;
    if (const char* e = std::getenv("CUBE_SRVFETCH"))  g.srvfetch = std::atoi(e) != 0;
    if (const char* e = std::getenv("CUBE_D3D12_NO_BUNDLE"))   g.useBundle = std::atoi(e) == 0;
    if (const char* e = std::getenv("CUBE_D3D12_NO_INDIRECT")) g.useIndirect = std::atoi(e) == 0;
    if (const char* e = std::getenv("CUBE_D3D12_NO_ALIAS"))    g.useAlias = std::atoi(e) == 0;
    if (const char* e = std::getenv("CUBE_D3D12_EI_TEMPLATE"))  g.eiTemplate = std::atoi(e) != 0;
    const bool freeze = [] { const char* e = std::getenv("CUBE_STATIC"); return e && std::atoi(e) != 0; }();
    logLine("cube_d3d12: shaders from %s%s", g_dxilDir ? "CUBE_DXIL_DIR=" : "D3DCompile at runtime, SM 5.1",
            g_dxilDir ? g_dxilDir : " (set CUBE_DXIL_DIR=<dir> for the SM 6.0 DXIL set from build-dxil.sh)");

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc; wc.lpfnWndProc = wndProc; wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"cube_d3d12_stereo";
    RegisterClassExW(&wc);
    RECT rc = { 0, 0, (LONG)g.width, (LONG)g.height };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"cube_d3d12 — stereo test", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, hInst, nullptr);
    if (!g.hwnd) { fail("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError())); return fatalExit(); }
    GetClientRect(g.hwnd, &rc); g.width = rc.right; g.height = rc.bottom; g.resizePending = false;

    // Scene — the D3D11 oracle's objects (colours now come from the material
    // textures) + the alias-pass marker (orange, top-left, outside every row).
    const float white[3] = { 1, 1, 1 }, orange[3] = { 1.0f, 0.6f, 0.1f };
    const Object objects[5] = {   // mesh, x, y, z, rate, world slot, material heap index
        { appendGround(),                      0.0f, 0.0f,  0.0f, 0.0f, kSlotGround, kIdxTexChecker },
        { appendBox(0.5f, 0.5f, 0.5f, white), -1.0f, 0.0f,  2.5f, 0.5f, kSlotRed,    kIdxTexRed },     // near
        { appendBox(0.8f, 0.8f, 0.8f, white),  1.5f, 0.0f,  6.0f, 0.3f, kSlotGreen,  kIdxTexGreen },   // mid
        { appendBox(0.4f, 3.0f, 0.4f, white),  0.0f, 1.0f, 15.0f, 0.2f, kSlotBlue,   kIdxTexBlue },    // far, tall
        { appendBox(0.2f, 0.2f, 0.2f, orange), -4.2f, 2.3f, 5.0f, 0.4f, kSlotMarker, 0 },              // P1 marker (untextured)
    };
    const Mesh instMesh = appendBox(0.15f, 0.15f, 0.15f, white);
    g_srvMesh = appendBox(0.25f, 0.25f, 0.25f, white);
    g_srvBase = g_indices[g_srvMesh.indexStart];
    for (UINT k = g_srvMesh.indexStart; k < g_indices.size(); ++k) g_indices[k] -= g_srvBase;   // indices -> 0..23

    if (!initD3D(&objects[1], 3)) { shutdownD3D(); return fatalExit(); }
    ShowWindow(g.hwnd, nCmdShow);

    LARGE_INTEGER freq, t0, now; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&t0);
    const float clearColor[4] = { 0.08f, 0.09f, 0.12f, 1.0f };
    uint64_t frames = 0; wchar_t title[128];

    while (g.running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (!g.running) break;
        const UINT f = (UINT)(frames % kFrames);
        if (g.fence->GetCompletedValue() < g.fenceVal[f]) {              // 2 frames in flight
            g.fence->SetEventOnCompletion(g.fenceVal[f], g.fenceEvent); WaitForSingleObject(g.fenceEvent, INFINITE);
        }
        if (g.resizePending) {
            g.resizePending = false; waitIdle(); destroySized();
            HRESULT hr = g.swap->ResizeBuffers(kFrames, g.width, g.height, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr) || !createSized()) { fail("ResizeBuffers", hr); break; }
        }
        const UINT backIdx = g.swap->GetCurrentBackBufferIndex();
        QueryPerformanceCounter(&now);
        const float t = freeze ? 0.0f : (float)((double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart);
        const Mat4 viewProj = matPerspectiveFovLH(60.0f * 3.14159265f / 180.0f, (float)g.width / (float)g.height, 0.1f, 100.0f);

        // Frame constants + world matrices into this frame's upload buffer.
        CBFrame cb = {}; cb.viewProj = matTranspose(viewProj); cb.worldBufIdx = kIdxWorld0 + f; cb.instBufIdx = kIdxInst;
        cb.fieldIndexCount = instMesh.indexCount; cb.fieldIndexStart = instMesh.indexStart; cb.fieldInstances = kInstCount;
        cb.zNear = 0.1f; cb.zFar = 100.0f;
        std::memcpy(g.uploadPtr[f], &cb, sizeof cb);
        Mat4* worlds = reinterpret_cast<Mat4*>(g.uploadPtr[f] + 256);
        for (const Object& o : objects) worlds[o.slot] = matTranspose(matMul(matRotY(t * o.rate), matTranslate(o.x, o.y, o.z)));
        worlds[kSlotIdentity] = matIdentity();

        g.alloc[f]->Reset(); g.cmd->Reset(g.alloc[f], nullptr);
        g.cmd->SetDescriptorHeaps(1, &g.srvHeap);
        g.cmd->SetGraphicsRootSignature(g.rs); g.cmd->SetComputeRootSignature(g.rs);
        const D3D12_GPU_VIRTUAL_ADDRESS cbva = g.upload[f]->GetGPUVirtualAddress();
        g.cmd->SetGraphicsRootConstantBufferView(1, cbva);      g.cmd->SetComputeRootConstantBufferView(1, cbva);
        g.cmd->SetGraphicsRootDescriptorTable(2, gpuAt(0));     g.cmd->SetComputeRootDescriptorTable(2, gpuAt(0));
        g.cmd->SetGraphicsRootDescriptorTable(3, gpuAt(kIdxFogUAV)); g.cmd->SetComputeRootDescriptorTable(3, gpuAt(kIdxFogUAV));

        // P3: compute writes this frame's indirect arguments.
        if (g.instanced && g.useIndirect) {
            transition(g.args, g.argsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            g.cmd->SetPipelineState(g.psoArgs); g.cmd->Dispatch(1, 1, 1);
            transition(g.args, g.argsState, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        }

        // P1: (alias | nothing) -> inter, then the geometry pass into the placed targets.
        if (g.useAlias) aliasingBarrier(g.aliasActive ? g.alias : nullptr, g.inter);
        transition(g.inter, g.interState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition(g.depth, g.depthState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        const D3D12_CPU_DESCRIPTOR_HANDLE interRtv = rtvAt(2), dsv = g.dsvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)g.width, (float)g.height, 0.0f, 1.0f };
        const D3D12_RECT scissor = { 0, 0, (LONG)g.width, (LONG)g.height };
        g.cmd->OMSetRenderTargets(1, &interRtv, FALSE, &dsv);
        g.cmd->ClearRenderTargetView(interRtv, clearColor, 0, nullptr);
        g.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        g.cmd->RSSetViewports(1, &vp); g.cmd->RSSetScissorRects(1, &scissor);
        g.cmd->SetPipelineState(g.psoScene);
        g.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.cmd->IASetVertexBuffers(0, 1, &g.vbv); g.cmd->IASetIndexBuffer(&g.ibv);
        setConsts(kIdxTexChecker, kSlotGround, 0, 0); drawMesh(objects[0].mesh);
        if (g.useBundle) {                                        // P5
            g.cmd->ExecuteBundle(g.bundle);
            g.cmd->SetGraphicsRootConstantBufferView(1, cbva); g.cmd->SetGraphicsRootDescriptorTable(2, gpuAt(0));
            g.cmd->SetGraphicsRootDescriptorTable(3, gpuAt(kIdxFogUAV));
        } else {
            for (int i = 1; i <= 3; ++i) { setConsts(objects[i].texIdx, objects[i].slot, 0, 0); drawMesh(objects[i].mesh); }
        }
        if (!g.useAlias) { setConsts(0, kSlotMarker, kFlagUntextured, 0); drawMesh(objects[4].mesh); }   // marker in-pass
        if (g.instanced) {                                        // P3
            g.cmd->SetPipelineState(g.psoInst); setConsts(0, kSlotIdentity, kFlagUntextured, 0);
            if (g.useIndirect) g.cmd->ExecuteIndirect(g.cmdSig, 1, g.args, g.eiTemplate ? 32 : 0, nullptr, 0);   // layouts: see cs_args
            else               g.cmd->DrawIndexedInstanced(instMesh.indexCount, kInstCount, instMesh.indexStart, 0, 0);
        }
        if (g.srvfetch) {                                         // SRV-fetch row: base vertex + start instance 3
            g.cmd->SetPipelineState(g.psoSrv); g.cmd->IASetVertexBuffers(0, 1, &g.vbvPos);
            setConsts(0, kSlotIdentity, kFlagUntextured, 0);
            g.cmd->DrawIndexedInstanced(g_srvMesh.indexCount, kSrvInstCount, g_srvMesh.indexStart, (INT)g_srvBase, kSrvStartInst);
            g.cmd->IASetVertexBuffers(0, 1, &g.vbv);
        }

        // P4: fog mask from the placed depth (compute, UAV-only target).
        transition(g.depth, g.depthState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(g.fog, g.fogState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.cmd->SetPipelineState(g.psoFog); g.cmd->Dispatch((g.width + 7) / 8, (g.height + 7) / 8, 1);

        // Full-screen pass: back buffer = inter (slot 777) x fog (slot 778).
        transition(g.inter, g.interState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(g.fog, g.fogState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(g.back[backIdx], g.backState[backIdx], D3D12_RESOURCE_STATE_RENDER_TARGET);
        const D3D12_CPU_DESCRIPTOR_HANDLE backRtv = rtvAt(backIdx);
        g.cmd->OMSetRenderTargets(1, &backRtv, FALSE, nullptr);
        g.cmd->SetPipelineState(g.psoFs); g.cmd->DrawInstanced(3, 1, 0, 0);

        // P1: inter -> alias at the SAME heap offset; marker pass into alias;
        // its top-left corner copied onto the back buffer (sky in the D3D11 image).
        if (g.useAlias) {
            aliasingBarrier(g.inter, g.alias); g.aliasActive = true;
            transition(g.alias, g.aliasState, D3D12_RESOURCE_STATE_RENDER_TARGET);
            transition(g.depth, g.depthState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            const D3D12_CPU_DESCRIPTOR_HANDLE aliasRtv = rtvAt(3);
            g.cmd->OMSetRenderTargets(1, &aliasRtv, FALSE, &dsv);
            g.cmd->ClearRenderTargetView(aliasRtv, clearColor, 0, nullptr);   // full clear = activation
            g.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            g.cmd->SetPipelineState(g.psoScene);
            setConsts(0, kSlotMarker, kFlagUntextured, 0); drawMesh(objects[4].mesh);
            transition(g.alias, g.aliasState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(g.back[backIdx], g.backState[backIdx], D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
            dst.pResource = g.back[backIdx]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = g.alias;         src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX box = { 0, 0, 0, kMarkerW < g.width ? kMarkerW : g.width, kMarkerH < g.height ? kMarkerH : g.height, 1 };
            g.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
        transition(g.back[backIdx], g.backState[backIdx], D3D12_RESOURCE_STATE_PRESENT);
        HRESULT hr = g.cmd->Close();
        if (FAILED(hr)) { fail("Close", hr); break; }
        ID3D12CommandList* lists[] = { g.cmd }; g.queue->ExecuteCommandLists(1, lists);
        if (FAILED(hr = g.swap->Present(g.vsync ? 1 : 0, 0))) { fail("Present", hr); break; }
        g.fenceVal[f] = g.fenceNext++; g.queue->Signal(g.fence, g.fenceVal[f]);

        if (++frames % 60 == 0) {
            swprintf(title, 128, L"cube_d3d12 — stereo test  [frame %llu]", (unsigned long long)frames);
            SetWindowTextW(g.hwnd, title);
        }
        if (g.maxFrames && frames >= g.maxFrames) break;
    }

    shutdownD3D();
    if (IsWindow(g.hwnd)) DestroyWindow(g.hwnd);
    logLine("cube_d3d12: exit after %llu frames", (unsigned long long)frames);
    if (g_failed) return fatalExit();          // a mid-loop fail() (ResizeBuffers / Close / Present)
    if (g_log) std::fclose(g_log);
    return 0;
}
