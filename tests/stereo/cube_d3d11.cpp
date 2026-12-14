// cube_d3d11.cpp — minimal forward-rendered D3D11 scene for exercising the
// stereo-mode DXVK fork. Single file, no third-party code, no DirectXMath.
//
// Win32 window (1280x720 client), D3D11 device + BLT-model swapchain, D24S8
// depth buffer, depth test LESS, back-face culling. Every draw binds a render
// target AND a depth-stencil view with depth test on, so the fork's "geometry
// pass" rule fires for the whole frame. Vertical edges at distinct depths make
// eye separation obvious: checkerboard ground (y=-1, z 0..30), near red cube
// z=2.5 (0.5 rad/s), mid green cube z=6 (0.3 rad/s), far tall blue box z=15
// (0.2 rad/s). Camera at origin looking +Z (left-handed), vFOV 60, near 0.1,
// far 100. Instancing oracle (CUBE_INSTANCED, default on): an 8x8 field of
// small cubes drawn with ONE DrawIndexedInstanced, per-instance offset/colour
// from a second vertex buffer (slot 1, PER_INSTANCE_DATA) plus an
// SV_InstanceID checker — catches a driver lowering multiview to instancing.
// SRV vertex-fetch oracle (CUBE_SRVFETCH, default on): a row of 6 boxes at
// z=11 drawn with a position-only IA stream; normals/colours come from
// StructuredBuffer SRVs indexed by SV_VertexID, per-instance offset/scale/
// colour from a structured + a typed Buffer SRV indexed by SV_InstanceID —
// the "manual vertex fetch" shape of a big engine's base pass.
//
// Env:  CUBE_FRAMES=N (exit after N frames; default infinite), CUBE_VSYNC=0|1,
//       CUBE_STATIC=1 (freeze all rotation at angle 0: front faces square-on,
//       exact widths, repeatable per-eye measurements), CUBE_INSTANCED=0|1
//       (default 1: draw the instanced cube field; 0 disables it),
//       CUBE_SRVFETCH=0|1 (default 1: draw the SRV-fetched row; needs FL 11_0).
// Keys: ESC / close exit; all COM objects released. No per-frame allocations.
// Build: build-mingw.sh. -DCUBE_DYNAMIC_D3DCOMPILER loads d3dcompiler_47 via
// LoadLibrary instead of the -ld3dcompiler import library.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

// ---------------------------------------------------------------------------
// Matrix helpers. Convention (same as DirectXMath / classic D3D):
//   * row-major storage m[row][col]; ROW-VECTOR math p' = p * M, so a chain
//     reads left-to-right in application order: world * view * proj
//   * translation in row 3 (m[3][0..2]); left-handed, +Z into the screen
// HLSL's default cbuffer packing is column_major, so each matrix is
// TRANSPOSED on upload and the shaders use mul(vector, matrix), which then
// evaluates exactly the row-vector product above.
// ---------------------------------------------------------------------------
struct Mat4 { float m[4][4]; };

static Mat4 matIdentity() {
    Mat4 r = {}; r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f; return r;
}
static Mat4 matMul(const Mat4& a, const Mat4& b) {        // (a then b): p*a*b
    Mat4 r = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
static Mat4 matTranspose(const Mat4& a) {
    Mat4 r;
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) r.m[i][j] = a.m[j][i];
    return r;
}
static Mat4 matTranslate(float x, float y, float z) {
    Mat4 r = matIdentity(); r.m[3][0] = x; r.m[3][1] = y; r.m[3][2] = z; return r;
}
static Mat4 matRotY(float a) {                           // LH rotation about +Y
    Mat4 r = matIdentity(); const float c = std::cos(a), s = std::sin(a);
    r.m[0][0] = c; r.m[0][2] = -s; r.m[2][0] = s; r.m[2][2] = c;
    return r;
}
// Standard LH perspective (D3DXMatrixPerspectiveFovLH): z=zn -> 0, z=zf -> 1.
static Mat4 matPerspectiveFovLH(float fovY, float aspect, float zn, float zf) {
    const float ys = 1.0f / std::tan(fovY * 0.5f);
    Mat4 r = {};
    r.m[0][0] = ys / aspect; r.m[1][1] = ys;
    r.m[2][2] = zf / (zf - zn); r.m[2][3] = 1.0f; r.m[3][2] = -zn * zf / (zf - zn);
    return r;
}

// ---------------------------------------------------------------------------
// Geometry: one vertex/index buffer shared by all meshes, built once at init.
// ---------------------------------------------------------------------------
struct Vertex { float pos[3]; float nrm[3]; float col[3]; };
struct Mesh   { UINT indexStart, indexCount; };

static std::vector<Vertex> g_verts;
static std::vector<UINT>   g_indices;

