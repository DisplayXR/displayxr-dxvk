#pragma once

#include <atomic>
#include <cstdint>

namespace dxvk {

  extern std::atomic<uint32_t> g_stereoDebugFlags;

  /**
   * \brief Stereo option A: per-eye patching of the engine's view uniform buffer
   *
   * The generic stereo path shifts every vertex in clip space at the last
   * SV_Position write: x += sep * (w - w_c). Passes that go back from the
   * screen to the world (temporal AA history reprojection, velocity, motion
   * blur, screen-space reflections, deferred light reconstruction) use the
   * engine's own matrices, which describe the unshifted camera, and so
   * disagree with the shifted geometry by exactly that offset.
   *
   * In clip space the shift is the shear S = I + q e_x^T (row-vector
   * convention, clip' = clip * S) with q = sep * e_w - sep * w_c * P^-1[:,w].
   * Every camera field of the view buffer is then one of:
   *   clip-out  (X -> clip)            M' = M * S
   *   clip-in   (clip -> Y)            N' = S^-1 * N
   *   screen-in (screen -> clip -> Y)  K' = K * Mp * S^-1 * Mp^-1  (Mp: its clip-out partner)
   *   clip->prev-clip                  C' = S^-1 * C * S_prev
   * Previous-frame fields use S built from the previous projection.
   *
   * Profiles, each identified and verified per upload by its content; uploads
   * that do not verify are left alone, so a wrong guess degrades to today's path:
   *   Unreal Engine 4.25 FViewUniformShaderParameters (8192 bytes): a
   *   perspective ViewToClip at +448 whose inverse is the ClipToView at +576.
   *   Unity built-in UnityPerFrame (368): projection at +80 with view * projection
   *   equal to the view-projection at +272. UnityPerCameraRare (352): projection
   *   at +96 whose inverse is at +160. UnityPerCamera (144): _WorldSpaceCameraPos
   *   at +64 equal to the last UnityPerFrame camera's origin (origin only).
   * The patch also moves camera-origin fields by the eye's baseline along the
   * camera's right axis (the shear is that camera translation plus an image shift).
   */
  struct D3D11StereoViewCbProfile {
    uint32_t bufferSize;
    uint32_t viewToClip;       // current projection P
    uint32_t clipToView;       // P^-1, signature check
    uint32_t prevViewToClip;   // previous projection
  };

  /**
   * \brief Checks whether an upload is a view uniform buffer of a known profile
   *
   * \param [in] screenScan Also look for screen-space matrices by value. That
   *   reads the whole upload, so callers pass it for application memory
   *   (UpdateSubresource) only: reading every mapped constant buffer back
   *   cost 35 ms per frame on the iGPU, whose mapped memory is uncached.
   * \returns Profile index, or -1
   */
  int32_t stereoViewCbMatch(
    const void*                       pData,
          uint32_t                    size,
          bool                        screenScan = false);

  /**
   * \brief Projection terms of the last camera a view buffer carried
   *
   * Row-vector projection P: p00 = P[0][0], p11 = P[1][1], p22 = P[2][2],
   * p32 = P[3][2] (the term a reverse-Z depth value scales with, the near
   * plane of an infinite projection). \c serial counts the cameras seen.
   */
  struct D3D11StereoViewCbCamera {
    double   p00    = 0.0;
    double   p11    = 0.0;
    double   p22    = 0.0;
    double   p32    = 0.0;
    uint32_t serial = 0u;
  };

  /**
   * \brief Reads the last recorded camera
   * \returns \c false when no camera has been recorded yet
   */
  bool stereoViewCbLastCamera(
          D3D11StereoViewCbCamera&    camera);

  /**
   * \brief Enables the screen-space matrix profile
   *
   * Matrices built as an Unreal view's ScreenToTranslatedWorld times an
   * orthogonally-scaled affine map (the deferred shadow projection's
   * ScreenToShadowMatrix), found by value in any constant buffer once a view
   * buffer has been matched, get the eye's shear too.
   */
  void stereoViewCbSetScreenMatrices(
          bool                        enable);

  /**
   * \brief Enables the spot (perspective) screen-space matrices
   *
   * Perspective ScreenToShadowMatrix values (spot and per-object shadows),
   * looked for only at offsets where a directional one passed the full test.
   * Needs the screen-space profile. On by default.
   */
  void stereoViewCbSetScreenSpot(
          bool                        enable);

  /**
   * \brief Enables the structure profile
   *
   * For engines without a fixed-layout profile: camera matrices are
   * recognised in any constant buffer by their structure (see the profile
   * table) and sheared where they are. Off by default.
   * Env: DXVK_STEREO_VIEWCB_STRUCTURE=1/0 overrides it.
   */
  void stereoViewCbSetStructure(
          bool                        enable);

  /**
   * \brief Whether a profile's patch shears clip space
   *
   * A stage that reads such a copy must not also get the generic vertex
   * shift. Origin-only profiles (a camera position without matrices) leave
   * the shift alone.
   */
  bool stereoViewCbProfileShears(
          int32_t                     profile);

  /**
   * \brief Profile name for logs
   */
  const char* stereoViewCbProfileName(
          int32_t                     profile);

  /**
   * \brief One eye's shift and convergence plane
   *
   * \c sep / \c sepY: this eye's x shift and the y shift of both eyes (clip
   * units per w); \c mode: plane mode (0 = w_c given, 1 = reverse-Z depth
   * value); \c convergence: w_c for mode 0; \c dc: depth value of the plane
   * for mode 1.
   */
  struct D3D11StereoViewCbEye {
    float    sep         = 0.0f;
    float    sepY        = 0.0f;
    uint32_t mode        = 0u;
    float    convergence = 0.0f;
    float    dc          = 0.0f;
  };

  /**
   * \brief Writes the patched copy of a view uniform buffer for one eye
   *
   * \param [in] profile Profile index from \c stereoViewCbMatch
   * \param [in] pSrc Application data
   * \param [in] size Buffer size
   * \param [in] eye This eye's shifts and plane, as pushed for the next draws
   * \param [in] prev The same eye as the previous frame drew it: the
   *    previous-frame matrices (motion vectors, temporal AA) use it, or a
   *    moving viewer reads as scene motion and the temporal history smears
   * \param [out] pDst Patched copy, \c size bytes
   * \returns \c false if the matrices could not be inverted (pDst is a plain copy)
   */
  bool stereoViewCbPatch(
          int32_t                     profile,
    const void*                       pSrc,
          uint32_t                    size,
    const D3D11StereoViewCbEye&       eye,
    const D3D11StereoViewCbEye&       prev,
          void*                       pDst);

  /**
   * \brief Depth (w) of the screen plane a patch shears a camera about
   *
   * \param [in] p32 The camera's projection term P[3][2]
   * \param [in] eye Stereo parameters of the patch
   * \returns The plane's w; 0 when the plane is not given as a reverse-Z
   *    depth value (the patch then uses the explicit convergence)
   */
  float stereoViewCbPlane(
          double                      p32,
    const D3D11StereoViewCbEye&       eye);

}
