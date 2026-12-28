#include "d3d11_stereo_viewcb.h"

#include <array>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include "../util/log/log.h"
#include "../util/util_string.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace dxvk {

  std::atomic<uint32_t> g_stereoDebugFlags = { 0u };

  namespace {

    using Mat = std::array<double, 16>;  // row-major, m[r * 4 + c]

    // InChecked: clip-in, patched only when it is the inverse of the profile's
    // projection (engines leave unused inverse slots at identity or zero)
    enum class Kind : uint32_t { Out, In, InChecked, ScreenIn, ClipToClip };

    struct Field {
      uint32_t offset;
      Kind     kind;
      bool     prev;      // uses the previous-frame shear
      uint32_t partner;   // ScreenIn: clip-out partner offset
    };

    enum class Match : uint32_t {
      Inverse,        // P * N = I, N at signatureOffset
      Product,        // V * P = VP, V at signatureOffset, VP at productOffset (rotation rows only:
                      // the view slot may hold the rotation without the translation)
      CameraOrigin,   // the float3 at signatureOffset is the last recorded camera's origin
      Rigid,          // P perspective and the matrix at signatureOffset a rigid transform
      ViewProjection, // no projection slot: P = V^-1 * VP is perspective, V at signatureOffset
                      // rigid, VP at productOffset, and the slot at projection left zero
      Scan,           // any size, no fixed layout: the camera's matrices are found by value
      ScreenAffine,   // any size: screen-to-X matrices of a recorded view, found by value
      Structure,      // any size, any engine: camera matrices recognised by their structure
    };

    constexpr uint32_t None = UINT32_MAX;

    struct Profile {
      const char*     name;
      uint32_t        bufferSize;
      Match           match;
      uint32_t        projection;       // current projection P (None: origin-only profile)
      uint32_t        signatureOffset;
      uint32_t        productOffset;
      uint32_t        prevProjection;   // None: same as P
      const Field*    fields;
      uint32_t        fieldCount;
      // Camera origins, moved by b along the camera's right axis (row 0 of the
      // axis matrix, which maps camera space to world space). None: right axis
      // from the camera cache.
      uint32_t        axis;
      const uint32_t* origins;
      uint32_t        originCount;
      uint32_t        prevAxis;
      const uint32_t* prevOrigins;
      uint32_t        prevOriginCount;
      // The patch shears clip space, so the generic vertex shift must stay off
      // for a stage that reads the patched copy
      bool            shear;
      // Matching this profile records the camera for CameraOrigin profiles:
      // the origin from the inverse of the view-projection at productOffset,
      // the right axis from column 0 of the view rotation at signatureOffset
      bool            recordCamera;
      // Matching this profile records the view for ScreenAffine: the offset of
      // its screen-to-translated-world matrix (input (x*w, y*w, w, 1)), 0 = none
      uint32_t        screenToWorld;
      // Extra signature for profiles that share a size and a projection check
      // (Unreal 4.25 and 5.x): the float3 at this offset must equal the
      // translation row of the camera-to-world matrix at `axis`. None: no check.
      uint32_t        originCheck = None;
      // and the float3 at this offset must equal row 2 (the forward axis) of
      // that matrix: in both engines the translated-world camera origin is
      // usually zero, so the origin alone does not tell 4.25 from 5.x
      uint32_t        forwardCheck = None;
    };

    // Unreal Engine 4.25 FViewUniformShaderParameters, verified on a shipped
    // title: offsets of every field that maps to or from clip space.
    const Field g_ue425Fields[] = {
      {    0u, Kind::Out,        false, 0u },   // TranslatedWorldToClip
      {   64u, Kind::Out,        false, 0u },   // WorldToClip
      {  128u, Kind::In,         false, 0u },   // ClipToWorld
      {  448u, Kind::Out,        false, 0u },   // ViewToClip
      {  512u, Kind::Out,        false, 0u },   // ViewToClipNoAA
      {  576u, Kind::In,         false, 0u },   // ClipToView
      {  640u, Kind::In,         false, 0u },   // ClipToTranslatedWorld
      {  704u, Kind::ScreenIn,   false, 0u },   // SVPositionToTranslatedWorld (partner TranslatedWorldToClip)
      {  768u, Kind::ScreenIn,   false, 64u },  // ScreenToWorld (partner WorldToClip)
      {  832u, Kind::ScreenIn,   false, 0u },   // ScreenToTranslatedWorld (partner TranslatedWorldToClip)
      { 1136u, Kind::Out,        true,  0u },   // PrevProjection
      { 1200u, Kind::Out,        true,  0u },   // PrevViewProj
      { 1264u, Kind::Out,        true,  0u },   // PrevViewRotationProj
      { 1328u, Kind::Out,        true,  0u },   // PrevViewToClip
      { 1392u, Kind::In,         true,  0u },   // PrevClipToView
      { 1456u, Kind::Out,        true,  0u },   // PrevTranslatedWorldToClip
      { 1824u, Kind::In,         true,  0u },   // PrevInvViewProj
      { 1888u, Kind::ScreenIn,   true,  1456u },// PrevScreenToTranslatedWorld (partner PrevTranslatedWorldToClip)
      { 2016u, Kind::ClipToClip, false, 0u },   // ClipToPrevClip
    };

    const uint32_t g_ue425Origins[] = {
      1072u,  // WorldCameraOrigin
      1088u,  // TranslatedWorldCameraOrigin
      1104u,  // WorldViewOrigin
    };

    const uint32_t g_ue425PrevOrigins[] = {
      1776u,  // PrevWorldCameraOrigin
      1792u,  // PrevWorldViewOrigin
    };

    // Unreal Engine 5.7 FViewUniformShaderParameters (SceneView.h,
    // VIEW_UNIFORM_BUFFER_MEMBER_TABLE; cbuffer packing, float3s 16-aligned),
    // checked against a dump of a 5.7.4 Shipping build. Same size as 4.25 and
    // the same offsets up to ScreenToTranslatedWorld (832); world-space members
    // became tile-relative (RelativeWorld*) and the camera origins and the
    // previous-frame block moved. The 4.25 origins (1072-1104) land inside
    // FirstPersonTransform / PrevFirstPersonTransform here.
    const Field g_ue57Fields[] = {
      {    0u, Kind::Out,        false, 0u },     // TranslatedWorldToClip
      {   64u, Kind::Out,        false, 0u },     // RelativeWorldToClip
      {  128u, Kind::In,         false, 0u },     // ClipToRelativeWorld
      {  448u, Kind::Out,        false, 0u },     // ViewToClip
      {  512u, Kind::Out,        false, 0u },     // ViewToClipNoAA
      {  576u, Kind::In,         false, 0u },     // ClipToView
      {  640u, Kind::In,         false, 0u },     // ClipToTranslatedWorld
      {  704u, Kind::ScreenIn,   false, 0u },     // SVPositionToTranslatedWorld (partner TranslatedWorldToClip)
      {  768u, Kind::ScreenIn,   false, 64u },    // ScreenToRelativeWorld (partner RelativeWorldToClip)
      {  832u, Kind::ScreenIn,   false, 0u },     // ScreenToTranslatedWorld (partner TranslatedWorldToClip)
      { 1376u, Kind::Out,        true,  0u },     // PrevViewToClip
      { 1440u, Kind::In,         true,  0u },     // PrevClipToView
      { 1504u, Kind::Out,        true,  0u },     // PrevTranslatedWorldToClip
      { 2048u, Kind::In,         true,  0u },     // PrevClipToRelativeWorld
      { 2112u, Kind::ScreenIn,   true,  1504u },  // PrevScreenToTranslatedWorld (partner PrevTranslatedWorldToClip)
      { 2176u, Kind::ClipToClip, false, 0u },     // ClipToPrevClip
      { 2240u, Kind::ClipToClip, false, 0u },     // ClipToPrevClipWithAA
    };

    const uint32_t g_ue57Origins[] = {
      1280u,  // ViewOriginLow (high + low = the camera's world origin)
      1296u,  // TranslatedWorldCameraOrigin
      1328u,  // WorldViewOriginLow
      1952u,  // RelativeWorldCameraOriginTO
      1968u,  // RelativeWorldViewOriginTO
    };

    const uint32_t g_ue57PrevOrigins[] = {
      1824u,  // PrevTranslatedWorldCameraOrigin
      1856u,  // PrevWorldCameraOriginLow
      1888u,  // PrevWorldViewOriginLow
      2000u,  // PrevRelativeWorldCameraOriginTO
      2016u,  // PrevRelativeWorldViewOriginTO
    };

    // Unity built-in render pipeline, UnityShaderVariables.cginc. Unity stores
    // its column-vector matrices column-major, so in memory order they act as
    // row-vector matrices, the same convention as above.
    const Field g_unityPerFrameFields[] = {
      {  80u, Kind::Out, false, 0u },   // glstate_matrix_projection
      { 272u, Kind::Out, false, 0u },   // unity_MatrixVP
    };

    const Field g_unity6PerFrameFields[] = {
      { 272u, Kind::Out, false, 0u },   // unity_MatrixVP
    };

    const Field g_unityPerCameraRareFields[] = {
      {  96u, Kind::Out, false, 0u },   // unity_CameraProjection
      { 160u, Kind::InChecked, false, 0u },   // unity_CameraInvProjection
    };

    const uint32_t g_unityPerCameraOrigins[] = {
      64u,    // _WorldSpaceCameraPos
    };

    const Profile g_profiles[] = {
      // UE 5.7 before 4.25: both are 8192 bytes with ClipToView at 576, so the
      // camera origin (translation of ViewToTranslatedWorld at 256) tells them apart
      { "UE5.7 view", 8192u, Match::Inverse, 448u, 576u, 0u, 1376u,
        g_ue57Fields, uint32_t(std::size(g_ue57Fields)),
        256u,  g_ue57Origins, uint32_t(std::size(g_ue57Origins)),
        1632u, g_ue57PrevOrigins, uint32_t(std::size(g_ue57PrevOrigins)),
        true, false, 832u, 1296u, 1168u },
      { "UE4.25 view", 8192u, Match::Inverse, 448u, 576u, 0u, 1328u,
        g_ue425Fields, uint32_t(std::size(g_ue425Fields)),
        256u,  g_ue425Origins, uint32_t(std::size(g_ue425Origins)),
        1584u, g_ue425PrevOrigins, uint32_t(std::size(g_ue425PrevOrigins)),
        true, false, 768u + 64u, 1088u },
      // Unreal loose shader parameters ($Globals) and other uniform buffers that
      // carry a matrix built as ScreenToTranslatedWorld * (an affine map whose
      // linear part has orthogonal columns: rotation times per-axis scale).
      // The deferred shadow projection's ScreenToShadowMatrix is one: the view's
      // screen-to-world chain followed by the light's orthographic projection.
      { "UE screen-space matrices", 0u, Match::ScreenAffine, None, 0u, 0u, None,
        nullptr, 0u, None, nullptr, 0u, None, nullptr, 0u,
        false, false },
      // UnityPerFrame: projection +80, view +144, inverse view +208, view-projection +272.
      // Seen on a shipped Unity 2019 title: +144 holds the view rotation only and +208 is zero.
      { "Unity UnityPerFrame", 368u, Match::Product, 80u, 144u, 272u, None,
        g_unityPerFrameFields, uint32_t(std::size(g_unityPerFrameFields)),
        None, nullptr, 0u, None, nullptr, 0u,
        true, true },
      // Unity 6 UnityPerFrame: same layout, but the projection slot +80 and the
      // inverse view +208 are left zero and the view +144 carries its translation
      { "Unity 6 UnityPerFrame", 368u, Match::ViewProjection, 80u, 144u, 272u, None,
        g_unity6PerFrameFields, uint32_t(std::size(g_unity6PerFrameFields)),
        None, nullptr, 0u, None, nullptr, 0u,
        true, true },
      // UnityPerCameraRare: clip planes +0, projection +96, inverse projection +160,
      // world-to-camera +224, camera-to-world +288 (+160 and +288 seen left at identity)
      { "Unity UnityPerCameraRare", 352u, Match::Rigid, 96u, 224u, 0u, None,
        g_unityPerCameraRareFields, uint32_t(std::size(g_unityPerCameraRareFields)),
        None, nullptr, 0u, None, nullptr, 0u,
        false, false },
      // UnityPerCamera: _Time .. unity_DeltaTime, _WorldSpaceCameraPos +64, ...
      { "Unity UnityPerCamera", 144u, Match::CameraOrigin, None, 64u, 0u, None,
        nullptr, 0u,
        None, g_unityPerCameraOrigins, uint32_t(std::size(g_unityPerCameraOrigins)),
        None, nullptr, 0u,
        false, false },
      // After every fixed layout, for engines without one (d3d11.stereoViewCbStructure).
      // A matrix that takes an affine space to this camera's clip space has, whatever
      // that space is, an x axis, a y axis and a w axis that are mutually orthogonal
      // with lengths in the ratio P00 : P11 : 1; its inverse has the matching rows.
      // Both storage orders are tried, since engines mix them.
      { "camera matrices by structure", 0u, Match::Structure, None, 0u, 0u, None,
        nullptr, 0u, None, nullptr, 0u, None, nullptr, 0u,
        true, false },
      // Last, after every fixed layout. Unity scriptable render pipelines (URP): the camera matrices are plain
      // shader globals, packed per shader into that shader's own buffer. A
      // buffer holding the view and, within 512 bytes after it, a view-projection
      // whose V^-1 * VP is a non-square perspective records the camera; any buffer
      // holding copies of its matrices or its position is patched where they are.
      { "Unity SRP globals", 0u, Match::Scan, None, 0u, 0u, None,
        nullptr, 0u, None, nullptr, 0u, None, nullptr, 0u,
        true, false },
    };

    // The last camera a recordCamera profile matched: origin, right axis and
    // projection terms, for profiles that carry an origin but no matrix.
    struct CameraCache {
      std::mutex mutex;
      bool       valid = false;
      float      origin[3] = { };
      float      axis[3] = { };
      float      up[3] = { };
      double     p00 = 0.0;
      double     p11 = 0.0;
      double     p32 = 0.0;
      double     p22 = 0.0;
      uint32_t   serial = 0u;
    };

    CameraCache g_camera;

    Mat load(const uint8_t* p, uint32_t offset) {
      float f[16];
      std::memcpy(f, p + offset, sizeof(f));
      Mat m;
      for (uint32_t i = 0; i < 16; i++)
        m[i] = f[i];
      return m;
    }

    void store(uint8_t* p, uint32_t offset, const Mat& m) {
      float f[16];
      for (uint32_t i = 0; i < 16; i++)
        f[i] = float(m[i]);
      std::memcpy(p + offset, f, sizeof(f));
    }

    Mat mul(const Mat& a, const Mat& b) {
      Mat r = { };
      for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = 0; j < 4; j++) {
          double s = 0.0;
          for (uint32_t k = 0; k < 4; k++)
            s += a[i * 4 + k] * b[k * 4 + j];
          r[i * 4 + j] = s;
        }
      }
      return r;
    }

    bool invert(const Mat& m, Mat& out) {
      // Gauss-Jordan with partial pivoting
      double a[4][8];
      for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = 0; j < 4; j++) {
          a[i][j] = m[i * 4 + j];
          a[i][j + 4] = i == j ? 1.0 : 0.0;
        }
      }
      for (uint32_t c = 0; c < 4; c++) {
        uint32_t p = c;
        for (uint32_t r = c + 1; r < 4; r++) {
          if (std::fabs(a[r][c]) > std::fabs(a[p][c]))
            p = r;
        }
        if (std::fabs(a[p][c]) < 1e-30)
          return false;
        if (p != c) {
          for (uint32_t j = 0; j < 8; j++)
            std::swap(a[p][j], a[c][j]);
        }
        double inv = 1.0 / a[c][c];
        for (uint32_t j = 0; j < 8; j++)
          a[c][j] *= inv;
        for (uint32_t r = 0; r < 4; r++) {
          if (r == c)
            continue;
          double f = a[r][c];
          if (f != 0.0) {
            for (uint32_t j = 0; j < 8; j++)
              a[r][j] -= f * a[c][j];
          }
        }
      }
      for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = 0; j < 4; j++)
          out[i * 4 + j] = a[i][j + 4];
      }
      return true;
    }

    bool isPerspective(const Mat& m) {
      // Row-vector projection: column w = (0, 0, +-1, 0)
      return std::fabs(m[3]) < 1e-5 && std::fabs(m[7]) < 1e-5
          && std::fabs(std::fabs(m[11]) - 1.0) < 1e-4 && std::fabs(m[15]) < 1e-5
          && std::fabs(m[0]) > 0.05 && std::fabs(m[5]) > 0.05
          && std::fabs(m[14]) > 1e-9
          && std::isfinite(m[0]) && std::isfinite(m[5]) && std::isfinite(m[10]) && std::isfinite(m[14]);
    }

    bool nearlyEqual(const Mat& a, const Mat& b, double tol) {
      for (uint32_t i = 0; i < 16; i++) {
        if (!(std::fabs(a[i] - b[i]) <= tol * (1.0 + std::fabs(b[i]))))
          return false;
      }
      return true;
    }

    bool isInverse(const Mat& P, const Mat& N) {
      const Mat identity = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
      return nearlyEqual(mul(P, N), identity, 1e-3);
    }

    // Orthonormal 3x3 rotation, w column (0, 0, 0, 1)
    bool isRigid(const Mat& m) {
      if (std::fabs(m[3]) > 1e-4 || std::fabs(m[7]) > 1e-4 || std::fabs(m[11]) > 1e-4 || std::fabs(m[15] - 1.0) > 1e-4)
        return false;

      for (uint32_t i = 0; i < 3; i++) {
        for (uint32_t j = 0; j < 3; j++) {
          double d = m[i * 4] * m[j * 4] + m[i * 4 + 1] * m[j * 4 + 1] + m[i * 4 + 2] * m[j * 4 + 2];
          if (std::fabs(d - (i == j ? 1.0 : 0.0)) > 1e-3)
            return false;
        }
      }
      return true;
    }

    // Shear S and its inverse for a projection P, separations sep (x) and sepY
    // (y, the viewer's height) and plane w_c: clip' = clip * S with
    // x' = x + sep * clip . v,  y' = y + sepY * clip . v,  v = e_w - w_c * P^-1[:,w]
    // (clip . v = w - w_c)
    bool shear(const Mat& P, double sep, double sepY, double wc, Mat& S, Mat& Si) {
      Mat Pi;
      if (!invert(P, Pi))
        return false;

      double v[4];
      for (uint32_t i = 0; i < 4; i++)
        v[i] = -wc * Pi[i * 4 + 3];
      v[3] += 1.0;

      S = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
      for (uint32_t i = 0; i < 4; i++) {
        S[i * 4 + 0] += sep * v[i];
        S[i * 4 + 1] += sepY * v[i];
      }

      // (I + v u^T)^-1 = I - v u^T / (1 + u . v),  u = (sep, sepY, 0, 0)
      double d = 1.0 + sep * v[0] + sepY * v[1];
      if (std::fabs(d) < 1e-12)
        return false;

      Si = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
      for (uint32_t i = 0; i < 4; i++) {
        Si[i * 4 + 0] -= sep * v[i] / d;
        Si[i * 4 + 1] -= sepY * v[i] / d;
      }
      return true;
    }

    // Plane depth, matching the vertex shift: mode 1 maps a reverse-Z depth
    // value dc to w_c = z / dc with z = P[w][z], the projected z of an
    // infinite reverse-Z projection. Other modes use the explicit plane.
    double planeDepth(double p32, uint32_t mode, float convergence, float dc) {
      if (mode == 1u && dc > 0.0f)
        return p32 / double(dc);
      return convergence;
    }

    // Moves origins by b along the camera's right axis and bY along its up axis
    void offsetOrigins(uint8_t* dst, const uint8_t* src, const float* axis, double b,
        const float* up, double bY, const uint32_t* origins, uint32_t count) {
      if (!std::isfinite(b) || !std::isfinite(bY))
        return;

      for (uint32_t i = 0; i < count; i++) {
        float origin[3];
        std::memcpy(origin, src + origins[i], sizeof(origin));
        for (uint32_t c = 0; c < 3; c++)
          origin[c] = float(origin[c] + b * axis[c] + bY * up[c]);
        std::memcpy(dst + origins[i], origin, sizeof(origin));
      }
    }

    // Scan profile state: the last camera found by value, and the view-projection
    // of the camera before it (previous-frame matrices for motion vectors)
    struct ScanCamera {
      std::mutex mutex;
      bool       valid = false;
      Mat        VP = { }, VPi = { }, P = { }, Pi = { }, prevVP = { }, prevVPi = { };
      bool       prevValid = false;
      float      origin[3] = { };
      float      axis[3] = { };
      float      up[3] = { };
    };

    ScanCamera g_scan;

    constexpr uint32_t ScanMinSize = 128u;
    constexpr uint32_t ScanPairWindow = 512u;

    bool nonSquarePerspective(const Mat& P) {
      return isPerspective(P) && std::fabs(std::fabs(P[0]) - std::fabs(P[5])) > 1e-3 * std::fabs(P[5]);
    }

    // A view and a view-projection by value: V rigid with its translation,
    // VP within the window after it, V^-1 * VP a non-square perspective
    bool scanFindCamera(const uint8_t* p, uint32_t size, Mat& V, Mat& VP, Mat& P) {
      for (uint32_t a = 0; a + 64u <= size; a += 16u) {
        V = load(p, a);

        // Cheap reject first: w column (0, 0, 0, 1)
        if (std::fabs(V[15] - 1.0) > 1e-4 || std::fabs(V[3]) > 1e-4 || std::fabs(V[7]) > 1e-4 || std::fabs(V[11]) > 1e-4)
          continue;
        if (!isRigid(V))
          continue;

        Mat Vi;
        if (!invert(V, Vi))
          continue;

        for (uint32_t b = a + 64u; b + 64u <= size && b <= a + ScanPairWindow; b += 16u) {
          VP = load(p, b);
          P = mul(Vi, VP);

          if (nonSquarePerspective(P))
            return true;
        }
      }
      return false;
    }

    enum class ScanKind : uint32_t { None, Out, In, PrevOut, PrevIn, ScreenIn };

    ScanKind scanClassify(const ScanCamera& cam, const Mat& M) {
      constexpr double tol = 2e-3;
      if (nearlyEqual(M, cam.VP, tol) || nearlyEqual(M, cam.P, tol))
        return ScanKind::Out;
      if (nearlyEqual(M, cam.VPi, tol) || nearlyEqual(M, cam.Pi, tol))
        return ScanKind::In;
      if (cam.prevValid && nearlyEqual(M, cam.prevVP, tol))
        return ScanKind::PrevOut;
      if (cam.prevValid && nearlyEqual(M, cam.prevVPi, tol))
        return ScanKind::PrevIn;

      // Screen to world (deferred light reconstruction): M * VP maps pixel
      // coordinates to clip space with a per-axis scale and offset only
      Mat X = mul(M, cam.VP);
      if (!(std::fabs(X[15]) > 1e-9))
        return ScanKind::None;
      for (auto& x : X)
        x /= X[15];

      bool screen = std::fabs(X[1]) < 1e-5 && std::fabs(X[4]) < 1e-5
        && std::fabs(X[3]) < 1e-5 && std::fabs(X[7]) < 1e-5 && std::fabs(X[11]) < 1e-4
        && std::fabs(X[2]) < 1e-5 && std::fabs(X[6]) < 1e-5
        && std::fabs(X[10] - 1.0) < 1e-3
        && std::fabs(X[0]) > 1e-6 && std::fabs(X[0]) < 0.1
        && std::fabs(X[5]) > 1e-6 && std::fabs(X[5]) < 0.1;
      return screen ? ScanKind::ScreenIn : ScanKind::None;
    }

    bool scanIsOrigin(const ScanCamera& cam, const uint8_t* p, uint32_t offset) {
      float v[3];
      std::memcpy(v, p + offset, sizeof(v));
      for (uint32_t c = 0; c < 3; c++) {
        if (!(std::fabs(v[c] - cam.origin[c]) <= 1e-4f * (1.0f + std::fabs(cam.origin[c]))))
          return false;
      }
      // A zero origin would match every zero-filled slot
      return cam.origin[0] != 0.0f || cam.origin[1] != 0.0f || cam.origin[2] != 0.0f;
    }

    // Structure profile. Works in the canonical form (row vectors, clip = x * M);
    // a matrix stored the other way round is transposed on load and on store.
    struct StructCamera {
      std::mutex mutex;
      bool       valid = false;
      double     p00 = 0.0, p11 = 0.0, p32 = 0.0;
    };

    StructCamera g_struct;

    // The main camera's clip -> world (canonical form), taken from the buffer that
    // also holds its projection. Gives the eye point and the axes for the data that
    // is not a matrix: camera positions and camera -> world bases.
    struct StructRef {
      std::mutex mutex;
      bool       valid = false;
      Mat        inverse = { };
      double     origin[3] = { };
      double     forward[3] = { };
    };

    StructRef g_structRef;
    std::atomic<bool> g_structRefValid = { false };
    std::atomic<uint32_t> g_structOriginLogged = { 0u };

    bool structNearOrigin(const uint8_t* p, uint32_t o, const double* origin) {
      float v[3];
      std::memcpy(v, p + o, sizeof(v));
      for (uint32_t c = 0; c < 3; c++) {
        if (!(std::fabs(double(v[c]) - origin[c]) <= 0.25))
          return false;
      }
      return std::fabs(origin[0]) + std::fabs(origin[1]) + std::fabs(origin[2]) > 1.0;
    }
    std::atomic<bool> g_structEnabled = { false };
    std::atomic<uint32_t> g_structLogged = { 0u };
    std::atomic<uint32_t> g_structCompositeLogged = { 0u };
    std::atomic<double> g_structP32 = { 0.0 };
    std::atomic<double> g_structP22 = { 0.0 };

    bool structEnabled() {
      static const int env = [] {
        const char* v = std::getenv("DXVK_STEREO_VIEWCB_STRUCTURE");
        return v && *v ? (std::string(v) != "0" ? 1 : 0) : -1;
      }();
      return env >= 0 ? env != 0 : g_structEnabled.load(std::memory_order_relaxed);
    }

    Mat transposed(const Mat& m) {
      Mat t;
      for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = 0; j < 4; j++)
          t[i * 4 + j] = m[j * 4 + i];
      }
      return t;
    }

    // A plain projection with a non-square aspect: the main camera's
    bool structIsProjection(const Mat& m) {
      return isPerspective(m)
          && std::fabs(m[1]) < 1e-6 && std::fabs(m[2]) < 1e-6 && std::fabs(m[4]) < 1e-6 && std::fabs(m[6]) < 1e-6
          && std::fabs(m[12]) < 1e-6 && std::fabs(m[13]) < 1e-6
          && std::fabs(m[8]) < 0.05 && std::fabs(m[9]) < 0.05
          && std::fabs(std::fabs(m[0]) - std::fabs(m[5])) > 1e-3 * std::fabs(m[5])
          && std::fabs(m[0]) < 50.0 && std::fabs(m[5]) < 50.0;
    }

    // X -> clip: columns x, y and w (their xyz part) orthogonal, lengths p00 : p11 : 1
    // times a common scale. A sub-pixel jitter adds a little of the w column to x and y.
    bool structIsOut(const Mat& m, double p00, double p11, double tol) {
      double c0[3] = { m[0], m[4], m[8] }, c1[3] = { m[1], m[5], m[9] }, c3[3] = { m[3], m[7], m[11] };
      double s2 = c3[0] * c3[0] + c3[1] * c3[1] + c3[2] * c3[2];
      if (!(s2 > 1e-6 && s2 < 1e6))
        return false;
      double j0 = (c0[0] * c3[0] + c0[1] * c3[1] + c0[2] * c3[2]) / s2;
      double j1 = (c1[0] * c3[0] + c1[1] * c3[1] + c1[2] * c3[2]) / s2;
      if (!(std::fabs(j0) < 0.05 && std::fabs(j1) < 0.05))
        return false;
      for (uint32_t i = 0; i < 3; i++) {
        c0[i] -= j0 * c3[i];
        c1[i] -= j1 * c3[i];
      }
      double n0 = c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2];
      double n1 = c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2];
      if (!(n0 > 0.0 && n1 > 0.0))
        return false;
      double d = c0[0] * c1[0] + c0[1] * c1[1] + c0[2] * c1[2];
      if (!(std::fabs(d) <= tol * std::sqrt(n0 * n1)))
        return false;
      double aspect = std::fabs(p00 / p11);
      if (!(std::fabs(std::sqrt(n0 / n1) - aspect) <= tol * aspect))
        return false;
      // The focal length may lag a zoom by a frame, but not by a factor of two
      double f = std::sqrt(n0 / s2) / std::fabs(p00);
      return f > 0.5 && f < 2.0;
    }

    // clip -> X: rows x and y are the camera's right and up axes over p00 and p11
    bool structIsIn(const Mat& m, double p00, double p11) {
      double na = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
      double nb = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
      if (!(na > 1e-12 && nb > 1e-12 && na < 1e12 && nb < 1e12))
        return false;
      if (!(std::fabs(m[3]) <= 1e-4 * std::sqrt(na) && std::fabs(m[7]) <= 1e-4 * std::sqrt(nb)))
        return false;
      double d = m[0] * m[4] + m[1] * m[5] + m[2] * m[6];
      if (!(std::fabs(d) <= 2e-3 * std::sqrt(na * nb)))
        return false;
      double inverseAspect = std::fabs(p11 / p00);
      if (!(std::fabs(std::sqrt(na / nb) - inverseAspect) <= 2e-3 * inverseAspect))
        return false;
      Mat inverse;
      return invert(m, inverse) && structIsOut(inverse, p00, p11, 2e-2);
    }

    // clip -> any affine space (light space, a shadow cascade, a volume): the camera's
    // clip -> world times an affine matrix. Whatever that matrix is, the w column of
    // the product is the projection's own: (0, 0, 1/p32, -p22/p32). The per-eye patch
    // is the same as for clip -> world.
    bool structIsInComposite(const Mat& m) {
      double p32 = g_structP32.load(std::memory_order_relaxed);
      double p22 = g_structP22.load(std::memory_order_relaxed);
      if (!(p32 > 1e-6))
        return false;
      double a = std::fabs(m[11]);
      if (!(std::fabs(a * p32 - 1.0) <= 2e-3))
        return false;
      if (!(std::fabs(m[3]) <= 1e-4 * a && std::fabs(m[7]) <= 1e-4 * a))
        return false;
      if (!(std::fabs(std::fabs(m[15]) - p22 / p32) <= 2e-3 * a))
        return false;
      double na = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
      double nb = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
      if (!(na > 1e-12 && nb > 1e-12 && na < 1e12 && nb < 1e12))
        return false;
      Mat inverse;
      return invert(m, inverse);
    }

    // (x * depth, y * depth, depth, 1) -> world, x and y in clip units: rows are the
    // camera's right axis over p00, its up axis over p11, its depth axis and its
    // position. Deferred passes rebuild positions with it instead of a clip -> world
    // matrix. It is affine, so only the axis lengths and the camera tell it apart.
    bool structIsRayBasis(const Mat& m, double p00, double p11) {
      if (!(std::fabs(m[3]) < 1e-6 && std::fabs(m[7]) < 1e-6 && std::fabs(m[11]) < 1e-6
         && std::fabs(m[15] - 1.0) < 1e-6))
        return false;
      double n0 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
      double n1 = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
      double n2 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
      if (!(n0 > 1e-8 && n1 > 1e-8 && n2 > 1e-8 && n0 < 1e8 && n1 < 1e8 && n2 < 1e8))
        return false;
      double d01 = m[0] * m[4] + m[1] * m[5] + m[2] * m[6];
      double d02 = m[0] * m[8] + m[1] * m[9] + m[2] * m[10];
      double d12 = m[4] * m[8] + m[5] * m[9] + m[6] * m[10];
      if (!(std::fabs(d01) <= 2e-3 * std::sqrt(n0 * n1) && std::fabs(d02) <= 2e-3 * std::sqrt(n0 * n2)
         && std::fabs(d12) <= 2e-3 * std::sqrt(n1 * n2)))
        return false;
      double inverseAspect = std::fabs(p11 / p00);
      if (!(std::fabs(std::sqrt(n0 / n1) - inverseAspect) <= 2e-3 * inverseAspect))
        return false;
      if (std::fabs(inverseAspect - 1.0) < 1e-2)
        return false;
      double focal = std::sqrt(n2 / n0) / std::fabs(p00);
      if (!(focal > 0.5 && focal < 2.0))
        return false;
      if (!g_structRefValid.load(std::memory_order_relaxed))
        return false;
      std::lock_guard<std::mutex> lock(g_structRef.mutex);
      double along = (m[8] * g_structRef.forward[0] + m[9] * g_structRef.forward[1] + m[10] * g_structRef.forward[2]) / std::sqrt(n2);
      return std::fabs(std::fabs(along) - 1.0) < 1e-3;
    }

    // 0 none, 1 to clip, 2 from clip, 3 ray basis; bit 2: stored transposed; bit 3: composite
    // Debug flags: 1 no composite, 2 no from-clip, 4 no to-clip, 8 no plain from-clip,
    // 16 also move stand-alone camera positions (off: it changes the fog), 64 no ray basis
    uint32_t structClassify(const Mat& m, double p00, double p11) {
      // Cheap reject: most slots are not finite, or hold colours and vectors
      double sum = 0.0;
      for (uint32_t i = 0; i < 16; i++)
        sum += std::fabs(m[i]);
      if (!(sum > 1e-3 && sum < 1e9))
        return 0u;

      if (structIsOut(m, p00, p11, 2e-3))
        return 1u;
      Mat t = transposed(m);
      if (structIsOut(t, p00, p11, 2e-3))
        return 1u | 4u;
      if (structIsIn(m, p00, p11))
        return 2u;
      if (structIsIn(t, p00, p11))
        return 2u | 4u;
      if (!(g_stereoDebugFlags.load(std::memory_order_relaxed) & 64u)) {
        if (structIsRayBasis(t, p00, p11))
          return 3u | 4u;
        if (structIsRayBasis(m, p00, p11))
          return 3u;
      }
      if (g_stereoDebugFlags.load(std::memory_order_relaxed) & 1u)
        return 0u;
      if (structIsInComposite(m))
        return 2u | 8u;
      if (structIsInComposite(t))
        return 2u | 4u | 8u;
      return 0u;
    }

    // Classifies the slot at an offset. A slot that straddles two fields can pass
    // by accident when the second one is a plain projection (its rows are axis
    // vectors); the projection, which starts inside this slot, wins.
    uint32_t structKindAt(const uint8_t* p, uint32_t size, uint32_t o, double p00, double p11) {
      uint32_t kind = structClassify(load(p, o), p00, p11);

      if (!kind)
        return 0u;

      for (uint32_t d = 16u; d <= 48u && o + d + 64u <= size; d += 16u) {
        Mat next = load(p, o + d);
        if (structIsProjection(next) || structIsProjection(transposed(next)))
          return 0u;
      }
      return kind;
    }

    // Engines upload thousands of constant buffers a frame and only a few sizes
    // ever hold a camera. A size that has not matched in its first 256 uploads
    // is looked at once in 32 from then on.
    struct StructSize {
      uint32_t size = 0u;
      uint32_t uploads = 0u;
      uint32_t hits = 0u;
    };

    std::array<StructSize, 128> g_structSizes;

    StructSize* structSizeEntry(uint32_t size) {
      for (auto& e : g_structSizes) {
        if (e.size == size)
          return &e;
        if (!e.size) {
          e.size = size;
          return &e;
        }
      }
      return nullptr;
    }

    bool structMatchScan(const uint8_t* p, uint32_t size);

    bool structMatch(const uint8_t* p, uint32_t size) {
      if (size < 64u || !structEnabled())
        return false;

      { std::lock_guard<std::mutex> lock(g_struct.mutex);
        if (auto* e = structSizeEntry(size)) {
          e->uploads++;
          if (!e->hits && e->uploads > 256u && (e->uploads & 31u))
            return false;
        }
      }

      bool hit = structMatchScan(p, size);

      if (hit) {
        std::lock_guard<std::mutex> lock(g_struct.mutex);
        if (auto* e = structSizeEntry(size))
          e->hits++;
      }
      return hit;
    }

    bool structMatchScan(const uint8_t* p, uint32_t size) {
      bool projection = false;

      // The main camera's projection, wherever it is uploaded
      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        Mat m = load(p, o);
        bool flipped = false;

        if (!structIsProjection(m)) {
          m = transposed(m);
          flipped = true;
          if (!structIsProjection(m))
            continue;
        }

        std::lock_guard<std::mutex> lock(g_struct.mutex);
        if (!g_struct.valid)
          Logger::info(str::format("D3D11: stereo: option A structure profile: projection found (", size, " bytes, +", o,
            flipped ? ", transposed" : "", ", p00 ", m[0], ", p11 ", m[5], ", p32 ", m[14], ")"));
        g_struct.p00 = std::fabs(m[0]);
        g_struct.p11 = std::fabs(m[5]);
        g_struct.p32 = std::fabs(m[14]);
        g_structP32.store(std::fabs(m[14]), std::memory_order_relaxed);
        g_structP22.store(std::fabs(m[10]), std::memory_order_relaxed);
        g_struct.valid = true;
        projection = true;
        break;
      }

      double p00, p11;
      { std::lock_guard<std::mutex> lock(g_struct.mutex);
        if (!g_struct.valid)
          return false;
        p00 = g_struct.p00;
        p11 = g_struct.p11;
      }

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        if (structKindAt(p, size, o, p00, p11))
          return true;
      }

      if (g_structRefValid.load(std::memory_order_relaxed)
       && (g_stereoDebugFlags.load(std::memory_order_relaxed) & 16u)) {
        double origin[3];
        { std::lock_guard<std::mutex> lock(g_structRef.mutex);
          for (uint32_t c = 0; c < 3; c++)
            origin[c] = g_structRef.origin[c];
        }
        for (uint32_t o = 0; o + 12u <= size; o += 4u) {
          if (structNearOrigin(p, o, origin))
            return true;
        }
      }
      return false;
    }

    bool structPatch(const uint8_t* src, uint32_t size, const D3D11StereoViewCbEye& eye, uint8_t* dst) {
      double p00, p11, p32;
      { std::lock_guard<std::mutex> lock(g_struct.mutex);
        if (!g_struct.valid)
          return false;
        p00 = g_struct.p00;
        p11 = g_struct.p11;
        p32 = g_struct.p32;
      }

      double wc = planeDepth(p32, eye.mode, eye.convergence, eye.dc);
      double sep = eye.sep, sepY = eye.sepY;

      if (!std::isfinite(wc))
        return false;

      // Bytes that belong to a patched matrix, one bit per 16-byte row
      std::array<uint64_t, 16> taken = { };
      auto take = [&] (uint32_t o) {
        for (uint32_t r = o / 16u; r < o / 16u + 4u && r < 1024u; r++)
          taken[r / 64u] |= uint64_t(1u) << (r % 64u);
      };
      auto isTaken = [&] (uint32_t o) {
        uint32_t r = o / 16u;
        return r < 1024u && ((taken[r / 64u] >> (r % 64u)) & 1u);
      };
      bool holdsProjection = false;
      Mat plainInverse = { };
      bool plainInverseFound = false;

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        Mat stored = load(src, o);
        uint32_t kind = structKindAt(src, size, o, p00, p11);

        if (!kind) {
          if (!holdsProjection && (structIsProjection(stored) || structIsProjection(transposed(stored))))
            holdsProjection = true;
          continue;
        }

        take(o);
        if ((kind & 3u) == 1u)
          holdsProjection = true;
        if ((kind & 11u) == 2u && !plainInverseFound) {
          plainInverse = (kind & 4u) ? transposed(stored) : stored;
          plainInverseFound = true;
        }

        const Mat m = (kind & 4u) ? transposed(stored) : stored;
        Mat r = m;
        uint32_t dbgFlags = g_stereoDebugFlags.load(std::memory_order_relaxed);
        if (((dbgFlags & 2u) && (kind & 3u) == 2u) || ((dbgFlags & 4u) && (kind & 3u) == 1u)
         || ((dbgFlags & 8u) && (kind & 11u) == 2u))
          continue;

        if ((kind & 3u) == 3u) {
          // The eye's position, and the depth axis sheared the other way
          double along = 0.0;
          { std::lock_guard<std::mutex> lock(g_structRef.mutex);
            along = m[8] * g_structRef.forward[0] + m[9] * g_structRef.forward[1] + m[10] * g_structRef.forward[2];
          }
          double sign = along < 0.0 ? -1.0 : 1.0;
          for (uint32_t c = 0; c < 3; c++) {
            double v = sep * m[c] + sepY * m[4 + c];
            r[8 + c] -= v;
            r[12 + c] += sign * wc * v;
          }
        } else if ((kind & 3u) == 1u) {
          // x' = x + sep * (w - wc), y' = y + sepY * (w - wc); the input's w is 1
          for (uint32_t i = 0; i < 4; i++) {
            double v = m[i * 4 + 3] - (i == 3u ? wc : 0.0);
            r[i * 4 + 0] += sep * v;
            r[i * 4 + 1] += sepY * v;
          }
        } else {
          // The inverse shear first; the output's w is 1 for a clip-space input
          for (uint32_t i = 0; i < 4; i++) {
            double v = (i == 3u ? 1.0 : 0.0) - wc * m[i * 4 + 3];
            for (uint32_t j = 0; j < 4; j++)
              r[i * 4 + j] -= v * (sep * m[j] + sepY * m[4 + j]);
          }
        }

        if (g_structLogged.load(std::memory_order_relaxed) < 64u && g_structLogged.fetch_add(1u) < 64u) {
          Logger::info(str::format("D3D11: stereo: option A structure profile: ", size, " bytes +", o,
            (kind & 3u) == 1u ? " to clip" : " from clip", (kind & 4u) ? " (transposed)" : ""));
        }

        if ((kind & 3u) == 3u && g_structCompositeLogged.load(std::memory_order_relaxed) < 48u && g_structCompositeLogged.fetch_add(1u) < 48u) {
          Logger::info(str::format("D3D11: stereo: option A structure profile: ", size, " bytes +", o,
            " pixel and depth to world", (kind & 4u) ? " (transposed)" : ""));
        }

        if ((kind & 11u) == 10u && g_structCompositeLogged.load(std::memory_order_relaxed) < 48u && g_structCompositeLogged.fetch_add(1u) < 48u) {
          Logger::info(str::format("D3D11: stereo: option A structure profile: ", size, " bytes +", o,
            " from clip to an affine space", (kind & 4u) ? " (transposed)" : ""));
        }

        store(dst, o, (kind & 4u) ? transposed(r) : r);
        o += 48u;
      }

      if (holdsProjection && plainInverseFound && std::fabs(plainInverse[11]) > 1e-12) {
        Mat direct;
        if (invert(plainInverse, direct)) {
          std::lock_guard<std::mutex> lock(g_structRef.mutex);
          g_structRef.inverse = plainInverse;
          double n = std::sqrt(direct[3] * direct[3] + direct[7] * direct[7] + direct[11] * direct[11]);
          for (uint32_t c = 0; c < 3; c++) {
            g_structRef.origin[c] = plainInverse[8 + c] / plainInverse[11];
            g_structRef.forward[c] = n > 0.0 ? direct[c * 4 + 3] / n : 0.0;
          }
          g_structRef.valid = true;
          g_structRefValid.store(true, std::memory_order_relaxed);
        }
      }

      // The eye point. The per-eye shear of the projection is the camera moved
      // sideways by sep * wc / p00 with an off-axis frustum, so a pass that rebuilds
      // positions as "camera position + depth * ray" needs the eye's position, and
      // a camera -> world basis needs its depth axis sheared the other way.
      uint32_t originFlags = g_stereoDebugFlags.load(std::memory_order_relaxed);
      if (g_structRefValid.load(std::memory_order_relaxed) && (originFlags & 16u)) {
        Mat inv;
        double origin[3], forward[3];
        { std::lock_guard<std::mutex> lock(g_structRef.mutex);
          inv = g_structRef.inverse;
          for (uint32_t c = 0; c < 3; c++) {
            origin[c] = g_structRef.origin[c];
            forward[c] = g_structRef.forward[c];
          }
        }
        double shear[3], move[3];
        for (uint32_t c = 0; c < 3; c++) {
          shear[c] = sep * inv[c] + sepY * inv[4 + c];
          move[c] = wc * shear[c];
        }

        for (uint32_t o = 0; o + 12u <= size; o += 4u) {
          if (isTaken(o) || isTaken(o + 8u) || !structNearOrigin(src, o, origin))
            continue;

          float v[3];
          std::memcpy(v, src + o, sizeof(v));

          // Rows right, up, depth, position of a camera -> world matrix
          if (!(originFlags & 32u) && !(o & 15u) && o >= 48u && !isTaken(o - 48u)) {
            Mat m = load(src, o - 48u);
            bool rigid = std::fabs(m[3]) < 1e-5 && std::fabs(m[7]) < 1e-5 && std::fabs(m[11]) < 1e-5
                      && std::fabs(m[15] - 1.0) < 1e-5;
            for (uint32_t r = 0; r < 3 && rigid; r++) {
              double n = m[r * 4] * m[r * 4] + m[r * 4 + 1] * m[r * 4 + 1] + m[r * 4 + 2] * m[r * 4 + 2];
              rigid = std::fabs(n - 1.0) < 1e-3;
            }
            if (rigid) {
              double along = m[8] * forward[0] + m[9] * forward[1] + m[10] * forward[2];
              if (std::fabs(std::fabs(along) - 1.0) < 1e-2) {
                float d[3];
                std::memcpy(d, src + o - 16u, sizeof(d));
                for (uint32_t c = 0; c < 3; c++)
                  d[c] = float(double(d[c]) - (along > 0.0 ? 1.0 : -1.0) * shear[c]);
                std::memcpy(dst + o - 16u, d, sizeof(d));
              }
            }
          }

          for (uint32_t c = 0; c < 3; c++)
            v[c] = float(double(v[c]) + move[c]);
          std::memcpy(dst + o, v, sizeof(v));

          if (g_structOriginLogged.load(std::memory_order_relaxed) < 48u && g_structOriginLogged.fetch_add(1u) < 48u)
            Logger::info(str::format("D3D11: stereo: option A structure profile: ", size, " bytes +", o, " camera position"));
          o += 8u;
        }
      }

      return true;
    }

    // The value scan runs in Unity players only: other engines keep their own
    // camera data in buffers that can hold a view and a view-projection too,
    // and a by-value patch there would be a guess. Every Unity player loads
    // UnityPlayer.dll. DXVK_STEREO_VIEWCB_SCAN=0|1 overrides the detection.
    bool scanEnabled() {
      static const bool enabled = [] {
        const char* v = std::getenv("DXVK_STEREO_VIEWCB_SCAN");
        if (v && *v)
          return std::string(v) != "0";
#ifdef _WIN32
        return GetModuleHandleA("UnityPlayer.dll") != nullptr;
#else
        return true;
#endif
      }();
      return enabled;
    }

    bool scanMatch(const uint8_t* p, uint32_t size) {
      if (size < ScanMinSize || !scanEnabled())
        return false;

      Mat V, VP, P;
      if (scanFindCamera(p, size, V, VP, P)) {
        Mat VPi, Pi;
        if (!invert(VP, VPi) || !invert(P, Pi) || std::fabs(VPi[11]) < 1e-12)
          return false;

        std::lock_guard<std::mutex> lock(g_scan.mutex);

        if (g_scan.valid && !nearlyEqual(VP, g_scan.VP, 1e-6)) {
          g_scan.prevVP = g_scan.VP;
          g_scan.prevVPi = g_scan.VPi;
          g_scan.prevValid = true;
        }

        g_scan.VP = VP;
        g_scan.VPi = VPi;
        g_scan.P = P;
        g_scan.Pi = Pi;

        // Eye position: row 2 of VP^-1 over its w; right axis: column 0 of the view rotation
        for (uint32_t c = 0; c < 3; c++) {
          g_scan.origin[c] = float(VPi[8 + c] / VPi[11]);
          g_scan.axis[c] = float(V[c * 4]);
          g_scan.up[c] = float(V[c * 4 + 1]);
        }

        g_scan.valid = true;
        return true;
      }

      std::lock_guard<std::mutex> lock(g_scan.mutex);

      if (!g_scan.valid)
        return false;

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        if (scanClassify(g_scan, load(p, o)) != ScanKind::None)
          return true;
      }
      return false;
    }

    bool scanPatch(const uint8_t* src, uint32_t size, const D3D11StereoViewCbEye& eye,
        const D3D11StereoViewCbEye& prev, uint8_t* dst) {
      ScanCamera cam;

      { std::lock_guard<std::mutex> lock(g_scan.mutex);
        if (!g_scan.valid)
          return false;
        cam.VP = g_scan.VP; cam.VPi = g_scan.VPi; cam.P = g_scan.P; cam.Pi = g_scan.Pi;
        cam.prevVP = g_scan.prevVP; cam.prevVPi = g_scan.prevVPi; cam.prevValid = g_scan.prevValid;
        std::memcpy(cam.origin, g_scan.origin, sizeof(cam.origin));
        std::memcpy(cam.axis, g_scan.axis, sizeof(cam.axis));
        std::memcpy(cam.up, g_scan.up, sizeof(cam.up));
      }

      double wc = planeDepth(cam.P[14], eye.mode, eye.convergence, eye.dc);
      double wcPrev = planeDepth(cam.P[14], prev.mode, prev.convergence, prev.dc);

      Mat S, Si, Sp, Spi;
      if (!shear(cam.P, eye.sep, eye.sepY, wc, S, Si) || !shear(cam.P, prev.sep, prev.sepY, wcPrev, Sp, Spi))
        return false;

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        Mat M = load(src, o);

        ScanKind kind = scanClassify(cam, M);

        switch (kind) {
          case ScanKind::Out:
          case ScanKind::PrevOut:
            store(dst, o, mul(M, kind == ScanKind::PrevOut ? Sp : S));
            o += 48u;
            break;

          case ScanKind::In:
          case ScanKind::PrevIn:
            store(dst, o, mul(kind == ScanKind::PrevIn ? Spi : Si, M));
            o += 48u;
            break;

          case ScanKind::ScreenIn: {
            Mat VPi;
            if (invert(cam.VP, VPi)) {
              store(dst, o, mul(mul(mul(M, cam.VP), Si), VPi));
              o += 48u;
            }
          } break;

          case ScanKind::None:
            break;
        }
      }

      double b = double(eye.sep) * wc / cam.P[0];
      double bY = double(eye.sepY) * wc / cam.P[5];

      for (uint32_t o = 0; o + 12u <= size; o += 16u) {
        if (scanIsOrigin(cam, src, o))
          offsetOrigins(dst, src, cam.axis, b, cam.up, bY, &o, 1u);
      }

      return true;
    }

    // ScreenAffine: the screen-to-translated-world matrices of the last few
    // distinct views a profile with screenToWorld matched (a frame renders
    // more than one view: scene captures, reflections, the main view)
    struct ScreenCam {
      Mat stw, stwInv, A, Ai, P;
      float wcol[4];    // STW's w column, the cheap pre-check on raw floats
    };

    struct ScreenCams {
      std::mutex mutex;
      ScreenCam  cams[4];
      uint32_t   count = 0;
      uint32_t   next = 0;
    };

    ScreenCams g_screen;
    std::atomic<bool> g_screenEnabled = { false };

    constexpr uint32_t ScreenMaxSize = 65536u;

    void recordScreenView(const Profile& prof, const uint8_t* p) {
      if (!prof.screenToWorld || !g_screenEnabled.load())
        return;

      ScreenCam cam;
      cam.stw = load(p, prof.screenToWorld);
      cam.P = load(p, prof.projection);

      // Screen (x*w, y*w, w, 1) to clip (x*w, y*w, z, w): z = P[2][2] w + P[3][2]
      cam.A = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, cam.P[10], 1,  0, 0, cam.P[14], 0 };

      if (!invert(cam.stw, cam.stwInv) || !invert(cam.A, cam.Ai)) {
        // P[3][2] = 0 (no reversed-Z near term) makes A singular
        static std::atomic<bool> warned = { false };
        if (!warned.exchange(true)) {
          Logger::warn(str::format("D3D11: stereo: option A screen-space matrices: view skipped, ",
            "screen-to-world or screen-to-clip not invertible (P[2][2] ", cam.P[10], ", P[3][2] ", cam.P[14],
            "); screen-space matrices of this view stay mono"));
        }
        return;
      }

      for (uint32_t r = 0; r < 4; r++)
        cam.wcol[r] = float(cam.stw[r * 4 + 3]);

      std::lock_guard<std::mutex> lock(g_screen.mutex);

      for (uint32_t i = 0; i < g_screen.count; i++) {
        if (nearlyEqual(g_screen.cams[i].stw, cam.stw, 1e-6)) {
          g_screen.cams[i] = cam;
          return;
        }
      }

      static bool logged = false;
      if (unlikely(!logged)) {
        logged = true;
        Logger::info(str::format("D3D11: stereo: option A screen-space matrices: first view recorded, w column (",
          cam.wcol[0], ", ", cam.wcol[1], ", ", cam.wcol[2], ", ", cam.wcol[3], ")"));
      }

      g_screen.cams[g_screen.next] = cam;
      g_screen.next = (g_screen.next + 1u) % uint32_t(std::size(g_screen.cams));
      g_screen.count = std::min<uint32_t>(g_screen.count + 1u, uint32_t(std::size(g_screen.cams)));
    }

    // M = STW * Y with Y affine (w column e_w, so M's w column is STW's) and the
    // columns of Y's linear part mutually orthogonal and non-zero
    bool screenWColumn(const ScreenCam& cam, const uint8_t* p, uint32_t offset) {
      for (uint32_t r = 0; r < 4; r++) {
        float a;
        std::memcpy(&a, p + offset + 16u * r + 12u, sizeof(a));
        float b = cam.wcol[r];
        if (!(std::fabs(a - b) <= 1e-4f * (1.0f + std::fabs(b))))
          return false;
      }
      return true;
    }

    // Slots (buffer size, offset) where a screen-space matrix passed the full
    // test once. An axis-aligned light and camera (sun overhead, camera level,
    // yawed along a light axis) make a real shadow matrix's plain columns
    // orthogonal too; in a known slot that must not snap the shadows to mono.
    // Append-only, read without a lock (plain-orthogonal matrices such as
    // identities are common, and each one asks)
    struct ScreenSlots {
      std::mutex                         mutex;
      std::array<std::atomic<uint64_t>, 64> keys = { };
      std::atomic<uint32_t>              count = { 0u };
    };

    ScreenSlots g_screenSlots;

    uint64_t screenSlotKey(uint32_t size, uint32_t offset) {
      return (uint64_t(size) << 32) | offset;
    }

    bool screenSlotKnown(uint32_t size, uint32_t offset) {
      uint64_t key = screenSlotKey(size, offset);
      uint32_t n = g_screenSlots.count.load(std::memory_order_acquire);
      for (uint32_t i = 0; i < n; i++) {
        if (g_screenSlots.keys[i].load(std::memory_order_relaxed) == key)
          return true;
      }
      return false;
    }

    void screenSlotRemember(uint32_t size, uint32_t offset) {
      if (screenSlotKnown(size, offset))
        return;

      std::lock_guard<std::mutex> lock(g_screenSlots.mutex);
      uint64_t key = screenSlotKey(size, offset);
      uint32_t n = g_screenSlots.count.load(std::memory_order_relaxed);

      for (uint32_t i = 0; i < n; i++) {
        if (g_screenSlots.keys[i].load(std::memory_order_relaxed) == key)
          return;
      }

      if (n < g_screenSlots.keys.size()) {
        g_screenSlots.keys[n].store(key, std::memory_order_relaxed);
        g_screenSlots.count.store(n + 1u, std::memory_order_release);
      }
    }

    // Offsets (any buffer size) where a screen-space matrix passed the full
    // test: Unreal's spot and per-object shadow projection shaders read the
    // same FShadowProjectionShaderParameters as the directional one, so their
    // ScreenToShadowMatrix sits where the sun's was found. Spot matrices are
    // only looked for there: scanning every offset matched a non-matrix block
    // (1024 bytes, +528, ShadowBufferSize and friends, right after the sun's
    // matrix) and cost 3.6 ms per frame on a shipped title.
    bool screenOffsetKnown(uint32_t offset) {
      uint32_t n = g_screenSlots.count.load(std::memory_order_acquire);
      for (uint32_t i = 0; i < n; i++) {
        if (uint32_t(g_screenSlots.keys[i].load(std::memory_order_relaxed)) == offset)
          return true;
      }
      return false;
    }

    // d3d11.stereoViewCbScreenSpot (on by default; DXVK_STEREO_VIEWCB_SCREEN_SPOT=0
    // turns it off), set by stereoViewCbSetScreenSpot.
    std::atomic<bool> g_screenSpotEnabled = { true };

    bool screenSpotEnabled() {
      return g_screenSpotEnabled.load(std::memory_order_relaxed);
    }

    bool screenSpotClassify(const ScreenCam& cam, const uint8_t* p, uint32_t offset, double* xyRatio);

    // Titles with no shadowed sun (indoor scenes lit by spot lights and a
    // flashlight) never give the spot search a known offset. Until a sun's matrix
    // has matched, every offset is tried with a stricter test, and the (size,
    // offset) slots it accepts are searched from then on. On a UE 4.27 bedroom
    // scene the matrix sits at 1024 bytes +464 (+448 in a second variant).
    ScreenSlots g_spotSlots;

    bool spotSlotKnown(uint32_t size, uint32_t offset) {
      uint64_t key = screenSlotKey(size, offset);
      uint32_t n = g_spotSlots.count.load(std::memory_order_acquire);
      for (uint32_t i = 0; i < n; i++) {
        if (g_spotSlots.keys[i].load(std::memory_order_relaxed) == key)
          return true;
      }
      return false;
    }

    void spotSlotRemember(uint32_t size, uint32_t offset) {
      std::lock_guard<std::mutex> lock(g_spotSlots.mutex);
      uint64_t key = screenSlotKey(size, offset);
      uint32_t n = g_spotSlots.count.load(std::memory_order_relaxed);

      for (uint32_t i = 0; i < n; i++) {
        if (g_spotSlots.keys[i].load(std::memory_order_relaxed) == key)
          return;
      }

      if (n < g_spotSlots.keys.size()) {
        g_spotSlots.keys[n].store(key, std::memory_order_relaxed);
        g_spotSlots.count.store(n + 1u, std::memory_order_release);
        Logger::info(str::format("D3D11: stereo: option A spot shadow matrix slot learned without a sun (",
          size, " bytes, +", offset, ")"));
      }
    }

    // The search without a sun is on while no sun's matrix has matched, and
    // only in buffers the size of a shadow projection shader's loose parameters
    // (256 to 1024 bytes seen), which keeps the looser test off everything else
    constexpr uint32_t SpotSearchMaxSize = 2048u;

    bool spotSearchAny(uint32_t size) {
      return size <= SpotSearchMaxSize && g_screenSlots.count.load(std::memory_order_acquire) == 0u;
    }

    // Stricter spot test for an offset no sun vouched for: the plain columns of
    // M mix the camera axes (a constant block of zeros, ones and sizes does not),
    // the light's x and y axes are scaled alike (a square shadow tile in an
    // atlas of aspect at most 4), and M's w column, the camera's screen axes
    // dotted with the light's forward axis, has no exact zeros: an affine
    // transform read one row late (w column 0, 0, 1, 0) passes the rest
    bool screenSpotStrict(const ScreenCam& cam, const uint8_t* p, uint32_t offset) {
      uint32_t zeros = 0u;
      for (uint32_t r = 0; r < 4; r++) {
        float a;
        std::memcpy(&a, p + offset + 16u * r + 12u, sizeof(a));
        zeros += a == 0.0f ? 1u : 0u;
      }
      if (zeros >= 2u)
        return false;

      double ratio = 0.0;
      if (!screenSpotClassify(cam, p, offset, &ratio))
        return false;
      if (!(ratio >= 0.25 && ratio <= 4.0))
        return false;

      Mat M = load(p, offset);
      double m[3];
      for (uint32_t c = 0; c < 3; c++) {
        m[c] = std::sqrt(M[c] * M[c] + M[4 + c] * M[4 + c] + M[8 + c] * M[8 + c]);
        if (!(m[c] > 1e-12) || !std::isfinite(m[c]))
          return false;
      }

      for (uint32_t i = 0; i < 3; i++) {
        for (uint32_t j = i + 1; j < 3; j++) {
          double d = M[i] * M[j] + M[4 + i] * M[4 + j] + M[8 + i] * M[8 + j];
          if (!(std::fabs(d) <= 2e-2 * m[i] * m[j]))
            return true;
        }
      }
      return false;
    }

    // A spot matrix at this offset of a buffer this size
    bool screenSpotAt(const ScreenCam& cam, const uint8_t* p, uint32_t size, uint32_t offset) {
      if (screenOffsetKnown(offset) || spotSlotKnown(size, offset))
        return screenSpotClassify(cam, p, offset, nullptr);

      if (!spotSearchAny(size) || !screenSpotStrict(cam, p, offset))
        return false;

      spotSlotRemember(size, offset);
      return true;
    }

    // Perspective (spot light) shadow: Y = STW^-1 * M = (translation) * light view
    // * perspective * scale-bias. Its w column is the light's forward axis, a unit
    // vector; columns 0 and 1 are the light's x and y axes scaled, plus a multiple
    // of the forward axis from the texture scale-bias, and orthogonal once that is
    // removed; column 2 is parallel to the forward axis.
    bool screenSpotClassify(const ScreenCam& cam, const uint8_t* p, uint32_t offset, double* xyRatio = nullptr) {
      float wc[4];
      for (uint32_t r = 0; r < 4; r++)
        std::memcpy(&wc[r], p + offset + 16u * r + 12u, sizeof(float));

      // Cheap pre-check: Y's w column = STW^-1 * M's w column, unit in xyz
      double w[4];
      for (uint32_t r = 0; r < 4; r++)
        w[r] = cam.stwInv[r * 4 + 0] * wc[0] + cam.stwInv[r * 4 + 1] * wc[1]
             + cam.stwInv[r * 4 + 2] * wc[2] + cam.stwInv[r * 4 + 3] * wc[3];

      double wn = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
      if (!(std::fabs(wn - 1.0) < 1e-3))
        return false;

      Mat Y = mul(cam.stwInv, load(p, offset));
      double c[3][3];
      double n[3];
      for (uint32_t k = 0; k < 3; k++) {
        for (uint32_t r = 0; r < 3; r++)
          c[k][r] = Y[r * 4 + k];
        n[k] = std::sqrt(c[k][0] * c[k][0] + c[k][1] * c[k][1] + c[k][2] * c[k][2]);
        if (!(n[k] > 1e-9) || !std::isfinite(n[k]))
          return false;
      }

      auto dot = [] (const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };

      // A texture scale-bias adds a multiple of w to x and y: compare what is left
      double r[2][3];
      double rn[2];
      for (uint32_t k = 0; k < 2; k++) {
        double d = dot(c[k], w) / (wn * wn);
        for (uint32_t i = 0; i < 3; i++)
          r[k][i] = c[k][i] - d * w[i];
        rn[k] = std::sqrt(dot(r[k], r[k]));
        if (!(rn[k] > 1e-6 * n[k]))
          return false;
      }

      if (!(std::fabs(dot(r[0], r[1])) <= 2e-3 * rn[0] * rn[1]))
        return false;

      if (xyRatio)
        *xyRatio = rn[0] / rn[1];

      // column 2 parallel to the forward axis
      return std::fabs(std::fabs(dot(c[2], w)) / wn - n[2]) <= 2e-3 * n[2];
    }

    bool screenClassify(const ScreenCam& cam, const Mat& M, uint32_t size, uint32_t offset, bool* plain = nullptr) {
      Mat Y = mul(cam.stwInv, M);

      if (!(std::fabs(Y[3]) < 1e-3 && std::fabs(Y[7]) < 1e-3 && std::fabs(Y[11]) < 1e-3 && std::fabs(Y[15] - 1.0) < 1e-3))
        return false;

      double n[3];
      for (uint32_t c = 0; c < 3; c++) {
        n[c] = std::sqrt(Y[c] * Y[c] + Y[4 + c] * Y[4 + c] + Y[8 + c] * Y[8 + c]);
        if (!(n[c] > 1e-9) || !std::isfinite(n[c]))
          return false;
      }

      for (uint32_t i = 0; i < 3; i++) {
        for (uint32_t j = i + 1; j < 3; j++) {
          double d = Y[i] * Y[j] + Y[4 + i] * Y[4 + j] + Y[8 + i] * Y[8 + j];
          if (!(std::fabs(d) <= 2e-3 * n[i] * n[j]))
            return false;
        }
      }

      // STW's rows are the camera axes scaled by 1/P[0][0], 1/P[1][1] and 1, so
      // the test above is column orthogonality of M under the metric diag(P00^2,
      // P11^2, 1). A matrix whose columns are orthogonal plainly (identity, a
      // scale-bias, a rigid transform, all common in constant buffers) passes it
      // trivially. A real screen-space matrix mixes the camera axes, so its
      // plain columns are not orthogonal.
      double m[3];
      for (uint32_t c = 0; c < 3; c++)
        m[c] = std::sqrt(M[c] * M[c] + M[4 + c] * M[4 + c] + M[8 + c] * M[8 + c]);


      bool plainOrthogonal = true;
      for (uint32_t i = 0; i < 3 && plainOrthogonal; i++) {
        for (uint32_t j = i + 1; j < 3; j++) {
          double d = M[i] * M[j] + M[4 + i] * M[4 + j] + M[8 + i] * M[8 + j];
          if (!(std::fabs(d) <= 2e-2 * m[i] * m[j])) {
            plainOrthogonal = false;
            break;
          }
        }
      }
      if (plain)
        *plain = plainOrthogonal;

      if (!plainOrthogonal)
        return true;

      // In a slot that held a screen-space matrix before, keep it, but never an
      // identity: shadow matrices scale world units into texture space
      const Mat identity = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
      return !nearlyEqual(M, identity, 1e-4) && screenSlotKnown(size, offset);
    }

    // DXVK_STEREO_VIEWCB_SCREEN_LOG=1: log the first matches, one per (size, offset)
    void screenLogMatch(uint32_t size, uint32_t offset, const Mat& M) {
      static const bool enabled = [] {
        const char* v = std::getenv("DXVK_STEREO_VIEWCB_SCREEN_LOG");
        return v && *v && std::string(v) != "0";
      }();
      if (!enabled)
        return;

      static std::mutex mutex;
      static std::vector<std::pair<uint32_t, uint32_t>> seen;
      std::lock_guard<std::mutex> lock(mutex);

      auto key = std::make_pair(size, offset);
      if (seen.size() >= 48u || std::find(seen.begin(), seen.end(), key) != seen.end())
        return;
      seen.push_back(key);

      std::string row;
      for (uint32_t i = 0; i < 16; i++)
        row += str::format(i && !(i & 3) ? " | " : " ", float(M[i]));
      Logger::info(str::format("D3D11: stereo: screen-space match ", size, " bytes +", offset, ":", row));
    }

    uint32_t screenCopyCams(ScreenCam* out) {
      std::lock_guard<std::mutex> lock(g_screen.mutex);
      for (uint32_t i = 0; i < g_screen.count; i++)
        out[i] = g_screen.cams[i];
      return g_screen.count;
    }

    // DXVK_STEREO_VIEWCB_SCREEN_SPOT_PROBE=1 (diagnostic): at every offset, log
    // the first blocks whose w column maps to a unit vector through STW^-1 (the
    // spot test's necessary condition) and whether the full test passes
    void screenSpotProbe(const ScreenCam* cams, uint32_t count, const uint8_t* p, uint32_t size) {
      static const bool enabled = [] {
        const char* v = std::getenv("DXVK_STEREO_VIEWCB_SCREEN_SPOT_PROBE");
        return v && *v && std::string(v) != "0";
      }();
      if (!enabled)
        return;

      static std::mutex mutex;
      static std::vector<std::pair<uint32_t, uint32_t>> seen;

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        for (uint32_t i = 0; i < count; i++) {
          float wc[4];
          for (uint32_t r = 0; r < 4; r++)
            std::memcpy(&wc[r], p + o + 16u * r + 12u, sizeof(float));
          double w[3];
          for (uint32_t r = 0; r < 3; r++)
            w[r] = cams[i].stwInv[r * 4 + 0] * wc[0] + cams[i].stwInv[r * 4 + 1] * wc[1]
                 + cams[i].stwInv[r * 4 + 2] * wc[2] + cams[i].stwInv[r * 4 + 3] * wc[3];
          double wn = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
          if (!(std::fabs(wn - 1.0) < 1e-2))
            continue;

          bool full = screenSpotClassify(cams[i], p, o);
          std::lock_guard<std::mutex> lock(mutex);
          auto key = std::make_pair(size, o);
          if (seen.size() >= 64u || std::find(seen.begin(), seen.end(), key) != seen.end())
            break;
          seen.push_back(key);

          Mat M = load(p, o);
          std::string row;
          for (uint32_t k = 0; k < 16; k++)
            row += str::format(k && !(k & 3) ? " | " : " ", float(M[k]));
          Logger::info(str::format("D3D11: stereo: spot probe ", size, " bytes +", o, " view ", i,
            " |w| ", wn, " full ", full ? 1 : 0, " known ", screenOffsetKnown(o) ? 1 : 0, ":", row));
          break;
        }
      }
    }

    bool screenMatch(const uint8_t* p, uint32_t size) {
      if (!g_screenEnabled.load() || size < 64u || size > ScreenMaxSize)
        return false;

      ScreenCam cams[4];
      uint32_t count = screenCopyCams(cams);

      bool spot = screenSpotEnabled();
      screenSpotProbe(cams, count, p, size);

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        for (uint32_t i = 0; i < count; i++) {
          if (screenWColumn(cams[i], p, o)) {
            if (screenClassify(cams[i], load(p, o), size, o))
              return true;
          } else if (spot && screenSpotAt(cams[i], p, size, o)) {
            return true;
          }
        }
      }
      return false;
    }

    bool screenPatch(const uint8_t* src, uint32_t size, float sep, float sepY, uint32_t mode,
        float convergence, float dc, uint8_t* dst) {
      ScreenCam cams[4];
      uint32_t count = screenCopyCams(cams);
      bool any = false;
      bool spot = screenSpotEnabled();

      static std::atomic<uint32_t> logged = { 0u };

      for (uint32_t o = 0; o + 64u <= size; o += 16u) {
        for (uint32_t i = 0; i < count; i++) {
          Mat M;

          if (screenWColumn(cams[i], src, o)) {
            M = load(src, o);
            bool plain = false;

            if (!screenClassify(cams[i], M, size, o, &plain))
              continue;

            if (!plain)
              screenSlotRemember(size, o);
          } else if (spot && screenSpotAt(cams[i], src, size, o)) {
            M = load(src, o);
          } else {
            continue;
          }

          // In the eye's sheared clip space: M' = A * S^-1 * A^-1 * M
          Mat S, Si;
          if (!shear(cams[i].P, sep, sepY, planeDepth(cams[i].P[14], mode, convergence, dc), S, Si))
            return false;

          store(dst, o, mul(mul(mul(cams[i].A, Si), cams[i].Ai), M));
          any = true;
          screenLogMatch(size, o, M);

          if (unlikely(logged.load() < 16u) && logged.fetch_add(1u) < 16u) {
            Logger::info(str::format("D3D11: stereo: option A screen-space matrix patched (", size,
              " bytes, +", o, ", view ", i, ", sep ", sep, ")"));
          }

          o += 48u;
          break;
        }
      }
      return any;
    }

    // The profile's projection: stored, or derived from V and VP
    bool projectionOf(const Profile& prof, const uint8_t* p, Mat& P) {
      if (prof.match != Match::ViewProjection) {
        P = load(p, prof.projection);
        return true;
      }

      Mat Vi;
      if (!invert(load(p, prof.signatureOffset), Vi))
        return false;

      P = mul(Vi, load(p, prof.productOffset));
      return true;
    }

    bool matchProfile(const Profile& prof, const uint8_t* p) {
      if (prof.match == Match::CameraOrigin) {
        std::lock_guard<std::mutex> lock(g_camera.mutex);

        if (!g_camera.valid)
          return false;

        float origin[3];
        std::memcpy(origin, p + prof.signatureOffset, sizeof(origin));

        for (uint32_t c = 0; c < 3; c++) {
          if (!(std::fabs(origin[c] - g_camera.origin[c]) <= 1e-3f * (1.0f + std::fabs(g_camera.origin[c]))))
            return false;
        }
        return true;
      }

      if (prof.match == Match::ViewProjection) {
        const Mat zero = { };
        Mat P;
        return nearlyEqual(load(p, prof.projection), zero, 0.0)
            && isRigid(load(p, prof.signatureOffset))
            && projectionOf(prof, p, P) && isPerspective(P)
            // shadow-map cube faces and spot lights render square
            && std::fabs(std::fabs(P[0]) - std::fabs(P[5])) > 1e-3 * std::fabs(P[5]);
      }

      Mat P = load(p, prof.projection);
      if (!isPerspective(P))
        return false;

      if (prof.match == Match::Inverse) {
        if (!isInverse(P, load(p, prof.signatureOffset)))
          return false;

        if (prof.originCheck != None && prof.axis != None) {
          Mat C = load(p, prof.axis);
          float o[3];
          std::memcpy(o, p + prof.originCheck, sizeof(o));

          for (uint32_t c = 0; c < 3; c++) {
            if (!(std::fabs(C[12 + c] - double(o[c])) <= 1e-3 * (1.0 + std::fabs(double(o[c])))))
              return false;
          }

          if (prof.forwardCheck != None) {
            float fw[3];
            std::memcpy(fw, p + prof.forwardCheck, sizeof(fw));

            for (uint32_t c = 0; c < 3; c++) {
              if (!(std::fabs(C[8 + c] - double(fw[c])) <= 1e-3))
                return false;
            }
          }
        }
        return true;
      }

      if (prof.match == Match::Rigid)
        return isRigid(load(p, prof.signatureOffset));

      // Rotation rows of V * P against the view-projection's
      Mat VP = mul(load(p, prof.signatureOffset), P);
      Mat ref = load(p, prof.productOffset);

      for (uint32_t i = 0; i < 12; i++) {
        if (!(std::fabs(VP[i] - ref[i]) <= 1e-3 * (1.0 + std::fabs(ref[i]))))
          return false;
      }
      return isRigid(load(p, prof.signatureOffset));
    }

    void recordCamera(const Profile& prof, const uint8_t* p) {
      if (!prof.recordCamera)
        return;

      // The eye is the point the view-projection maps to w = 0, x = y = 0:
      // [c, 1] is proportional to e_z * VP^-1 (row 2 of the inverse)
      Mat V = load(p, prof.signatureOffset);
      Mat VPi;

      if (!invert(load(p, prof.productOffset), VPi) || std::fabs(VPi[11]) < 1e-12)
        return;

      Mat P;
      if (!projectionOf(prof, p, P))
        return;

      std::lock_guard<std::mutex> lock(g_camera.mutex);
      for (uint32_t c = 0; c < 3; c++) {
        g_camera.origin[c] = float(VPi[8 + c] / VPi[11]);
        g_camera.axis[c] = float(V[c * 4]);   // view x axis in world: column 0 of the rotation
        g_camera.up[c] = float(V[c * 4 + 1]); // view y axis: column 1
      }
      g_camera.p00 = P[0];
      g_camera.p11 = P[5];
      g_camera.p32 = P[14];
      g_camera.p22 = P[10];
      g_camera.serial += 1u;
      g_camera.valid = true;
    }

  }


  int32_t stereoViewCbMatch(
    const void*                       pData,
          uint32_t                    size,
          bool                        screenScan) {
    const auto* p = reinterpret_cast<const uint8_t*>(pData);

    // Debug: DXVK_STEREO_CB_DUMP=<path> dumps the next 20000 constant buffer uploads
    // ([u32 size][bytes] records) each time the file <path>.go appears.
    { static const char* dumpPath = std::getenv("DXVK_STEREO_CB_DUMP");
      if (dumpPath && *dumpPath) {
        static std::mutex dumpMutex;
        static uint32_t calls = 0u, left = 0u;
        static FILE* out = nullptr;
        std::lock_guard<std::mutex> lock(dumpMutex);
        if (!left && !(++calls & 1023u)) {
          std::string go = std::string(dumpPath) + ".go";
          if (FILE* t = std::fopen(go.c_str(), "rb")) {
            std::fclose(t);
            std::remove(go.c_str());
            out = std::fopen(dumpPath, "wb");
            left = out ? 20000u : 0u;
          }
        }
        if (left && out) {
          if (size <= 16384u) {
            std::fwrite(&size, 4, 1, out);
            std::fwrite(p, 1, size, out);
          }
          if (!--left) {
            std::fclose(out);
            out = nullptr;
          }
        }
      }
    }

    for (uint32_t i = 0; i < std::size(g_profiles); i++) {
      const auto& prof = g_profiles[i];

      if (prof.match == Match::Structure) {
        if (structMatch(p, size))
          return int32_t(i);
        continue;
      }

      if (prof.match == Match::Scan) {
        if (scanMatch(p, size))
          return int32_t(i);
        continue;
      }

      if (prof.match == Match::ScreenAffine) {
        if (screenScan && screenMatch(p, size))
          return int32_t(i);
        continue;
      }

      if (size != prof.bufferSize || !matchProfile(prof, p))
        continue;

      static std::atomic<bool> dumped = { false };
      if (!dumped.load(std::memory_order_relaxed)) {
        const char* path = std::getenv("DXVK_STEREO_VIEWCB_DUMP");
        if (path && *path && !dumped.exchange(true)) {
          if (FILE* f = std::fopen(path, "wb")) {
            std::fwrite(p, 1, size, f);
            std::fclose(f);
            Logger::info(str::format("D3D11: stereo: option A ", prof.name, " buffer dumped to ", path));
          }
        }
      }

      recordCamera(prof, p);
      recordScreenView(prof, p);
      return int32_t(i);
    }

    return -1;
  }


  float stereoViewCbPlane(
          double                      p32,
    const D3D11StereoViewCbEye&       eye) {
    if (eye.mode != 1u || !(eye.dc > 0.0f) || !(p32 > 0.0))
      return 0.0f;

    return float(planeDepth(p32, eye.mode, eye.convergence, eye.dc));
  }


  bool stereoViewCbLastCamera(
          D3D11StereoViewCbCamera&    camera) {
    std::lock_guard<std::mutex> lock(g_camera.mutex);

    if (!g_camera.valid)
      return false;

    camera.p00 = g_camera.p00;
    camera.p11 = g_camera.p11;
    camera.p22 = g_camera.p22;
    camera.p32 = g_camera.p32;
    camera.serial = g_camera.serial;
    return true;
  }


  void stereoViewCbSetScreenMatrices(
          bool                        enable) {
    g_screenEnabled.store(enable);
  }


  void stereoViewCbSetScreenSpot(
          bool                        enable) {
    g_screenSpotEnabled.store(enable);
  }


  void stereoViewCbSetStructure(
          bool                        enable) {
    g_structEnabled.store(enable);
  }


  bool stereoViewCbProfileShears(
          int32_t                     profile) {
    return profile >= 0 && uint32_t(profile) < std::size(g_profiles) && g_profiles[profile].shear;
  }


  const char* stereoViewCbProfileName(
          int32_t                     profile) {
    return profile >= 0 && uint32_t(profile) < std::size(g_profiles) ? g_profiles[profile].name : "none";
  }


  bool stereoViewCbPatch(
          int32_t                     profile,
    const void*                       pSrc,
          uint32_t                    size,
    const D3D11StereoViewCbEye&       eye,
    const D3D11StereoViewCbEye&       prev,
          void*                       pDst) {
    const auto* src = reinterpret_cast<const uint8_t*>(pSrc);
    auto* dst = reinterpret_cast<uint8_t*>(pDst);
    std::memcpy(dst, src, size);

    if (profile < 0 || uint32_t(profile) >= std::size(g_profiles))
      return false;

    const auto& prof = g_profiles[profile];

    if (prof.match == Match::Structure)
      return structPatch(src, size, eye, dst);

    if (prof.match == Match::Scan)
      return scanPatch(src, size, eye, prev, dst);

    if (prof.match == Match::ScreenAffine)
      return screenPatch(src, size, eye.sep, eye.sepY, eye.mode, eye.convergence, eye.dc, dst);

    if (prof.projection == None) {
      // Origin only: the camera's projection and axes come from the cache
      float axis[3], up[3];
      double p00, p11, p32;

      { std::lock_guard<std::mutex> lock(g_camera.mutex);
        if (!g_camera.valid)
          return false;
        std::memcpy(axis, g_camera.axis, sizeof(axis));
        std::memcpy(up, g_camera.up, sizeof(up));
        p00 = g_camera.p00;
        p11 = g_camera.p11;
        p32 = g_camera.p32;
      }

      double wc = planeDepth(p32, eye.mode, eye.convergence, eye.dc);
      offsetOrigins(dst, src, axis, double(eye.sep) * wc / p00, up, double(eye.sepY) * wc / p11,
        prof.origins, prof.originCount);
      return true;
    }

    Mat P;
    if (!projectionOf(prof, src, P))
      return false;

    Mat Pp = prof.prevProjection != None ? load(src, prof.prevProjection) : P;

    if (!isPerspective(Pp))
      Pp = P;

    double wc = planeDepth(P[14], eye.mode, eye.convergence, eye.dc);
    double wcPrev = planeDepth(Pp[14], prev.mode, prev.convergence, prev.dc);

    // Previous-frame matrices: the previous frame's eye, so a moving viewer is no motion
    Mat S, Si, Sp, Spi;
    if (!shear(P, eye.sep, eye.sepY, wc, S, Si) || !shear(Pp, prev.sep, prev.sepY, wcPrev, Sp, Spi))
      return false;

    for (uint32_t i = 0; i < prof.fieldCount; i++) {
      const auto& f = prof.fields[i];
      Mat M = load(src, f.offset);
      Mat R;

      switch (f.kind) {
        case Kind::Out:
          R = mul(M, f.prev ? Sp : S);
          break;

        case Kind::In:
          R = mul(f.prev ? Spi : Si, M);
          break;

        case Kind::InChecked:
          if (!isInverse(f.prev ? Pp : P, M))
            continue;
          R = mul(f.prev ? Spi : Si, M);
          break;

        case Kind::ScreenIn: {
          Mat Mp = load(src, f.partner);
          Mat Mpi;
          if (!invert(Mp, Mpi))
            continue;
          R = mul(mul(mul(M, Mp), f.prev ? Spi : Si), Mpi);
        } break;

        case Kind::ClipToClip:
          R = mul(mul(Si, M), Sp);
          break;
      }

      store(dst, f.offset, R);
    }

    // The shear is a camera moved b = sep * w_c / P[0][0] along view +x and
    // bY = sepY * w_c / P[1][1] along view +y, plus an image shift. Passes that
    // start rays or view vectors at the camera need the eye's origin too;
    // PreViewTranslation stays, so translated world keeps the centre camera's
    // frame. Rows 0 and 1 of the camera-to-world matrix are the right and up axes.
    if (prof.axis != None) {
      float axis[3], up[3];
      std::memcpy(axis, src + prof.axis, sizeof(axis));
      std::memcpy(up, src + prof.axis + 16u, sizeof(up));
      offsetOrigins(dst, src, axis, double(eye.sep) * wc / P[0], up, double(eye.sepY) * wc / P[5],
        prof.origins, prof.originCount);
    }

    if (prof.prevAxis != None) {
      float axis[3], up[3];
      std::memcpy(axis, src + prof.prevAxis, sizeof(axis));
      std::memcpy(up, src + prof.prevAxis + 16u, sizeof(up));
      offsetOrigins(dst, src, axis, double(prev.sep) * wcPrev / Pp[0], up, double(prev.sepY) * wcPrev / Pp[5],
        prof.prevOrigins, prof.prevOriginCount);
    }

    return true;
  }

}