// Appends one quad: vertices c-u-v, c-u+v, c+u+v, c+u-v, triangles (0,1,2)
// (0,2,3). With normal n = -(u x v) the winding is CLOCKWISE seen from the
// side n points to — D3D's default front face — so back-face culling keeps
// exactly the outward faces.
static void appendQuad(const float c[3], const float u[3], const float v[3], const float col[3]) {
    const float n[3] = { -(u[1] * v[2] - u[2] * v[1]),
                         -(u[2] * v[0] - u[0] * v[2]),
                         -(u[0] * v[1] - u[1] * v[0]) };
    const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    const float su[4] = { -1, -1, 1, 1 }, sv[4] = { -1, 1, 1, -1 };
    const UINT base = (UINT)g_verts.size();
    for (int i = 0; i < 4; ++i) {
        Vertex vtx;
        for (int k = 0; k < 3; ++k) {
            vtx.pos[k] = c[k] + su[i] * u[k] + sv[i] * v[k];
            vtx.nrm[k] = n[k] / nl;
            vtx.col[k] = col[k];
        }
        g_verts.push_back(vtx);
    }
    const UINT idx[6] = { 0, 1, 2, 0, 2, 3 };
    for (UINT i : idx) g_indices.push_back(base + i);
}

// Axis-aligned box centred at the origin with half-extents (hx,hy,hz). Scale
// is baked into the vertices so the world matrix is rotation + translation
// only and the normal can be transformed by it directly.
static Mesh appendBox(float hx, float hy, float hz, const float col[3]) {
    Mesh mesh = { (UINT)g_indices.size(), 0 };
    // Per face: centre offset, u, v — chosen so n = -(u x v) points outward.
    const float faces[6][3][3] = {
        { {  0,  0, -hz }, {  hx, 0,  0 }, { 0, hy,  0 } },   // -Z (faces the camera)
        { {  0,  0,  hz }, { -hx, 0,  0 }, { 0, hy,  0 } },   // +Z
        { {  hx, 0,  0 }, {  0,  0,  hz }, { 0, hy,  0 } },   // +X
        { { -hx, 0,  0 }, {  0,  0, -hz }, { 0, hy,  0 } },   // -X
        { {  0,  hy, 0 }, {  hx, 0,  0 }, { 0,  0,  hz } },   // +Y
        { {  0, -hy, 0 }, {  hx, 0,  0 }, { 0,  0, -hz } },   // -Y
    };
    for (const auto& f : faces) appendQuad(f[0], f[1], f[2], col);
    mesh.indexCount = (UINT)g_indices.size() - mesh.indexStart;
    return mesh;
}

// Checkerboard ground: x in [-10,10], z in [0,30], 2x2-unit cells, y = -1.
static Mesh appendGround() {
    Mesh mesh = { (UINT)g_indices.size(), 0 };
    const float light[3] = { 0.80f, 0.80f, 0.78f }, dark[3] = { 0.22f, 0.22f, 0.28f };
    const float u[3] = { 1, 0, 0 }, v[3] = { 0, 0, 1 };       // n = -(X x Z) = +Y
    for (int iz = 0; iz < 15; ++iz)
        for (int ix = 0; ix < 10; ++ix) {
            const float c[3] = { -9.0f + 2.0f * ix, -1.0f, 1.0f + 2.0f * iz };
            appendQuad(c, u, v, ((ix + iz) & 1) ? light : dark);
        }
    mesh.indexCount = (UINT)g_indices.size() - mesh.indexStart;
    return mesh;
}

// Instancing oracle: slot-1 vertex (stride 28), one per instance, step rate 1.
struct Inst { float off[3]; float col[4]; };
static const UINT kInstCount = 64;

// 8x8 field of 0.15-half-extent cubes on the ground (y = -0.85), rows z = 8..22
// (step 2), 4 columns either side of the blue bar (x = -4.5..-1.5 and 1.5..4.5,
// step 1) so no instance sits in front of the three boxes' front faces. Hue =
// index/64 (spectrum sweep, front-left to back-right), fully saturated, never
// black; the half-brightness checker is computed in the shader from SV_InstanceID.
static void buildInstances(Inst out[kInstCount]) {
    for (UINT i = 0; i < kInstCount; ++i) {
        const UINT c = i & 7, r = i >> 3;
        out[i].off[0] = (c < 4) ? -4.5f + 1.0f * (float)c : 1.5f + 1.0f * (float)(c - 4);
        out[i].off[1] = -0.85f;
        out[i].off[2] = 8.0f + 2.0f * (float)r;
        const float h = 6.0f * (float)i / (float)kInstCount;   // [0, 6)
        const int   s = (int)h; const float f = h - (float)s;
        const float rgb[6][3] = { { 1, f, 0 }, { 1 - f, 1, 0 }, { 0, 1, f },
                                  { 0, 1 - f, 1 }, { f, 0, 1 }, { 1, 0, 1 - f } };
        for (int k = 0; k < 3; ++k) out[i].col[k] = rgb[s][k];
        out[i].col[3] = 1.0f;
    }
}

// ---------------------------------------------------------------------------
// Shaders (compiled at runtime with D3DCompile).
// ---------------------------------------------------------------------------
static const char kShaderSrc[] = R"hlsl(
cbuffer Frame : register(b0) {
    float4x4 world;      // uploaded transposed (see Mat4 comment in cube_d3d11.cpp)
    float4x4 viewProj;
    uint     instancedStereoFlag;   // engine-shaped gate in vs_srv; always 0 in this app
};
struct VSIn  { float3 pos : POSITION; float3 nrm : NORMAL; float3 col : COLOR; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; float3 col : COLOR; };
VSOut vs_main(VSIn i) {
    VSOut o;
    float4 wp = mul(float4(i.pos, 1.0), world);
    o.pos = mul(wp, viewProj);
    o.nrm = mul(float4(i.nrm, 0.0), world).xyz;   // w=0: rotation only
    o.col = i.col;
    return o;
}
// Instancing oracle: per-instance offset/colour come from vertex-buffer slot 1
// (D3D11_INPUT_PER_INSTANCE_DATA, step 1) AND a checker from SV_InstanceID, so
// both the instance-rate fetch and the system value are exercised. The 8-wide
// grid needs (iid + iid/8) & 1 for a true checker (iid & 1 alone = stripes).
struct VSInstIn { float3 pos : POSITION; float3 nrm : NORMAL; float3 col : COLOR;
                  float3 instOffset : INSTOFFSET; float4 instColor : INSTCOLOR;
                  uint iid : SV_InstanceID; };
VSOut vs_inst(VSInstIn i) {
    VSOut o;
    float4 wp = mul(float4(i.pos + i.instOffset, 1.0), world);
    o.pos = mul(wp, viewProj);
    o.nrm = mul(float4(i.nrm, 0.0), world).xyz;
    o.col = i.instColor.rgb * ((((i.iid + (i.iid >> 3)) & 1) != 0) ? 1.0 : 0.5);
    return o;
}
// SRV vertex-fetch oracle: the IA supplies ONLY position; every other attribute
// is fetched from a buffer SRV — per vertex by SV_VertexID (D3D: index value +
// BaseVertexLocation, so the buffers are laid out like the shared vertex
// buffer, WITHOUT BaseVertexLocation), per instance by SV_InstanceID (D3D: 0-based, StartInstanceLocation
// NOT included). t0/t1/t2 structured, t3 typed. Lit here (lambert, same light
// as ps_main) so the pass-through pixel shader is the shared one unchanged.
// The instancedStereoFlag gate mirrors the engine shader's control flow; inert at 0.
StructuredBuffer<float3> gNormals         : register(t0);   // per vertex
StructuredBuffer<float4> gColors          : register(t1);   // per vertex
StructuredBuffer<float4> gInstOffsetScale : register(t2);   // per instance: xyz offset, w scale
Buffer<float4>           gInstColor       : register(t3);   // per instance, R32G32B32A32_FLOAT
struct VSSrvIn { float3 pos : POSITION; uint vid : SV_VertexID; uint iid : SV_InstanceID; };
VSOut vs_srv(VSSrvIn i) {
    VSOut o;
    uint eye = instancedStereoFlag > 0 ? (i.iid & 1) : 0;
    if (instancedStereoFlag > 0 && eye == 1) { o.pos = float4(0, 0, 0, 0); o.nrm = 0; o.col = 0; return o; }
    float4 os = gInstOffsetScale[i.iid];
    float4 wp = mul(float4(i.pos * os.w + os.xyz, 1.0), world);
    o.pos = mul(wp, viewProj);
    float3 n = normalize(mul(float4(gNormals[i.vid], 0.0), world).xyz);
    float  d = saturate(dot(n, normalize(float3(-0.4, 0.8, -0.6)))) * 0.75 + 0.25;
    o.nrm = float3(-0.4, 0.8, -0.6); // = the light dir, so ps_main's lambert is exactly 1.0
    o.col = gColors[i.vid].rgb * gInstColor[i.iid].rgb * d;
    return o;
}
float4 ps_main(VSOut i) : SV_Target {
    float3 n = normalize(i.nrm);
    float3 l = normalize(float3(-0.4, 0.8, -0.6));   // fixed world-space light
    float  d = saturate(dot(n, l)) * 0.75 + 0.25;    // lambert + ambient
    return float4(i.col * d, 1.0);
}
)hlsl";

typedef HRESULT (WINAPI *PFN_D3DCompile_t)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                           ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                           ID3DBlob**, ID3DBlob**);

static PFN_D3DCompile_t resolveD3DCompile() {
#ifdef CUBE_DYNAMIC_D3DCOMPILER
    // Fallback path: no import-table dependency on d3dcompiler_47.dll.
    static const wchar_t* const names[] = { L"d3dcompiler_47.dll", L"d3dcompiler_43.dll" };
    for (const wchar_t* n : names)
        if (HMODULE h = LoadLibraryW(n))
            if (void* p = reinterpret_cast<void*>(GetProcAddress(h, "D3DCompile")))
                return reinterpret_cast<PFN_D3DCompile_t>(p);
    return nullptr;
#else
    return &D3DCompile;   // static import via -ld3dcompiler (-> d3dcompiler_47.dll)
#endif
}

static ID3DBlob* compileShader(PFN_D3DCompile_t compile, const char* entry, const char* target) {
    ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "cube.hlsl", nullptr, nullptr,
                       entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        std::fprintf(stderr, "D3DCompile(%s) failed: %s\n", entry,
                     err ? (const char*)err->GetBufferPointer() : "(no log)");
    if (err) err->Release();
    return code;
}

// ---------------------------------------------------------------------------
// Application state.
// ---------------------------------------------------------------------------
struct CBFrame { Mat4 world; Mat4 viewProj; uint32_t instancedStereoFlag; float pad[3]; };   // 144 bytes
struct Object  { Mesh mesh; float x, y, z; float rate; };

static struct App {
    HWND                     hwnd = nullptr;
    UINT                     width = 1280, height = 720;
    bool                     running = true, resizePending = false, vsync = true;
    bool                     instanced = true, srvfetch = true;
    uint64_t                 maxFrames = 0;
    ID3D11Device*            dev = nullptr;
    ID3D11DeviceContext*     ctx = nullptr;
    IDXGISwapChain*          swap = nullptr;
    ID3D11RenderTargetView*  rtv = nullptr;
    ID3D11Texture2D*         depthTex = nullptr;
    ID3D11DepthStencilView*  dsv = nullptr;
    ID3D11VertexShader*      vs = nullptr, *vsInst = nullptr, *vsSrv = nullptr;
    ID3D11PixelShader*       ps = nullptr;
    ID3D11InputLayout*       layout = nullptr, *layoutInst = nullptr, *layoutSrv = nullptr;
    ID3D11Buffer             *vb = nullptr, *ib = nullptr, *cb = nullptr, *vbInst = nullptr;
    ID3D11Buffer*            vbPos = nullptr;             // SRV oracle: position-only stream
    ID3D11Buffer*            srvBuf[4] = {};              // t0 nrm, t1 col, t2 inst off/scale, t3 inst colour
    ID3D11ShaderResourceView* srv[4] = {};
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11RasterizerState*   rs = nullptr;
} g;

template <typename T> static void safeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static bool fail(const char* what, HRESULT hr) {   // always returns false
    char buf[256];
    std::snprintf(buf, sizeof buf, "%s failed (hr=0x%08lx)", what, (unsigned long)hr);
    std::fprintf(stderr, "%s\n", buf);
    if (!g.maxFrames)   // interactive run: also show a box; headless runs just exit
        MessageBoxA(g.hwnd, buf, "cube_d3d11", MB_OK | MB_ICONERROR);
    return false;
}

static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) DestroyWindow(h);
        return 0;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED && LOWORD(lp) && HIWORD(lp)) {
            g.width = LOWORD(lp); g.height = HIWORD(lp); g.resizePending = true;
        }
        return 0;
    case WM_DESTROY:
        g.running = false; PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// (Re)creates the back-buffer RTV and the D24S8 depth buffer at the current size.
static bool createTargets() {
    safeRelease(g.rtv); safeRelease(g.dsv); safeRelease(g.depthTex);
    ID3D11Texture2D* back = nullptr;
    HRESULT hr = g.swap->GetBuffer(0, IID_ID3D11Texture2D, reinterpret_cast<void**>(&back));
    if (FAILED(hr)) return fail("IDXGISwapChain::GetBuffer", hr);
    hr = g.dev->CreateRenderTargetView(back, nullptr, &g.rtv);
    back->Release();
    if (FAILED(hr)) return fail("CreateRenderTargetView", hr);

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = g.width; td.Height = g.height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(hr = g.dev->CreateTexture2D(&td, nullptr, &g.depthTex))) return fail("CreateTexture2D(depth)", hr);
    if (FAILED(hr = g.dev->CreateDepthStencilView(g.depthTex, nullptr, &g.dsv))) return fail("CreateDepthStencilView", hr);
    return true;
}

// SRV vertex-fetch oracle: 6 boxes at z = 11 (between the instanced field's
// rows), x = -3.75..3.75 step 1.5, y = -0.75, scale 0.8..1.3, 6 saturated hues,
// drawn with BaseVertexLocation = g_srvBase (indices 0..23 relative) and
// StartInstanceLocation = 3; per-instance SRVs carry black sentinels at 6..8.
static const UINT kSrvInstCount = 6, kSrvStartInst = 3, kSrvInstElems = kSrvInstCount + kSrvStartInst;
static Mesh       g_srvMesh;                             // 0.25-half-extent box, 24 verts
static UINT       g_srvBase = 0;                         // its first vertex in the shared VB

// One immutable buffer + SRV (structured: MISC flag + stride, view format UNKNOWN; typed: fmt).
static bool createSrvBuffer(int slot, const void* data, UINT elems, UINT stride,
                            bool structured, DXGI_FORMAT fmt) {
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE; bd.ByteWidth = elems * stride;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (structured) { bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = stride; }
    D3D11_SUBRESOURCE_DATA init = {}; init.pSysMem = data;
    HRESULT hr = g.dev->CreateBuffer(&bd, &init, &g.srvBuf[slot]);
    if (FAILED(hr)) return fail("CreateBuffer(srv)", hr);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = structured ? DXGI_FORMAT_UNKNOWN : fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0; sd.Buffer.NumElements = elems;
    if (FAILED(hr = g.dev->CreateShaderResourceView(g.srvBuf[slot], &sd, &g.srv[slot])))
        return fail("CreateShaderResourceView(buffer)", hr);
    return true;
}

// Shader (vs_5_0: StructuredBuffer in a VS needs FL 11_0), POSITION-only layout,
// position-only copy of the shared vertex buffer (so the shared index buffer and
// SV_VertexID = index value line up), and the four SRVs with deterministic data.
static bool createSrvOracle(PFN_D3DCompile_t compile) {
    if (g.dev->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
        std::fprintf(stderr, "cube_d3d11: feature level < 11_0, SRV vertex-fetch oracle disabled\n");
        g.srvfetch = false; return true;
    }
    ID3DBlob* blob = compileShader(compile, "vs_srv", "vs_5_0");
    if (!blob) return fail("shader compile (vs_srv)", E_FAIL);
    HRESULT hr = g.dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g.vsSrv);
    const D3D11_INPUT_ELEMENT_DESC ied = { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
    if (SUCCEEDED(hr))
        hr = g.dev->CreateInputLayout(&ied, 1, blob->GetBufferPointer(), blob->GetBufferSize(), &g.layoutSrv);
    blob->Release();
    if (FAILED(hr)) return fail("CreateVertexShader/InputLayout(srv)", hr);

    // Per-vertex streams: position (IA, indexed by index + BaseVertexLocation
    // by the input assembler), normal (t0) and colour (t1) indexed by
    // SV_VertexID, which in D3D11 is the INDEX VALUE WITHOUT BaseVertexLocation
    // (DXVK: gl_VertexIndex - gl_BaseVertex). The oracle mesh's indices are
    // rebased to 0..23, so its normals/colours live in slots 0..23 (-Z red,
    // +Z green, +X blue, -X yellow, +Y cyan, -Y magenta); every other slot is
    // a black sentinel with a zero normal — an implementation that folded the
    // base vertex into SV_VertexID would land at base..base+23 and draw black.
    const UINT n = (UINT)g_verts.size(), base = g_srvBase;
    std::vector<float> pos(n * 3), nrm(n * 3, 0.0f), col(n * 4, 0.0f);
    const float faceCol[6][3] = { { 1, 0.2f, 0.2f }, { 0.2f, 1, 0.2f }, { 0.3f, 0.4f, 1 },
                                  { 1, 1, 0.2f }, { 0.2f, 1, 1 }, { 1, 0.2f, 1 } };
    for (UINT i = 0; i < n; ++i) {
        for (int k = 0; k < 3; ++k) pos[i * 3 + k] = g_verts[i].pos[k];
        col[i * 4 + 3] = 1.0f;
        if (i < 24)
            for (int k = 0; k < 3; ++k) { nrm[i * 3 + k] = g_verts[base + i].nrm[k]; col[i * 4 + k] = faceCol[i / 4][k]; }
    }
    // Per-instance: offset.xyz + scale (t2, structured), colour (t3, typed float4).
    // Elements 0..5 are the real instances; 6..8 continue the row to the right
    // in BLACK — what a SV_InstanceID that includes StartInstanceLocation (3..8) reads.
    float instOS[kSrvInstElems][4], instCol[kSrvInstElems][4];
    const float hues[kSrvInstCount][3] = { { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 0, 0, 1 }, { 1, 0, 1 } };
    for (UINT i = 0; i < kSrvInstElems; ++i) {
        instOS[i][0] = -3.75f + 1.5f * (float)i; instOS[i][1] = -0.75f; instOS[i][2] = 11.0f;
        instOS[i][3] = (i < kSrvInstCount) ? 0.8f + 0.1f * (float)i : 1.0f;   // 0.8 .. 1.3
        for (int k = 0; k < 3; ++k) instCol[i][k] = (i < kSrvInstCount) ? hues[i][k] : 0.0f;
        instCol[i][3] = 1.0f;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE; bd.ByteWidth = n * 12; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init = {}; init.pSysMem = pos.data();
    if (FAILED(hr = g.dev->CreateBuffer(&bd, &init, &g.vbPos))) return fail("CreateBuffer(vbPos)", hr);
    return createSrvBuffer(0, nrm.data(), n, 12, true, DXGI_FORMAT_UNKNOWN)
        && createSrvBuffer(1, col.data(), n, 16, true, DXGI_FORMAT_UNKNOWN)
        && createSrvBuffer(2, instOS, kSrvInstElems, 16, true, DXGI_FORMAT_UNKNOWN)
        && createSrvBuffer(3, instCol, kSrvInstElems, 16, false, DXGI_FORMAT_R32G32B32A32_FLOAT);
}

static bool initD3D() {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;                                   // plain BLT model
    sd.BufferDesc.Width = g.width; sd.BufferDesc.Height = g.height;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60; sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g.hwnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;             // widest Wine/DXVK support

    const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                       D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_10_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               want, 3, D3D11_SDK_VERSION, &sd, &g.swap,
                                               &g.dev, &got, &g.ctx);
    if (FAILED(hr)) return fail("D3D11CreateDeviceAndSwapChain", hr);
    std::fprintf(stderr, "cube_d3d11: feature level 0x%x\n", (unsigned)got);
    if (!createTargets()) return false;

    // Shaders + input layout.
    PFN_D3DCompile_t compile = resolveD3DCompile();
    if (!compile) return fail("resolve D3DCompile (d3dcompiler_47.dll missing?)", E_FAIL);
    ID3DBlob* vsb = compileShader(compile, "vs_main", "vs_4_0");
    ID3DBlob* psb = compileShader(compile, "ps_main", "ps_4_0");
    if (!vsb || !psb) { safeRelease(vsb); safeRelease(psb); return fail("shader compile", E_FAIL); }
    hr = g.dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs);
    if (SUCCEEDED(hr))
        hr = g.dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.ps);
    const D3D11_INPUT_ELEMENT_DESC ied[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    if (SUCCEEDED(hr))
        hr = g.dev->CreateInputLayout(ied, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &g.layout);
    vsb->Release(); psb->Release();
    if (FAILED(hr)) return fail("Create*Shader/InputLayout", hr);

    // Instancing oracle: second VS + input layout with slot 1 at instance rate.
    if (g.instanced) {
        ID3DBlob* vib = compileShader(compile, "vs_inst", "vs_4_0");
        if (!vib) return fail("shader compile (vs_inst)", E_FAIL);
        hr = g.dev->CreateVertexShader(vib->GetBufferPointer(), vib->GetBufferSize(), nullptr, &g.vsInst);
        const D3D11_INPUT_ELEMENT_DESC iedInst[] = {
            { "POSITION",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D11_INPUT_PER_VERTEX_DATA,   0 },
            { "NORMAL",     0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA,   0 },
            { "COLOR",      0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 24, D3D11_INPUT_PER_VERTEX_DATA,   0 },
            { "INSTOFFSET", 0, DXGI_FORMAT_R32G32B32_FLOAT,    1, 0,  D3D11_INPUT_PER_INSTANCE_DATA, 1 },
            { "INSTCOLOR",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
        };
        if (SUCCEEDED(hr))
            hr = g.dev->CreateInputLayout(iedInst, 5, vib->GetBufferPointer(), vib->GetBufferSize(), &g.layoutInst);
        vib->Release();
        if (FAILED(hr)) return fail("CreateVertexShader/InputLayout(inst)", hr);
    }

    // Geometry buffers (immutable) + constant buffer (dynamic, Map/WRITE_DISCARD).
    D3D11_BUFFER_DESC bd = {};
    D3D11_SUBRESOURCE_DATA init = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.ByteWidth = (UINT)(g_verts.size() * sizeof(Vertex));
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    init.pSysMem = g_verts.data();
    hr = g.dev->CreateBuffer(&bd, &init, &g.vb);
    if (FAILED(hr)) return fail("CreateBuffer(vb)", hr);
    bd.ByteWidth = (UINT)(g_indices.size() * sizeof(UINT));
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    init.pSysMem = g_indices.data();
    hr = g.dev->CreateBuffer(&bd, &init, &g.ib);
    if (FAILED(hr)) return fail("CreateBuffer(ib)", hr);
    if (g.instanced) {                                     // slot-1 instance buffer
        Inst insts[kInstCount];
        buildInstances(insts);
        bd.ByteWidth = sizeof insts; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        init.pSysMem = insts;
        if (FAILED(hr = g.dev->CreateBuffer(&bd, &init, &g.vbInst))) return fail("CreateBuffer(vbInst)", hr);
    }
    if (g.srvfetch && !createSrvOracle(compile)) return false;
    bd = {};
    bd.Usage = D3D11_USAGE_DYNAMIC; bd.ByteWidth = sizeof(CBFrame);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(hr = g.dev->CreateBuffer(&bd, nullptr, &g.cb))) return fail("CreateBuffer(cb)", hr);

    // Depth test LESS, depth writes on; back-face culling, CW front faces.
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = TRUE; dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS;
    if (FAILED(hr = g.dev->CreateDepthStencilState(&dsd, &g.dss))) return fail("CreateDepthStencilState", hr);
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_BACK;
    rd.FrontCounterClockwise = FALSE; rd.DepthClipEnable = TRUE;
    if (FAILED(hr = g.dev->CreateRasterizerState(&rd, &g.rs))) return fail("CreateRasterizerState", hr);
    return true;
}

static void shutdownD3D() {
    if (g.ctx) g.ctx->ClearState();
    safeRelease(g.rs); safeRelease(g.dss); safeRelease(g.cb); safeRelease(g.ib);
    safeRelease(g.vbInst); safeRelease(g.layoutInst); safeRelease(g.vsInst);
    for (int i = 0; i < 4; ++i) { safeRelease(g.srv[i]); safeRelease(g.srvBuf[i]); }
    safeRelease(g.vbPos); safeRelease(g.layoutSrv); safeRelease(g.vsSrv);
    safeRelease(g.vb); safeRelease(g.layout); safeRelease(g.ps); safeRelease(g.vs);
    safeRelease(g.dsv); safeRelease(g.depthTex); safeRelease(g.rtv);
    safeRelease(g.swap); safeRelease(g.ctx); safeRelease(g.dev);
}

static void uploadCB(const Mat4& world, const Mat4& viewProj) {
    CBFrame cbf = {};                                      // instancedStereoFlag stays 0
    cbf.world = matTranspose(world); cbf.viewProj = matTranspose(viewProj);
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(g.ctx->Map(g.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        std::memcpy(map.pData, &cbf, sizeof cbf);
        g.ctx->Unmap(g.cb, 0);
    }
}

static void drawObject(const Object& o, float t, const Mat4& viewProj) {
    uploadCB(matMul(matRotY(t * o.rate), matTranslate(o.x, o.y, o.z)), viewProj);
    g.ctx->DrawIndexed(o.mesh.indexCount, o.mesh.indexStart, 0);
}

// Instancing oracle: world = identity (the offset is per instance), slot 1 =
// instance buffer, 64 instances in ONE DrawIndexedInstanced. Rebinding the
// slot-0 layout/VS for the next frame happens in the frame loop; slot 1 stays
// bound but is ignored by the non-instanced layout.
static void drawInstanced(const Mesh& mesh, const Mat4& viewProj) {
    const UINT stride = sizeof(Inst), offset = 0;
    uploadCB(matIdentity(), viewProj);
    g.ctx->IASetInputLayout(g.layoutInst);
    g.ctx->IASetVertexBuffers(1, 1, &g.vbInst, &stride, &offset);
    g.ctx->VSSetShader(g.vsInst, nullptr, 0);
    g.ctx->DrawIndexedInstanced(mesh.indexCount, kInstCount, mesh.indexStart, 0, 0);
}

// SRV vertex-fetch oracle: position-only slot 0, four VS SRVs, 6 instances in
// ONE DrawIndexedInstanced with base vertex + start instance 3; SRVs unbound after.
static void drawSrvFetch(const Mat4& viewProj) {
    const UINT stride = 12, offset = 0;
    ID3D11ShaderResourceView* nulls[4] = {};
    uploadCB(matIdentity(), viewProj);
    g.ctx->IASetInputLayout(g.layoutSrv);
    g.ctx->IASetVertexBuffers(0, 1, &g.vbPos, &stride, &offset);
    g.ctx->VSSetShader(g.vsSrv, nullptr, 0);
    g.ctx->VSSetShaderResources(0, 4, g.srv);
    g.ctx->DrawIndexedInstanced(g_srvMesh.indexCount, kSrvInstCount, g_srvMesh.indexStart,
                                (INT)g_srvBase, kSrvStartInst);
    g.ctx->VSSetShaderResources(0, 4, nulls);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    if (const char* e = std::getenv("CUBE_FRAMES")) g.maxFrames = std::strtoull(e, nullptr, 10);
    if (const char* e = std::getenv("CUBE_VSYNC"))  g.vsync = std::atoi(e) != 0;
    if (const char* e = std::getenv("CUBE_INSTANCED")) g.instanced = std::atoi(e) != 0;
    if (const char* e = std::getenv("CUBE_SRVFETCH")) g.srvfetch = std::atoi(e) != 0;
    const bool freeze = [] { const char* e = std::getenv("CUBE_STATIC"); return e && std::atoi(e) != 0; }();

    // Window: WS_OVERLAPPEDWINDOW sized so the CLIENT area is 1280x720.
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc; wc.lpfnWndProc = wndProc; wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"cube_d3d11_stereo";
    RegisterClassExW(&wc);
    RECT rc = { 0, 0, (LONG)g.width, (LONG)g.height };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"cube_d3d11 — stereo test",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top,
                             nullptr, nullptr, hInst, nullptr);
    if (!g.hwnd) return fail("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError())), 1;
    GetClientRect(g.hwnd, &rc);
    g.width = rc.right; g.height = rc.bottom; g.resizePending = false;

    // Scene. Lateral offsets keep the three objects from occluding each other.
    const float red[3] = { 0.9f, 0.25f, 0.2f }, green[3] = { 0.25f, 0.85f, 0.3f }, blue[3] = { 0.3f, 0.45f, 1.0f };
    const Object objects[4] = {   // mesh, x, y, z, rotation rate (rad/s)
        { appendGround(),                     0.0f, 0.0f,  0.0f, 0.0f },
        { appendBox(0.5f, 0.5f, 0.5f, red),  -1.0f, 0.0f,  2.5f, 0.5f },   // near
        { appendBox(0.8f, 0.8f, 0.8f, green), 1.5f, 0.0f,  6.0f, 0.3f },   // mid
        { appendBox(0.4f, 3.0f, 0.4f, blue),  0.0f, 1.0f, 15.0f, 0.2f },   // far, tall
    };
    const float white[3] = { 1.0f, 1.0f, 1.0f };           // per-vertex colour unused by vs_inst
    const Mesh instMesh = appendBox(0.15f, 0.15f, 0.15f, white);
    g_srvMesh = appendBox(0.25f, 0.25f, 0.25f, white);    // colours come from the SRVs; appended
    g_srvBase = g_indices[g_srvMesh.indexStart];           // LAST so its base vertex is nonzero;
    for (UINT k = g_srvMesh.indexStart; k < g_indices.size(); ++k) g_indices[k] -= g_srvBase;   // indices -> 0..23

    if (!initD3D()) { shutdownD3D(); return 1; }
    ShowWindow(g.hwnd, nCmdShow);

    LARGE_INTEGER freq, t0, now;
    QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&t0);
    const float clearColor[4] = { 0.08f, 0.09f, 0.12f, 1.0f };
    const UINT stride = sizeof(Vertex), offset = 0;
    uint64_t frames = 0;
    wchar_t title[128];

    while (g.running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        if (!g.running) break;

        if (g.resizePending) {
            g.resizePending = false;
            g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
            safeRelease(g.rtv); safeRelease(g.dsv); safeRelease(g.depthTex);
            HRESULT hr = g.swap->ResizeBuffers(0, g.width, g.height, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr) || !createTargets()) { fail("ResizeBuffers", hr); break; }
        }

        QueryPerformanceCounter(&now);
        const float t = freeze ? 0.0f
            : (float)((double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart);
        // View = identity (camera at origin, looking down +Z). Vertical FOV 60 deg.
        const Mat4 viewProj = matPerspectiveFovLH(60.0f * 3.14159265f / 180.0f,
                                                  (float)g.width / (float)g.height, 0.1f, 100.0f);

        // Geometry pass: RTV + DSV bound, depth test on, for every draw.
        D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g.width, (float)g.height, 0.0f, 1.0f };
        g.ctx->OMSetRenderTargets(1, &g.rtv, g.dsv);
        g.ctx->ClearRenderTargetView(g.rtv, clearColor);
        g.ctx->ClearDepthStencilView(g.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        g.ctx->RSSetViewports(1, &vp);
        g.ctx->RSSetState(g.rs);
        g.ctx->OMSetDepthStencilState(g.dss, 0);
        g.ctx->IASetInputLayout(g.layout);
        g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.ctx->IASetVertexBuffers(0, 1, &g.vb, &stride, &offset);
        g.ctx->IASetIndexBuffer(g.ib, DXGI_FORMAT_R32_UINT, 0);
        g.ctx->VSSetShader(g.vs, nullptr, 0);
        g.ctx->PSSetShader(g.ps, nullptr, 0);
        g.ctx->VSSetConstantBuffers(0, 1, &g.cb);
        for (const Object& o : objects) drawObject(o, t, viewProj);
        if (g.instanced) drawInstanced(instMesh, viewProj);
        if (g.srvfetch) drawSrvFetch(viewProj);

        HRESULT hr = g.swap->Present(g.vsync ? 1 : 0, 0);
        if (FAILED(hr)) { fail("Present", hr); break; }

        if (++frames % 60 == 0) {
            swprintf(title, 128, L"cube_d3d11 — stereo test  [frame %llu]",
                     (unsigned long long)frames);
            SetWindowTextW(g.hwnd, title);
        }
        if (g.maxFrames && frames >= g.maxFrames) break;
    }

    shutdownD3D();
    if (IsWindow(g.hwnd)) DestroyWindow(g.hwnd);
    std::fprintf(stderr, "cube_d3d11: exit after %llu frames\n", (unsigned long long)frames);
    return 0;
}
