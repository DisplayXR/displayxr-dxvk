#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <type_traits>
#include <vector>

#include "../dxvk/dxvk_adapter.h"
#include "../dxvk/dxvk_cs.h"
#include "../dxvk/dxvk_device.h"
#include "../dxvk/dxvk_staging.h"

#include "../d3d10/d3d10_multithread.h"

#include "../util/util_flush.h"

#include "d3d11_annotation.h"
#include "d3d11_buffer.h"
#include "d3d11_cmd.h"
#include "d3d11_context_ext.h"
#include "d3d11_context_state.h"
#include "d3d11_device_child.h"
#include "d3d11_texture.h"

namespace dxvk {

  /**
   * \brief Stereo replay statistics (d3d11.stereoStats)
   *
   * Per-process counters, only touched while the option is on. The
   * immediate context logs per-frame averages every N presents.
   */
  enum class D3D11StereoStat : uint32_t {
    Draws,                  ///< Draw calls reaching the stereo check
    DrawsStereoTarget,      ///< ... with a stereo-tagged RTV/DSV bound
    ReplayGeometry,         ///< Draws replayed per eye, depth test on
    ReplayScreen,           ///< Draws replayed per eye, screen-space
    ReplayWithViewCb,       ///< Replayed draws/dispatches with option A buffers
    Dispatches,             ///< Dispatch calls reaching the stereo check
    DispatchesStereo,       ///< ... with a stereo SRV or UAV bound
    ReplayDispatch,         ///< Dispatches replayed per eye
    ReplayDispatchReadOnly, ///< ... of which write no stereo texture
    SkipDispatchReadOnly,   ///< Read-only dispatches run once (writes mode)
    ReplayLayered,          ///< Replayed draws that took the layered path
    Count
  };

  extern std::atomic<bool> g_stereoStatsOn;
  extern std::array<std::atomic<uint64_t>, uint32_t(D3D11StereoStat::Count)> g_stereoStats;

  inline void StereoStat(D3D11StereoStat stat) {
    if (unlikely(g_stereoStatsOn.load(std::memory_order_relaxed)))
      g_stereoStats[uint32_t(stat)].fetch_add(1u, std::memory_order_relaxed);
  }

  class D3D11DeferredContext;
  class D3D11ImmediateContext;

  /**
   * \brief Stereo replay attachment substitution
   *
   * A render target or depth-stencil attachment on a stereo-tagged
   * texture, with the per-eye layer views that replace the FULL
   * view while a screen-space draw is replayed.
   */
  struct D3D11StereoReplayTarget {
    /// Color attachment index, or \c MaxNumRenderTargets for depth
    uint32_t                          index = 0u;
    /// Single-layer views, one per eye
    std::array<Rc<DxvkImageView>, 2>  layers = { };
  };

  /**
   * \brief Stereo replay resource substitution
   *
   * A shader resource or unordered access view on a stereo-tagged
   * texture, with the per-eye layer views that replace it while
   * a draw or dispatch is replayed, and the view to restore.
   */
  struct D3D11StereoReplayView {
    /// Shader stages that access the binding
    VkShaderStageFlags                stages = 0u;
    /// Backend resource binding slot
    uint32_t                          slot = 0u;
    /// Single-layer views, one per eye
    std::array<Rc<DxvkImageView>, 2>  layers = { };
    /// View bound by the D3D11 state, rebound afterwards
    Rc<DxvkImageView>                 restore = nullptr;
  };

  /**
   * \brief Stereo replay constant buffer substitution (option A)
   *
   * A constant buffer recognised as the engine's view uniform buffer,
   * with the per-eye patched copies that replace it while a draw or
   * dispatch is replayed, and the slice to restore.
   * See the stereo design notes and d3d11_stereo_viewcb.h.
   */
  struct D3D11StereoReplayCb {
    /// Shader stage that binds the buffer
    VkShaderStageFlags                stages = 0u;
    /// Backend uniform buffer slot
    uint32_t                          slot = 0u;
    /// Patched copies, one per eye
    std::array<DxvkBufferSlice, 2>    eyes = { };
    /// Slice bound by the D3D11 state, rebound afterwards
    DxvkBufferSlice                   restore;
    /// The copies shear clip space (see stereoViewCbProfileShears)
    bool                              shear = true;
    /// Depth (w) of the plane the copies were sheared about, 0 = unknown
    float                             plane = 0.0f;
  };

  /**
   * \brief Stereo replay buffer view substitution
   *
   * A buffer SRV or UAV on a buffer that has a right-eye twin.
   */
  struct D3D11StereoReplayBufferView {
    VkShaderStageFlags                stages = 0u;
    uint32_t                          slot = 0u;
    /// Views per eye; the left one is what the D3D11 state binds
    std::array<Rc<DxvkBufferView>, 2> eyes = { };
  };

  /**
   * \brief Stereo per-eye replay state
   *
   * Captured by the CS command that executes a screen-space draw or
   * a dispatch once per eye with per-layer views substituted. The
   * D3D11 context state is untouched by a replay: the backend
   * bindings are restored before the command returns, so later
   * draws see the regular (FULL / left-eye) views again.
   * See the stereo design notes, "Pass rule".
   */
  struct D3D11StereoReplayState {
    /// Whether this is a draw (attachments and shift apply)
    bool                              isGraphics = false;
    /// Whether this is a geometry pass (depth test on) replayed per
    /// eye instead of rendered through multiview, see the
    /// stereoReplayGeometry option. The shift stays on and the shared
    /// stereo parameters are pushed per eye so that the mono pass,
    /// in which ViewIndex reads 0, applies this eye's separation.
    bool                              geometry = false;
    /// Pre-rasterization stage that applies the clip-space shift
    /// for multiview passes. Disabled while replaying a screen-space
    /// pass since the per-eye passes render with a zero view mask;
    /// kept enabled for a geometry replay.
    VkShaderStageFlagBits             shiftStage = VkShaderStageFlagBits(0);
    /// Shared stereo parameters as pushed by the D3D11 context at
    /// record time; a geometry replay overrides and restores them
    D3D11StereoPushData               params = { };
    /// Attachments as bound by the D3D11 state (FULL views)
    DxvkRenderTargets                 targets;
    /// Attachments to substitute per eye
    small_vector<D3D11StereoReplayTarget, 4> targetSubs;
    /// Shader resources and UAVs to substitute per eye
    small_vector<D3D11StereoReplayView, 8>   viewSubs;
    /// View uniform buffers to substitute per eye (option A)
    small_vector<D3D11StereoReplayCb, 4>     cbSubs;
    /// Buffer views to substitute per eye (twinned buffers)
    small_vector<D3D11StereoReplayBufferView, 4> bufSubs;
    /// Indirect argument buffer per eye, when it has a right-eye twin
    std::array<DxvkBufferSlice, 2>    argEyes = { };
    bool                              argSub = false;
    /// Layered replay: the attachments stay bound (two-layer views) and
    /// the eye is routed through bit 1 of the shift stage's push dword
    bool                              layered = false;
    /// Diagnostic: leave the draw out
    bool                              diagSkip = false;
    /// Diagnostic: log what bind() pushes for this draw
    bool                              diagLog = false;
    /// Push dword value of the shift stage to restore after a replay
    uint32_t                          restoreStageData = 1u;
    /// Whether the shift stage reads a substituted view buffer, in which
    /// case its matrices already carry the eye offset and the clip-space
    /// shift is turned off for the replay
    bool                              cbShiftStage = false;
    /// Depth (w) of the plane that view buffer was sheared about. Above
    /// zero, the shift stage adds what is missing to the offset the
    /// vertex's own depth value asks for (d3d11.stereoViewCbFollowDepth)
    float                             cbPlane = 0.0f;
    /// Background draw (d3d11.stereoBackgroundBehind)
    bool                              background = false;
    /// Draw whose submitted depth is pinned to the far value
    /// (d3d11.stereoFarPinnedAtInfinity)
    bool                              infinity = false;

    /**
     * \brief Binds per-eye views
     * \param [in] ctx Backend context
     * \param [in] eye Eye layer, 0 = left, 1 = right
     */
    void bind(
            DxvkContext*              ctx,
            uint32_t                  eye) const;

    /**
     * \brief Restores views bound by the D3D11 state
     * \param [in] ctx Backend context
     */
    void restore(
            DxvkContext*              ctx) const;
  };

  template<bool IsDeferred>
  struct D3D11ContextObjectForwarder;

  /**
   * \brief Object forwarder for immediate contexts
   *
   * Binding methods can use this to efficiently bind objects
   * to the DXVK context without redundant reference counting.
   */
  template<>
  struct D3D11ContextObjectForwarder<false> {
    template<typename T>
    static T&& move(T& object) {
      return std::move(object);
    }
  };

  /**
   * \brief Object forwarder for deferred contexts
   *
   * This forwarder will create a copy of the object passed
   * into it, so that CS chunks can be reused if necessary.
   */
  template<>
  struct D3D11ContextObjectForwarder<true> {
    template<typename T>
    static T move(const T& object) {
      return object;
    }
  };

  /**
   * \brief Common D3D11 device context implementation
   *
   * Implements all common device context methods, but since this is
   * templates with the actual context type (deferred or immediate),
   * all methods can call back into context-specific methods without
   * having to use virtual methods.
   */
  template<typename ContextType>
  class D3D11CommonContext : public D3D11DeviceChild<ID3D11DeviceContext4> {
    constexpr static bool IsDeferred = std::is_same_v<ContextType, D3D11DeferredContext>;
    using Forwarder = D3D11ContextObjectForwarder<IsDeferred>;

    template<typename T> friend class D3D11DeviceContextExt;
    template<typename T> friend class D3D11UserDefinedAnnotation;

    // Use a local staging buffer to handle tiny uploads, most
    // of the time we're fine with hitting the global allocator
    constexpr static VkDeviceSize StagingBufferSize = 256ull << 10;
  protected:
    // Compile-time debug flag to force lazy binding on (True) or off (False)
    constexpr static Tristate DebugLazyBinding = Tristate::Auto;
  public:
    
    D3D11CommonContext(
            D3D11Device*            pParent,
      const Rc<DxvkDevice>&         Device,
            UINT                    ContextFlags,
            DxvkCsChunkFlags        CsFlags);

    ~D3D11CommonContext();

    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID  riid,
            void**  ppvObject);

    D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType();

    UINT STDMETHODCALLTYPE GetContextFlags();

    /**
     * \brief Queries the scene depth pick
     *
     * Stereo fork (M3-AUTOCONV-DESIGN.md, section 3). Returns the
     * stereo-tagged depth texture with the most depth-tested draws in
     * the previous completed frame, i.e. the frame that the last
     * RotateSceneDepthFrame call closed, and its Z convention. Only the
     * immediate context tracks this; the caller holds the context lock.
     * \param [out] Image Backend image of the picked depth texture
     * \param [out] Mode 0 = undetected, 1 = reverse-Z, 2 = forward-Z
     * \returns \c true if a texture was picked
     */
    bool GetSceneDepthPick(
            Rc<DxvkImage>&                    Image,
            uint32_t&                         Mode) const {
      Image = m_sceneDepthPick.image;
      Mode = m_sceneDepthPick.mode;
      return Image != nullptr;
    }

    /**
     * \brief Queries the scene depth pick with its statistics
     * \returns Pick of the previous completed frame
     */
    const D3D11SceneDepthPick& GetSceneDepthPick() const {
      return m_sceneDepthPick;
    }

    /**
     * \brief Closes the scene depth frame
     *
     * Picks the scene depth texture for the frame recorded so far,
     * publishes it through GetSceneDepthPick and starts a new frame.
     * The immediate context calls this from EndFrame, i.e. once per
     * Present, before the swap chain's stereo work of that Present;
     * the swap chain does not need to call it. No-op on deferred
     * contexts. The caller holds the context lock.
     */
    void RotateSceneDepthFrame();
    
    void STDMETHODCALLTYPE ClearState();

    void STDMETHODCALLTYPE DiscardResource(ID3D11Resource *pResource);

    void STDMETHODCALLTYPE DiscardView(ID3D11View* pResourceView);

    void STDMETHODCALLTYPE DiscardView1(
            ID3D11View*                      pResourceView,
      const D3D11_RECT*                      pRects,
            UINT                             NumRects);

    void STDMETHODCALLTYPE DiscardViewBase(
            ID3D11View*                      pResourceView,
      const D3D11_RECT*                      pRects,
            UINT                             NumRects);

    void STDMETHODCALLTYPE CopySubresourceRegion(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
            UINT                              DstX,
            UINT                              DstY,
            UINT                              DstZ,
            ID3D11Resource*                   pSrcResource,
            UINT                              SrcSubresource,
      const D3D11_BOX*                        pSrcBox);

    void STDMETHODCALLTYPE CopySubresourceRegion1(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
            UINT                              DstX,
            UINT                              DstY,
            UINT                              DstZ,
            ID3D11Resource*                   pSrcResource,
            UINT                              SrcSubresource,
      const D3D11_BOX*                        pSrcBox,
            UINT                              CopyFlags);

    void STDMETHODCALLTYPE CopySubresourceRegionBase(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
            UINT                              DstX,
            UINT                              DstY,
            UINT                              DstZ,
            ID3D11Resource*                   pSrcResource,
            UINT                              SrcSubresource,
      const D3D11_BOX*                        pSrcBox,
            UINT                              CopyFlags);

    void STDMETHODCALLTYPE CopyResource(
            ID3D11Resource*                   pDstResource,
            ID3D11Resource*                   pSrcResource);

    void STDMETHODCALLTYPE CopyStructureCount(
            ID3D11Buffer*                     pDstBuffer,
            UINT                              DstAlignedByteOffset,
            ID3D11UnorderedAccessView*        pSrcView);

    void STDMETHODCALLTYPE ClearRenderTargetView(
            ID3D11RenderTargetView*           pRenderTargetView,
      const FLOAT                             ColorRGBA[4]);

    void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(
            ID3D11UnorderedAccessView*        pUnorderedAccessView,
      const UINT                              Values[4]);

    void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(
            ID3D11UnorderedAccessView*        pUnorderedAccessView,
      const FLOAT                             Values[4]);

    void STDMETHODCALLTYPE ClearDepthStencilView(
            ID3D11DepthStencilView*           pDepthStencilView,
            UINT                              ClearFlags,
            FLOAT                             Depth,
            UINT8                             Stencil);

    void STDMETHODCALLTYPE ClearView(
            ID3D11View                        *pView,
      const FLOAT                             Color[4],
      const D3D11_RECT                        *pRect,
            UINT                              NumRects);

    void STDMETHODCALLTYPE GenerateMips(
            ID3D11ShaderResourceView*         pShaderResourceView);

    void STDMETHODCALLTYPE ResolveSubresource(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
            ID3D11Resource*                   pSrcResource,
            UINT                              SrcSubresource,
            DXGI_FORMAT                       Format);

    void STDMETHODCALLTYPE UpdateSubresource(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
      const D3D11_BOX*                        pDstBox,
      const void*                             pSrcData,
            UINT                              SrcRowPitch,
            UINT                              SrcDepthPitch);

    void STDMETHODCALLTYPE UpdateSubresource1(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
      const D3D11_BOX*                        pDstBox,
      const void*                             pSrcData,
            UINT                              SrcRowPitch,
            UINT                              SrcDepthPitch,
            UINT                              CopyFlags);

    void STDMETHODCALLTYPE DrawAuto();

    void STDMETHODCALLTYPE Draw(
            UINT            VertexCount,
            UINT            StartVertexLocation);

    void STDMETHODCALLTYPE DrawIndexed(
            UINT            IndexCount,
            UINT            StartIndexLocation,
            INT             BaseVertexLocation);

    void STDMETHODCALLTYPE DrawInstanced(
            UINT            VertexCountPerInstance,
            UINT            InstanceCount,
            UINT            StartVertexLocation,
            UINT            StartInstanceLocation);

    void STDMETHODCALLTYPE DrawIndexedInstanced(
            UINT            IndexCountPerInstance,
            UINT            InstanceCount,
            UINT            StartIndexLocation,
            INT             BaseVertexLocation,
            UINT            StartInstanceLocation);

    void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(
            ID3D11Buffer*   pBufferForArgs,
            UINT            AlignedByteOffsetForArgs);

    void STDMETHODCALLTYPE DrawInstancedIndirect(
            ID3D11Buffer*   pBufferForArgs,
            UINT            AlignedByteOffsetForArgs);

    void STDMETHODCALLTYPE Dispatch(
            UINT            ThreadGroupCountX,
            UINT            ThreadGroupCountY,
            UINT            ThreadGroupCountZ);

    void STDMETHODCALLTYPE DispatchIndirect(
            ID3D11Buffer*   pBufferForArgs,
            UINT            AlignedByteOffsetForArgs);

    void STDMETHODCALLTYPE IASetInputLayout(
            ID3D11InputLayout*                pInputLayout);

    void STDMETHODCALLTYPE IASetPrimitiveTopology(
            D3D11_PRIMITIVE_TOPOLOGY          Topology);

    void STDMETHODCALLTYPE IASetVertexBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppVertexBuffers,
      const UINT*                             pStrides,
      const UINT*                             pOffsets);

    void STDMETHODCALLTYPE IASetIndexBuffer(
            ID3D11Buffer*                     pIndexBuffer,
            DXGI_FORMAT                       Format,
            UINT                              Offset);

    void STDMETHODCALLTYPE IAGetInputLayout(
            ID3D11InputLayout**               ppInputLayout);

    void STDMETHODCALLTYPE IAGetPrimitiveTopology(
            D3D11_PRIMITIVE_TOPOLOGY*         pTopology);

    void STDMETHODCALLTYPE IAGetVertexBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppVertexBuffers,
            UINT*                             pStrides,
            UINT*                             pOffsets);

    void STDMETHODCALLTYPE IAGetIndexBuffer(
            ID3D11Buffer**                    ppIndexBuffer,
            DXGI_FORMAT*                      pFormat,
            UINT*                             pOffset);

    void STDMETHODCALLTYPE VSSetShader(
            ID3D11VertexShader*               pVertexShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    void STDMETHODCALLTYPE VSSetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

     void STDMETHODCALLTYPE VSSetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    void STDMETHODCALLTYPE VSSetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView* const*  ppShaderResourceViews);

    void STDMETHODCALLTYPE VSSetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void STDMETHODCALLTYPE VSGetShader(
            ID3D11VertexShader**              ppVertexShader,
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    void STDMETHODCALLTYPE VSGetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers);

    void STDMETHODCALLTYPE VSGetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    void STDMETHODCALLTYPE VSGetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    void STDMETHODCALLTYPE VSGetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    void STDMETHODCALLTYPE HSSetShader(
            ID3D11HullShader*                 pHullShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    void STDMETHODCALLTYPE HSSetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

    void STDMETHODCALLTYPE HSSetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    void STDMETHODCALLTYPE HSSetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView* const*  ppShaderResourceViews);

    void STDMETHODCALLTYPE HSSetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void STDMETHODCALLTYPE HSGetShader(
            ID3D11HullShader**                ppHullShader,
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    void STDMETHODCALLTYPE HSGetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers);

     void STDMETHODCALLTYPE HSGetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    void STDMETHODCALLTYPE HSGetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    void STDMETHODCALLTYPE HSGetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    void STDMETHODCALLTYPE DSSetShader(
            ID3D11DomainShader*               pDomainShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    void STDMETHODCALLTYPE DSSetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

    void STDMETHODCALLTYPE DSSetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    void STDMETHODCALLTYPE DSSetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView* const*  ppShaderResourceViews);

    void STDMETHODCALLTYPE DSSetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void STDMETHODCALLTYPE DSGetShader(
            ID3D11DomainShader**              ppDomainShader,
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    void STDMETHODCALLTYPE DSGetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers);

     void STDMETHODCALLTYPE DSGetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    void STDMETHODCALLTYPE DSGetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    void STDMETHODCALLTYPE DSGetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    void STDMETHODCALLTYPE GSSetShader(
            ID3D11GeometryShader*             pShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    void STDMETHODCALLTYPE GSSetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

    void STDMETHODCALLTYPE GSSetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    void STDMETHODCALLTYPE GSSetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView* const*  ppShaderResourceViews);

    void STDMETHODCALLTYPE GSSetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void STDMETHODCALLTYPE GSGetShader(
            ID3D11GeometryShader**            ppGeometryShader,
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    void STDMETHODCALLTYPE GSGetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers);

     void STDMETHODCALLTYPE GSGetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    void STDMETHODCALLTYPE GSGetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    void STDMETHODCALLTYPE GSGetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    void STDMETHODCALLTYPE PSSetShader(
            ID3D11PixelShader*                pPixelShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    void STDMETHODCALLTYPE PSSetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

    void STDMETHODCALLTYPE PSSetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    void STDMETHODCALLTYPE PSSetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView* const*  ppShaderResourceViews);

    void STDMETHODCALLTYPE PSSetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void STDMETHODCALLTYPE PSGetShader(
            ID3D11PixelShader**               ppPixelShader,
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    void STDMETHODCALLTYPE PSGetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers);

    void STDMETHODCALLTYPE PSGetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    void STDMETHODCALLTYPE PSGetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    void STDMETHODCALLTYPE PSGetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    void STDMETHODCALLTYPE CSSetShader(
            ID3D11ComputeShader*              pComputeShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    void STDMETHODCALLTYPE CSSetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

    void STDMETHODCALLTYPE CSSetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    void STDMETHODCALLTYPE CSSetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView* const*  ppShaderResourceViews);

    void STDMETHODCALLTYPE CSSetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void STDMETHODCALLTYPE CSSetUnorderedAccessViews(
            UINT                              StartSlot,
            UINT                              NumUAVs,
            ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
      const UINT*                             pUAVInitialCounts);

    void STDMETHODCALLTYPE CSGetShader(
            ID3D11ComputeShader**             ppComputeShader,
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    void STDMETHODCALLTYPE CSGetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers);

    void STDMETHODCALLTYPE CSGetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    void STDMETHODCALLTYPE CSGetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    void STDMETHODCALLTYPE CSGetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    void STDMETHODCALLTYPE CSGetUnorderedAccessViews(
            UINT                              StartSlot,
            UINT                              NumUAVs,
            ID3D11UnorderedAccessView**       ppUnorderedAccessViews);

    void STDMETHODCALLTYPE OMSetRenderTargets(
            UINT                              NumViews,
            ID3D11RenderTargetView* const*    ppRenderTargetViews,
            ID3D11DepthStencilView*           pDepthStencilView);

    void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(
            UINT                              NumRTVs,
            ID3D11RenderTargetView* const*    ppRenderTargetViews,
            ID3D11DepthStencilView*           pDepthStencilView,
            UINT                              UAVStartSlot,
            UINT                              NumUAVs,
            ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
      const UINT*                             pUAVInitialCounts);

    void STDMETHODCALLTYPE OMSetBlendState(
            ID3D11BlendState*                 pBlendState,
      const FLOAT                             BlendFactor[4],
            UINT                              SampleMask);

    void STDMETHODCALLTYPE OMSetDepthStencilState(
            ID3D11DepthStencilState*          pDepthStencilState,
            UINT                              StencilRef);

    void STDMETHODCALLTYPE OMGetRenderTargets(
            UINT                              NumViews,
            ID3D11RenderTargetView**          ppRenderTargetViews,
            ID3D11DepthStencilView**          ppDepthStencilView);

    void STDMETHODCALLTYPE OMGetRenderTargetsAndUnorderedAccessViews(
            UINT                              NumRTVs,
            ID3D11RenderTargetView**          ppRenderTargetViews,
            ID3D11DepthStencilView**          ppDepthStencilView,
            UINT                              UAVStartSlot,
            UINT                              NumUAVs,
            ID3D11UnorderedAccessView**       ppUnorderedAccessViews);

    void STDMETHODCALLTYPE OMGetBlendState(
            ID3D11BlendState**                ppBlendState,
            FLOAT                             BlendFactor[4],
            UINT*                             pSampleMask);

    void STDMETHODCALLTYPE OMGetDepthStencilState(
            ID3D11DepthStencilState**         ppDepthStencilState,
            UINT*                             pStencilRef);

    void STDMETHODCALLTYPE RSSetState(
            ID3D11RasterizerState*            pRasterizerState);

    void STDMETHODCALLTYPE RSSetViewports(
            UINT                              NumViewports,
      const D3D11_VIEWPORT*                   pViewports);

    void STDMETHODCALLTYPE RSSetScissorRects(
            UINT                              NumRects,
      const D3D11_RECT*                       pRects);

    void STDMETHODCALLTYPE RSGetState(
            ID3D11RasterizerState**           ppRasterizerState);

    void STDMETHODCALLTYPE RSGetViewports(
            UINT*                             pNumViewports,
            D3D11_VIEWPORT*                   pViewports);

    void STDMETHODCALLTYPE RSGetScissorRects(
            UINT*                             pNumRects,
            D3D11_RECT*                       pRects);

    void STDMETHODCALLTYPE SOSetTargets(
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppSOTargets,
      const UINT*                             pOffsets);

    void STDMETHODCALLTYPE SOGetTargets(
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppSOTargets);

    void STDMETHODCALLTYPE SOGetTargetsWithOffsets(
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppSOTargets,
            UINT*                             pOffsets);

    void STDMETHODCALLTYPE SetPredication(
            ID3D11Predicate*                  pPredicate,
            BOOL                              PredicateValue);

    void STDMETHODCALLTYPE GetPredication(
            ID3D11Predicate**                 ppPredicate,
            BOOL*                             pPredicateValue);

    void STDMETHODCALLTYPE SetResourceMinLOD(
            ID3D11Resource*                   pResource,
            FLOAT                             MinLOD);

    FLOAT STDMETHODCALLTYPE GetResourceMinLOD(
            ID3D11Resource*                   pResource);

    void STDMETHODCALLTYPE CopyTiles(
            ID3D11Resource*                   pTiledResource,
      const D3D11_TILED_RESOURCE_COORDINATE*  pTileRegionStartCoordinate,
      const D3D11_TILE_REGION_SIZE*           pTileRegionSize,
            ID3D11Buffer*                     pBuffer,
            UINT64                            BufferStartOffsetInBytes,
            UINT                              Flags);

    HRESULT STDMETHODCALLTYPE CopyTileMappings(
            ID3D11Resource*                   pDestTiledResource,
      const D3D11_TILED_RESOURCE_COORDINATE*  pDestRegionCoordinate,
            ID3D11Resource*                   pSourceTiledResource,
      const D3D11_TILED_RESOURCE_COORDINATE*  pSourceRegionCoordinate,
      const D3D11_TILE_REGION_SIZE*           pTileRegionSize,
            UINT                              Flags);

    HRESULT STDMETHODCALLTYPE ResizeTilePool(
            ID3D11Buffer*                     pTilePool,
            UINT64                            NewSizeInBytes);

    void STDMETHODCALLTYPE TiledResourceBarrier(
            ID3D11DeviceChild*                pTiledResourceOrViewAccessBeforeBarrier,
            ID3D11DeviceChild*                pTiledResourceOrViewAccessAfterBarrier);

    HRESULT STDMETHODCALLTYPE UpdateTileMappings(
            ID3D11Resource*                   pTiledResource,
            UINT                              NumRegions,
      const D3D11_TILED_RESOURCE_COORDINATE*  pRegionCoordinates,
      const D3D11_TILE_REGION_SIZE*           pRegionSizes,
            ID3D11Buffer*                     pTilePool,
            UINT                              NumRanges,
      const UINT*                             pRangeFlags,
      const UINT*                             pRangeTileOffsets,
      const UINT*                             pRangeTileCounts,
            UINT                              Flags);

    void STDMETHODCALLTYPE UpdateTiles(
            ID3D11Resource*                   pDestTiledResource,
      const D3D11_TILED_RESOURCE_COORDINATE*  pDestTileRegionStartCoordinate,
      const D3D11_TILE_REGION_SIZE*           pDestTileRegionSize,
      const void*                             pSourceTileData,
            UINT                              Flags);

    BOOL STDMETHODCALLTYPE IsAnnotationEnabled();

    void STDMETHODCALLTYPE SetMarkerInt(
            LPCWSTR                           pLabel,
            INT                               Data);

    void STDMETHODCALLTYPE BeginEventInt(
            LPCWSTR                           pLabel,
            INT                               Data);

    void STDMETHODCALLTYPE EndEvent();

    void STDMETHODCALLTYPE GetHardwareProtectionState(
            BOOL*                             pHwProtectionEnable);

    void STDMETHODCALLTYPE SetHardwareProtectionState(
            BOOL                              HwProtectionEnable);

    void STDMETHODCALLTYPE TransitionSurfaceLayout(
            IDXGIVkInteropSurface*    pSurface,
      const VkImageSubresourceRange*  pSubresources,
            VkImageLayout             OldLayout,
            VkImageLayout             NewLayout);

  protected:

    D3D11DeviceContextExt<ContextType>        m_contextExt;
    D3D11UserDefinedAnnotation<ContextType>   m_annotation;

    Rc<DxvkDevice>              m_device;

    D3D11ContextState           m_state;
    UINT                        m_flags;

    DxvkStagingBuffer           m_staging;

    D3D11CmdType                m_csDataType = D3D11CmdType::None;

    DxvkCsChunkFlags            m_csFlags;
    DxvkCsChunkRef              m_csChunk;
    DxvkCsDataBlock*            m_csData = nullptr;

    uint64_t                    m_estimatedCost = 0u;

    DxvkLocalAllocationCache    m_allocationCache;

    D3D11ShaderStageState<Rc<DxvkBuffer>> m_instanceData;

    /// Stereo parameters as last pushed to the shared push data
    /// block (D3D11StereoPushData): the option values from the
    /// constructor, then whatever SetStereoParams pushed. Captured
    /// by a per-eye geometry replay, which restores them after its
    /// mono passes. A deferred context only ever holds the option
    /// values, since SetStereoParams reaches the immediate context.
    D3D11StereoPushData         m_stereoParams = { };

    /// The stereo parameters the previous frame drew with (immediate
    /// context, RotateStereoPrevParams once per Present): option A shears
    /// the view buffers' previous-frame matrices with them.
    D3D11StereoPushData         m_stereoPrevParams = { };

    /// Scene depth tracking for the frame being recorded, and the
    /// pick of the previous completed frame (immediate context only)
    D3D11SceneDepthState        m_sceneDepth;
    D3D11SceneDepthPick         m_sceneDepthPick;

    /// Stickiness of the pick: a candidate has to beat the current
    /// pick 2x for 3 consecutive frames before it replaces it
    DxvkImage*                  m_sceneDepthChallenger = nullptr;
    uint32_t                    m_sceneDepthChallengerFrames = 0u;

    // Diagnostic, DXVK_STEREO_LAYER_LOG=1: the order of depth clears,
    // camera uploads and draws of one frame, logged every few seconds.
    // It shows whether a frame is drawn by more than one camera.
    bool                        m_stereoLayerLog = false;
    std::string                 m_stereoLayerLine;
    uint32_t                    m_stereoLayerDraws[5] = { };
    // Layer of the frame: the number of scene depth clears so far that
    // had depth-tested draws before them
    uint32_t                    m_stereoLayer = 0u;
    uint32_t                    m_stereoLayerDrawsSince = 0u;
    int32_t                     m_stereoLayerMuted = -1;
    // Draws of the frame by eye-offset path: clip-space shift, view
    // buffer corrected to the depth value, view buffer alone, and of
    // all those the background draws
    uint32_t                    m_stereoLayerPaths[6] = { };

    // The draw being recorded is a background draw: depth-tested, not
    // writing, into the scene depth while nothing has written to it
    // since the clear that started its last pass of the frame
    bool                        m_stereoDrawBackground = false;
    // The draw being recorded is an overlay draw: depth-tested, not
    // writing, in a pass over a depth buffer that nothing writes to,
    // issued after the scene depth was drawn
    bool                        m_stereoDrawOverlay = false;
    // The picked scene depth was drawn into this frame already
    bool                        m_stereoPickDrawn = false;
    // The draw being recorded submits the far depth value for every
    // pixel: its viewport's depth range is the scene depth's clear value
    bool                        m_stereoDrawInfinity = false;
    // The draw being recorded is in the scene pass with the depth test
    // passing always and no depth write: 1 = its colour is masked by what
    // the scene left (destination alpha, or it reads a depth texture),
    // 2 = nothing masks it; 0 = not such a draw
    uint32_t                    m_stereoDrawUntested = 0u;
    // Layer log: one frame in 240 prints every non-writing draw of a
    // tracked depth buffer with its state and the eye offset path
    bool                        m_stereoLayerDetail = false;
    std::string                 m_stereoLayerNote;
    // Diagnostic, DXVK_STEREO_LAYER_MUTE=clip: additive, depth-tested,
    // non-writing scene draws without stencil take the clip shift
    // instead of their sheared view buffer
    bool                        m_stereoDiagClipDraw = false;

    // Meshes seen with their origin at the camera position, by vertex
    // shader and vertex buffer: the matrices of the first sight, and what
    // the camera's turning has shown since (0 = nothing yet, 1 = fixed in
    // the world: a sky, 2 = fixed in the view)
    struct StereoCentredMesh {
      const void* vs      = nullptr;
      const void* vb      = nullptr;
      float       refM[9] = { };
      float       refV[9] = { };
      uint32_t    state   = 0u;
    };

    std::array<StereoCentredMesh, 16>  m_stereoCentred = { };
    uint32_t                           m_stereoCentredCount = 0u;

    bool StereoCentredIsSky(
      const D3D11StereoObjectTag&       Tag,
            float*                      Deltas);
    // Diagnostic, DXVK_STEREO_LAYER_MUTE=bits: once the frame holds its
    // full set of eye-offset draws, step n draws every such draw whose
    // index in the frame has bit n set without an eye offset
    uint32_t                    m_stereoGeoIndex = 0u;
    uint32_t                    m_stereoGeoCount = 0u;
    int32_t                     m_stereoDiagBit = -1;
    int32_t                     m_stereoDiagVsStep = -1;
    int32_t                     m_stereoDiagBitStep = -2;
    uint64_t                    m_stereoDiagBitStart = 0u;
    uint32_t                    m_stereoLayerLastKind = ~0u;
    // Diagnostic, DXVK_STEREO_LAYER_MUTE=funcs: non-writing draws of the
    // scene pass with this depth function are treated as background
    // draws, and no other draw is; -1 = off
    int32_t                     m_stereoDiagFunc = -1;
    // Diagnostic, DXVK_STEREO_LAYER_MUTE=runs (with the layer log): the
    // n-th run of non-writing draws of the frame is drawn without an eye
    // offset; -1 = off
    int32_t                     m_stereoDiagRun = -1;
    int32_t                     m_stereoLayerRun = -1;
    uint32_t                    m_stereoLayerFrame = 0u;
    uint32_t                    m_stereoLayerCamera = 0u;

    void StereoLayerEvent(
      const std::string&                      Event);

    DxvkCsChunkRef AllocCsChunk();
    
    DxvkBufferSlice AllocStagingBuffer(
            VkDeviceSize                      Size);

    void ApplyDirtyConstantBuffers(
            D3D11ShaderType                   Stage,
      const D3D11BindingMask&                 BoundMask,
            D3D11BindingMask&                 DirtyMask);

    void ApplyDirtySamplers(
            D3D11ShaderType                   Stage,
      const D3D11BindingMask&                 BoundMask,
            D3D11BindingMask&                 DirtyMask);

    void ApplyDirtyShaderResources(
            D3D11ShaderType                   Stage,
      const D3D11BindingMask&                 BoundMask,
            D3D11BindingMask&                 DirtyMask);

    void ApplyDirtyUnorderedAccessViews(
            D3D11ShaderType                   Stage,
      const D3D11BindingMask&                 BoundMask,
            D3D11BindingMask&                 DirtyMask);

    void ApplyDirtyGraphicsBindings();

    void ApplyDirtyComputeBindings();

    void ApplyInputLayout();
    
    void ApplyPrimitiveTopology();
    
    void ApplyBlendState();
    
    void ApplyBlendFactor();
    
    void ApplyDepthStencilState();
    
    void ApplyStencilRef();
    
    void ApplyRasterizerState();
    
    void ApplyRasterizerSampleCount();

    void ApplyViewportState();

    void BatchDraw(
      const VkDrawIndirectCommand&            draw);

    void BatchDrawIndexed(
      const VkDrawIndexedIndirectCommand&     draw);

    template<D3D11ShaderType ShaderStage>
    void BindShader(
      const D3D11CommonShader*                pShaderModule);

    void BindStereoShiftStage();

    void ResolveSceneDepthBinding();

    void TrackSceneDepthClear(
            D3D11DepthStencilView*            pView,
            float                             Depth);

    /**
     * \brief Counts a draw for the scene depth pick
     *
     * Called once per D3D11 draw. Zero cost unless a stereo-tagged
     * DSV is bound: then a depth-tested draw (depth enabled, or the
     * default depth-stencil state) increments the bound texture's
     * counters, with the depth function as Z convention evidence.
     */
    /**
     * \brief Whether the scene masks the colour of the current draw
     *
     * True when the blend state weighs the draw's colour with the
     * destination alpha, or when the pixel shader has a depth texture
     * bound: both are masks only the scene pass before it can have made.
     */
    bool StereoDrawMaskedByScene(std::string* what) {
      bool masked = false;
      auto cbState = m_state.om.cbState.ptr();

      if (cbState) {
        const auto& rt = cbState->Desc().RenderTarget[0];

        auto usesDstAlpha = [] (D3D11_BLEND f) {
          return f == D3D11_BLEND_DEST_ALPHA
              || f == D3D11_BLEND_INV_DEST_ALPHA
              || f == D3D11_BLEND_SRC_ALPHA_SAT;
        };

        if (rt.BlendEnable && (usesDstAlpha(rt.SrcBlend) || usesDstAlpha(rt.DestBlend)))
          masked = true;

        if (what) {
          *what = str::format("blend ", rt.BlendEnable ? 1 : 0,
            " c ", uint32_t(rt.SrcBlend), "/", uint32_t(rt.DestBlend), "/", uint32_t(rt.BlendOp),
            " a ", uint32_t(rt.SrcBlendAlpha), "/", uint32_t(rt.DestBlendAlpha), "/", uint32_t(rt.BlendOpAlpha),
            " mask ", uint32_t(rt.RenderTargetWriteMask));
        }
      } else if (what) {
        *what = "blend default";
      }

      const auto& srvs = m_state.srv[D3D11ShaderType::ePixel];

      for (uint32_t i = 0; i < srvs.maxCount; i++) {
        auto view = srvs.views[i].ptr();

        if (!view)
          continue;

        bool depth = view->GetViewInfo().BindFlags & D3D11_BIND_DEPTH_STENCIL;
        masked |= depth;

        if (what) {
          D3D11_SHADER_RESOURCE_VIEW_DESC1 desc = { };
          view->GetDesc1(&desc);
          *what += str::format(" srv", i, ":f", uint32_t(desc.Format),
            "/b", view->GetViewInfo().BindFlags, depth ? "(depth)" : "");
        }
      }

      return masked;
    }

    void TrackSceneDepthDraw() {
      if constexpr (!IsDeferred) {
        m_stereoDrawBackground = false;
        m_stereoDrawOverlay = false;
        m_stereoDrawInfinity = false;
        m_stereoDrawUntested = 0u;

        if (unlikely(m_stereoLayerDetail))
          m_stereoLayerNote.clear();

        m_stereoDiagClipDraw = false;

        if (unlikely(m_stereoLayerLog)) {
          auto dsState = m_state.om.dsState.ptr();
          bool tracked = m_sceneDepth.current >= 0
            && m_state.om.dsv.ptr() == m_sceneDepth.currentDsv;
          bool tested = !dsState || dsState->Desc().DepthEnable;
          bool writes = !dsState || dsState->Desc().DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
          auto cbState = m_state.om.cbState.ptr();
          bool blend = cbState && cbState->Desc().RenderTarget[0].BlendEnable;
          uint32_t kind = tracked ? (tested ? (writes ? 0u : 3u) : 1u) : 2u;

          // A new run of draws of another kind: the line keeps their order
          if (kind != m_stereoLayerLastKind) {
            std::string what;

            if (kind == 3u && dsState) {
              // State that decides the depth a non-writing run submits
              const D3D11_VIEWPORT& vp = m_state.rs.viewports[0];
              auto rsState = m_state.rs.state.ptr();

              m_stereoLayerRun += 1;

              what = str::format("run", m_stereoLayerRun, " func", uint32_t(dsState->Desc().DepthFunc),
                " stencil ", dsState->Desc().StencilEnable ? 1 : 0,
                "/", uint32_t(dsState->Desc().FrontFace.StencilFunc), "/", m_state.om.stencilRef,
                " range ", vp.MinDepth, "..", vp.MaxDepth,
                rsState ? str::format(" bias ", rsState->Desc().DepthBias,
                  "/", rsState->Desc().SlopeScaledDepthBias,
                  " clip ", rsState->Desc().DepthClipEnable ? 1 : 0) : std::string());
            }

            StereoLayerEvent(what);
            m_stereoLayerLastKind = kind;
          }

          m_stereoLayerDraws[kind] += 1u;
          m_stereoLayerDraws[4] += tracked && tested && !writes && blend ? 1u : 0u;
        }

        if (likely(m_sceneDepth.current < 0))
          return;

        if (unlikely(m_state.om.dsv.ptr() != m_sceneDepth.currentDsv))
          return;

        auto& entry = m_sceneDepth.entries[m_sceneDepth.current];
        auto dsState = m_state.om.dsState.ptr();

        if (!dsState || dsState->Desc().DepthEnable) {
          m_stereoLayerDrawsSince += 1u;

          // A draw that tests but does not write, while the depth buffer
          // is still as its clear left it, is covered by everything drawn
          // after it. Only in the last pass over the scene depth of the
          // frame, which is the one whose depth the estimator measures.
          bool isPick = entry.image.ptr() == m_sceneDepthPick.image.ptr();

          // A viewport whose depth range is one value, the one the depth
          // buffer is cleared to, submits the far plane for every pixel
          // whatever the vertices say: the game declares the draw
          // infinitely far (a sky drawn as a small shell round the camera)
          if (m_state.rs.numViewports != 0u && entry.clearSeen) {
            const D3D11_VIEWPORT& vp = m_state.rs.viewports[0];

            m_stereoDrawInfinity = vp.MinDepth == vp.MaxDepth
              && vp.MinDepth == entry.clearValue;
          }

          if (!dsState || dsState->Desc().DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO) {
            entry.writtenSinceClear = true;
            entry.writes += 1u;
          } else if (isPick) {
            m_stereoDrawBackground = !entry.writtenSinceClear
              && entry.clears != 0u
              && entry.clears == entry.clearsPrev;

            // The depth test passes always and nothing is written: the
            // depth buffer does not place this draw. What hides it behind
            // the scene, if anything, is a mask the scene produced.
            if (dsState->Desc().DepthFunc == D3D11_COMPARISON_ALWAYS) {
              m_stereoDrawUntested = StereoDrawMaskedByScene(nullptr) ? 1u : 2u;
            }
          } else if (m_sceneDepthPick.image != nullptr
                  && entry.clears != 0u
                  && !entry.writes
                  && !entry.writesPrev) {
            // A pass over a depth buffer that nothing writes to: its depth
            // test compares with the clear value alone, so it orders
            // nothing. Before the scene it is a background, after the
            // scene an overlay.
            m_stereoDrawBackground = !m_stereoPickDrawn;
            m_stereoDrawOverlay = m_stereoPickDrawn;
          }

          if (unlikely(m_stereoLayerDetail) && dsState
           && dsState->Desc().DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) {
            std::string what;
            bool masked = StereoDrawMaskedByScene(&what);
            const D3D11_VIEWPORT& vp = m_state.rs.viewports[0];

            m_stereoLayerNote = str::format("run", m_stereoLayerRun, isPick ? " scene" : " other",
              " func", uint32_t(dsState->Desc().DepthFunc),
              " stencil ", dsState->Desc().StencilEnable ? 1 : 0,
              "/", uint32_t(dsState->Desc().FrontFace.StencilFunc), "/", m_state.om.stencilRef,
              " range ", vp.MinDepth, "..", vp.MaxDepth, " ", what, masked ? " [mask]" : "");
          }

          if (unlikely(m_stereoLayerLog) && isPick && dsState
           && dsState->Desc().DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO
           && dsState->Desc().DepthFunc != D3D11_COMPARISON_ALWAYS
           && !dsState->Desc().StencilEnable) {
            auto cb = m_state.om.cbState.ptr();

            m_stereoDiagClipDraw = cb
              && cb->Desc().RenderTarget[0].BlendEnable
              && cb->Desc().RenderTarget[0].SrcBlend == D3D11_BLEND_ONE
              && cb->Desc().RenderTarget[0].DestBlend == D3D11_BLEND_ONE;
          }

          if (unlikely(m_stereoDiagRun >= 0)) {
            m_stereoDrawOverlay = dsState
              && dsState->Desc().DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO
              && m_stereoLayerRun == m_stereoDiagRun;
          }

          if (unlikely(m_stereoDiagFunc >= 0)) {
            m_stereoDrawOverlay = false;
            m_stereoDrawBackground = isPick && dsState
              && dsState->Desc().DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO
              && int32_t(dsState->Desc().DepthFunc) == m_stereoDiagFunc;
          }

          m_stereoPickDrawn |= isPick;
        }

        if (!dsState) {
          // Default state: depth enabled, LESS
          entry.depthTestedDraws += 1u;
          entry.lessDraws += 1u;
          return;
        }

        if (!dsState->Desc().DepthEnable)
          return;

        entry.depthTestedDraws += 1u;

        switch (dsState->Desc().DepthFunc) {
          case D3D11_COMPARISON_GREATER:
          case D3D11_COMPARISON_GREATER_EQUAL:
            entry.greaterDraws += 1u;
            break;

          case D3D11_COMPARISON_LESS:
          case D3D11_COMPARISON_LESS_EQUAL:
            entry.lessDraws += 1u;
            break;

          default:
            break;
        }
      }
    }

    void BindFramebuffer();

    bool IsStereoReplayEnabled() const;

    bool GetStereoDrawReplayState(
            D3D11StereoReplayState&           State,
            uint32_t                          ElementCount);

    bool GetStereoDispatchReplayState(
            D3D11StereoReplayState&           State);

    void AddStereoReplayShaderResources(
            D3D11StereoReplayState&           State,
            D3D11ShaderType                   Stage);

    void AddStereoReplayUnorderedAccessViews(
            D3D11StereoReplayState&           State,
            D3D11ShaderType                   Stage);

    void AddStereoReplayConstantBuffers(
            D3D11StereoReplayState&           State,
            D3D11ShaderType                   Stage);

    void BindDrawBuffers(
            D3D11Buffer*                      pBufferForArgs,
            D3D11Buffer*                      pBufferForCount);

    void BindVertexBuffer(
            UINT                              Slot,
            D3D11Buffer*                      pBuffer,
            UINT                              Offset,
            UINT                              Stride);

    void BindVertexBufferRange(
            UINT                              Slot,
            D3D11Buffer*                      pBuffer,
            UINT                              Offset,
            UINT                              Stride);

    void BindIndexBuffer(
            D3D11Buffer*                      pBuffer,
            UINT                              Offset,
            DXGI_FORMAT                       Format);

    void BindIndexBufferRange(
            D3D11Buffer*                      pBuffer,
            UINT                              Offset,
            DXGI_FORMAT                       Format);

    void BindXfbBuffer(
            UINT                              Slot,
            D3D11Buffer*                      pBuffer,
            UINT                              Offset);

    void BindConstantBuffer(
            D3D11ShaderType                   ShaderStage,
            UINT                              Slot,
            D3D11Buffer*                      pBuffer,
            UINT                              Offset,
            UINT                              Length);

    void BindConstantBufferRange(
            D3D11ShaderType                   ShaderStage,
            UINT                              Slot,
            UINT                              Offset,
            UINT                              Length);

    void BindSampler(
            D3D11ShaderType                   ShaderStage,
            UINT                              Slot,
            D3D11SamplerState*                pSampler);

    void BindShaderResource(
            D3D11ShaderType                   ShaderStage,
            UINT                              Slot,
            D3D11ShaderResourceView*          pResource);

    void BindUnorderedAccessView(
            D3D11ShaderType                   ShaderStage,
            UINT                              Slot,
            D3D11UnorderedAccessView*         pUav);

    void ClearImageView(
            Rc<DxvkImageView>                 View,
      const FLOAT                             Color[4],
      const D3D11_RECT*                       pRects,
            UINT                              NumRects);

    void ClearBufferView(
            Rc<DxvkBufferView>                View,
      const FLOAT                             Color[4],
      const D3D11_RECT*                       pRects,
            UINT                              NumRects);

    VkClearValue ConvertColorValue(
      const FLOAT                             Color[4],
      const DxvkFormatInfo*                   pFormatInfo);

    VkRect2D ConvertRect(
            D3D11_RECT                        Rect,
            VkExtent2D                        Extent);

    void CopyBuffer(
            D3D11Buffer*                      pDstBuffer,
            VkDeviceSize                      DstOffset,
            D3D11Buffer*                      pSrcBuffer,
            VkDeviceSize                      SrcOffset,
            VkDeviceSize                      ByteCount);

    void CopyImage(
            D3D11CommonTexture*               pDstTexture,
      const VkImageSubresourceLayers*         pDstLayers,
            VkOffset3D                        DstOffset,
            D3D11CommonTexture*               pSrcTexture,
      const VkImageSubresourceLayers*         pSrcLayers,
            VkOffset3D                        SrcOffset,
            VkExtent3D                        SrcExtent);

    void CopyTiledResourceData(
            ID3D11Resource*                   pResource,
      const D3D11_TILED_RESOURCE_COORDINATE*  pRegionCoordinate,
      const D3D11_TILE_REGION_SIZE*           pRegionSize,
            DxvkBufferSlice                   BufferSlice,
            UINT                              Flags);

    template<typename T>
    bool DirtyBindingGeneric(
            D3D11ShaderType                   ShaderStage,
            T                                 BoundMask,
            T&                                DirtyMask,
            T                                 DirtyBit,
            bool                              IsNull);

    bool DirtyConstantBuffer(
            D3D11ShaderType                   ShaderStage,
            uint32_t                          Slot,
            bool                              IsNull);

    bool DirtySampler(
            D3D11ShaderType                   ShaderStage,
            uint32_t                          Slot,
            bool                              IsNull);

    bool DirtyShaderResource(
            D3D11ShaderType                   ShaderStage,
            uint32_t                          Slot,
            bool                              IsNull);

    bool DirtyComputeUnorderedAccessView(
            uint32_t                          Slot,
            bool                              IsNull);

    bool DirtyGraphicsUnorderedAccessView(
            uint32_t                          Slot);

    void DiscardBuffer(
            ID3D11Resource*                   pResource);

    void DiscardTexture(
            ID3D11Resource*                   pResource,
            UINT                              Subresource);

    template<D3D11ShaderType ShaderStage>
    void GetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer**                    ppConstantBuffers,
            UINT*                             pFirstConstant,
            UINT*                             pNumConstants);

    template<D3D11ShaderType ShaderStage>
    void GetShaderResources(
            UINT                              StartSlot,
            UINT                              NumViews,
            ID3D11ShaderResourceView**        ppShaderResourceViews);

    template<D3D11ShaderType ShaderStage>
    void GetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState**              ppSamplers);

    DxvkGlobalPipelineBarrier GetTiledResourceDependency(
            ID3D11DeviceChild*                pObject);

    D3D11MaxUsedBindings GetMaxUsedBindings();

    bool HasDirtyComputeBindings();

    bool HasDirtyGraphicsBindings();

    void ResetCommandListState();

    void ResetContextState();

    void ResetDirtyTracking();

    void ResetStagingBuffer();

    template<D3D11ShaderType ShaderStage, typename T>
    void ResolveSrvHazards(
            T*                                pView);

    template<typename T>
    void ResolveCsSrvHazards(
            T*                                pView);

    template<typename T>
    void ResolveOmSrvHazards(
            T*                                pView);

    bool ResolveOmRtvHazards(
            D3D11UnorderedAccessView*         pView);

    void ResolveOmUavHazards(
            D3D11RenderTargetView*            pView);

    void RestoreCommandListState();
    
    void RestoreConstantBuffers(
            D3D11ShaderType                   Stage);
    
    void RestoreSamplers(
            D3D11ShaderType                   Stage);

    void RestoreShaderResources(
            D3D11ShaderType                   Stage);

    void RestoreUnorderedAccessViews(
            D3D11ShaderType                   Stage);

    template<D3D11ShaderType ShaderStage>
    void SetConstantBuffers(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers);

    template<D3D11ShaderType ShaderStage>
    void SetConstantBuffers1(
            UINT                              StartSlot,
            UINT                              NumBuffers,
            ID3D11Buffer* const*              ppConstantBuffers,
      const UINT*                             pFirstConstant,
      const UINT*                             pNumConstants);

    template<D3D11ShaderType ShaderStage>
    void SetShaderResources(
            UINT                              StartSlot,
            UINT                              NumResources,
            ID3D11ShaderResourceView* const*  ppResources);

    template<D3D11ShaderType ShaderStage>
    void SetSamplers(
            UINT                              StartSlot,
            UINT                              NumSamplers,
            ID3D11SamplerState* const*        ppSamplers);

    void SetRenderTargetsAndUnorderedAccessViews(
            UINT                              NumRTVs,
            ID3D11RenderTargetView* const*    ppRenderTargetViews,
            ID3D11DepthStencilView*           pDepthStencilView,
            UINT                              UAVStartSlot,
            UINT                              NumUAVs,
            ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
      const UINT*                             pUAVInitialCounts);

    void SetDrawBuffers(
            ID3D11Buffer*                     pBufferForArgs,
            ID3D11Buffer*                     pBufferForCount);

    void SyncImage(
      const Rc<DxvkImage>&                    DstImage,
      const VkImageSubresourceLayers&         DstLayers,
      const Rc<DxvkImage>&                    SrcImage,
      const VkImageSubresourceLayers&         SrcLayers);

    bool TestRtvUavHazards(
            UINT                              NumRTVs,
            ID3D11RenderTargetView* const*    ppRTVs,
            UINT                              NumUAVs,
            ID3D11UnorderedAccessView* const* ppUAVs);

    template<D3D11ShaderType ShaderStage>
    bool TestSrvHazards(
            D3D11ShaderResourceView*          pView);

    void TrackResourceSequenceNumber(
            ID3D11Resource*                   pResource);

    void UpdateBuffer(
            D3D11Buffer*                      pDstBuffer,
            UINT                              Offset,
            UINT                              Length,
      const void*                             pSrcData);

    void UpdateTexture(
            D3D11CommonTexture*               pDstTexture,
            UINT                              DstSubresource,
      const D3D11_BOX*                        pDstBox,
      const void*                             pSrcData,
            UINT                              SrcRowPitch,
            UINT                              SrcDepthPitch);

    void UpdateImage(
            D3D11CommonTexture*               pDstTexture,
      const VkImageSubresource*               pDstSubresource,
            VkOffset3D                        DstOffset,
            VkExtent3D                        DstExtent,
            DxvkBufferSlice                   StagingBuffer);

    void UpdateResource(
            ID3D11Resource*                   pDstResource,
            UINT                              DstSubresource,
      const D3D11_BOX*                        pDstBox,
      const void*                             pSrcData,
            UINT                              SrcRowPitch,
            UINT                              SrcDepthPitch,
            UINT                              CopyFlags);

    void UpdateUnorderedAccessViewCounter(
            D3D11UnorderedAccessView*         pUav,
            uint32_t                          CounterValue);

    bool ValidateRenderTargets(
            UINT                              NumViews,
            ID3D11RenderTargetView* const*    ppRenderTargetViews,
            ID3D11DepthStencilView*           pDepthStencilView);

    template<D3D11ShaderType ShaderStage>
    void SetClassInstances(
      const D3D11CommonShader*                pShader,
            ID3D11ClassInstance* const*       ppClassInstances,
            UINT                              NumClassInstances);

    template<D3D11ShaderType ShaderStage>
    void GetClassInstances(
            ID3D11ClassInstance**             ppClassInstances,
            UINT*                             pNumClassInstances);

    Rc<DxvkBuffer> AllocInstanceDataBuffer(
            D3D11ShaderType                   ShaderStage);

    force_inline void AddCost(uint64_t Value) {
      m_estimatedCost += Value;
    }

    static DxvkInputAssemblyState InitDefaultPrimitiveTopology();

    static DxvkRasterizerState InitDefaultRasterizerState();

    static DxvkDepthStencilState InitDefaultDepthStencilState();

    static DxvkMultisampleState InitDefaultMultisampleState(
            UINT                              SampleMask);

    static DxvkLogicOpState InitDefaultLogicOpState();

    static DxvkBlendMode InitDefaultBlendState();

    template<bool AllowFlush = true, typename Cmd>
    void EmitCs(Cmd&& command) {
      if (unlikely(m_csDataType != D3D11CmdType::None)) {
        m_csData = nullptr;
        m_csDataType = D3D11CmdType::None;
      }

      if (unlikely(!m_csChunk->push(command))) {
        GetTypedContext()->EmitCsChunk(std::move(m_csChunk));
        m_csChunk = AllocCsChunk();

        if constexpr (!IsDeferred && AllowFlush)
          GetTypedContext()->ConsiderFlush(GpuFlushType::ImplicitWeakHint);

        m_csChunk->push(command);
      }
    }

    template<typename M, bool AllowFlush = true, typename Cmd>
    void EmitCsCmd(D3D11CmdType type, size_t count, Cmd&& command) {
      m_csDataType = type;
      m_csData = m_csChunk->pushCmd<M, Cmd>(command, count);

      if (unlikely(!m_csData)) {
        GetTypedContext()->EmitCsChunk(std::move(m_csChunk));
        m_csChunk = AllocCsChunk();

        if constexpr (!IsDeferred && AllowFlush)
          GetTypedContext()->ConsiderFlush(GpuFlushType::ImplicitWeakHint);

        // We must record this command after the potential
        // flush since the caller may still access the data
        m_csData = m_csChunk->pushCmd<M, Cmd>(command, count);
      }
    }

    void FlushCsChunk() {
      if (likely(!m_csChunk->empty())) {
        m_csData = nullptr;
        m_csDataType = D3D11CmdType::None;

        GetTypedContext()->EmitCsChunk(std::move(m_csChunk));
        m_csChunk = AllocCsChunk();
      }
    }

    template<typename Cmd>
    void EmitStereoReplay(D3D11StereoReplayState&& state, Cmd&& command) {
      // One CS command for both eyes. Going through EmitCs also ends
      // any draw batch in progress, so a replayed draw is never merged
      // into a multi-draw. Captures are only ever copied from, never
      // moved, since a deferred command list may execute repeatedly.
      EmitCs([
        cState   = std::move(state),
        cCommand = std::move(command)
      ] (DxvkContext* ctx) {
        for (uint32_t eye = 0u; eye < 2u; eye++) {
          cState.bind(ctx, eye);
          cCommand(ctx);
        }

        cState.restore(ctx);
      });
    }

    // d3d11.sbsUiSplit: size of the last back buffer bound as render target 0
    UINT m_sbsBackWidth = 0u, m_sbsBackHeight = 0u;

    static bool SbsUiDiagOn() {
      static const bool on = env::getEnvVar("DXVK_SBS_UI_DIAG") == "1";
      return on;
    }

    // Diagnostic counters (DXVK_SBS_UI_DIAG=1): which path each draw
    // that crosses the centre of a wide target takes. One set shared by
    // every context and not locked: contexts recording on several threads
    // can race on it. Diagnostic only, off unless the variable is set.
    struct SbsUiDiag {
      uint64_t draws = 0u, crossBack = 0u, split = 0u, screenCopy = 0u, crossOther = 0u, crossBackShaped = 0u, offscreenSplit = 0u, offscreenOpaque = 0u;
      UINT otherW = 0u, otherH = 0u, copyW = 0u, copyH = 0u, backW = 0u, backH = 0u;
    };

    void SbsUiDiagNote(int kind, UINT w = 0u, UINT h = 0u) {
      if (likely(!SbsUiDiagOn()))
        return;
      static SbsUiDiag d;
      d.draws++;
      if (kind == 1) { d.crossBack++; d.backW = w; d.backH = h; }
      if (kind == 2) d.split++;
      if (kind == 3) { d.screenCopy++; d.copyW = w; d.copyH = h; }
      if (kind == 4) { d.crossOther++; d.otherW = w; d.otherH = h; }
      if (kind == 5) { d.crossOther++; d.crossBackShaped++; }
      if (kind == 6) d.offscreenSplit++;
      if (kind == 7) d.offscreenOpaque++;
      if (d.draws >= 20000u) {
        Logger::info(str::format("D3D11: sbsUiSplit diag: ", d.draws, " draws; crossing the centre of the back buffer ", d.crossBack,
          " (", d.backW, "x", d.backH, "), split ", d.split, ", kept whole as a screen copy ", d.screenCopy,
          " (slot 0 ", d.copyW, "x", d.copyH, "); crossing the centre of another target ", d.crossOther,
          " (last ", d.otherW, "x", d.otherH, "), of them the back buffer's size ", d.crossBackShaped,
          "; offscreen: split ", d.offscreenSplit, ", kept whole as opaque ", d.offscreenOpaque));
        d = SbsUiDiag();
      }
    }

    // d3d11.sbsUiSplit: the game draws its own side-by-side pair into the
    // back buffer. A back buffer draw whose viewport crosses the centre
    // line is 2D content drawn once over both eyes: draw it once per half,
    // squeezed to the half, the two copies sbsUiShift pixels apart. With
    // d3d11.sbsUiSplitOffscreen the same applies to blended draws into a
    // render target with the back buffer's size.
    template<typename Cmd>
    bool TryEmitSbsUiDraw(Cmd&& command) {
      if (likely(!m_state.om.sbsUiWidth)) {
        if (unlikely(m_state.om.sbsRt0Width && m_state.rs.numViewports == 1u)) {
          const auto& ovp = m_state.rs.viewports[0];
          float ohalf = 0.5f * float(m_state.om.sbsRt0Width);
          bool cross = ovp.TopLeftX < ohalf - 1.0f && ovp.TopLeftX + ovp.Width > ohalf + 1.0f;
          bool backShaped = m_state.om.sbsRt0Width == m_sbsBackWidth && m_state.om.sbsRt0Height == m_sbsBackHeight;
          SbsUiDiagNote(cross ? (backShaped ? 5 : 4) : 0, m_state.om.sbsRt0Width, m_state.om.sbsRt0Height);
        }
        return false;
      }

      if (m_state.rs.numViewports != 1u)
        return false;

      const auto& vp = m_state.rs.viewports[0];
      float half = 0.5f * float(m_state.om.sbsUiWidth);

      if (!(vp.TopLeftX < half - 1.0f && vp.TopLeftX + vp.Width > half + 1.0f)) {
        SbsUiDiagNote(0);
        return false;
      }

      if (!m_state.om.sbsUiOffscreen)
        SbsUiDiagNote(1, m_state.om.sbsUiWidth, m_state.om.sbsUiHeight);

      // Offscreen (d3d11.sbsUiSplitOffscreen): only blended draws are 2D. A
      // full-screen pass that writes the whole pair without blending is part
      // of the scene and stays one draw.
      if (m_state.om.sbsUiOffscreen) {
        const auto* cb = m_state.om.cbState.ptr();

        if (!cb || !cb->Desc().RenderTarget[0].BlendEnable) {
          SbsUiDiagNote(7);
          return false;
        }
      }

      // A draw that samples a copy of the screen (a blurred backdrop
      // behind a menu) already holds both eyes side by side: it stays
      // one draw. A screen copy is taken to be a render target with the
      // shape of the back buffer in pixel shader slot 0.
      if (auto srv = m_state.srv[D3D11ShaderType::ePixel].views[0].ptr()) {
        auto texture = GetCommonTexture(srv->GetResourcePtr());

        if (texture && (texture->Desc()->BindFlags & D3D11_BIND_RENDER_TARGET)) {
          uint64_t a = uint64_t(texture->Desc()->Width) * m_state.om.sbsUiHeight;
          uint64_t b = uint64_t(texture->Desc()->Height) * m_state.om.sbsUiWidth;

          if (a * 100u <= b * 101u && b * 100u <= a * 101u) {
            SbsUiDiagNote(3, texture->Desc()->Width, texture->Desc()->Height);
            return false;
          }
        }
      }

      bool scissorOn = m_state.rs.state && m_state.rs.state->Desc().ScissorEnable;
      float shift = 0.5f * m_parent->GetOptions()->sbsUiShift;

      // 0, 1: the eyes; 2: the viewport as the application set it
      std::array<DxvkViewport, 3> v = { };

      for (uint32_t e = 0u; e < 3u; e++) {
        float scale = e < 2u ? 0.5f : 1.0f;
        float base  = e == 1u ? half : 0.0f;
        float off   = base + (e == 0u ? -shift : e == 1u ? shift : 0.0f) * scale;

        v[e].viewport.x = vp.TopLeftX * scale + off;
        v[e].viewport.y = vp.Height + vp.TopLeftY;
        v[e].viewport.width = vp.Width * scale;
        v[e].viewport.height = -vp.Height;
        v[e].viewport.minDepth = vp.MinDepth;
        v[e].viewport.maxDepth = vp.MaxDepth;

        // The copy for one eye never leaves its half
        int32_t lo = e < 2u ? int32_t(base) : 0;
        int32_t hi = e < 2u ? int32_t(base + half) : int32_t(D3D11_VIEWPORT_BOUNDS_MAX);

        if (!scissorOn) {
          v[e].scissor.offset = VkOffset2D { lo, 0 };
          v[e].scissor.extent = VkExtent2D { uint32_t(hi - lo), D3D11_VIEWPORT_BOUNDS_MAX };
        } else if (m_state.rs.numScissors) {
          const auto& sr = m_state.rs.scissors[0];
          int32_t l = std::clamp(int32_t(std::floor(float(sr.left) * scale + off)), lo, hi);
          int32_t r = std::clamp(int32_t(std::ceil(float(std::max(sr.left, sr.right)) * scale + off)), lo, hi);

          v[e].scissor.offset = VkOffset2D { l, sr.top };
          v[e].scissor.extent = VkExtent2D { uint32_t(r - l),
            uint32_t(std::max(sr.top, sr.bottom) - sr.top) };
        }
      }

      SbsUiDiagNote(m_state.om.sbsUiOffscreen ? 6 : 2);

      EmitCs([
        cViewports = v,
        cCommand   = std::move(command)
      ] (DxvkContext* ctx) {
        for (uint32_t eye = 0u; eye < 2u; eye++) {
          ctx->setViewports(1u, &cViewports[eye]);
          cCommand(ctx);
        }

        ctx->setViewports(1u, &cViewports[2]);
      });

      return true;
    }

    // ElementCount: vertices (or indices) times instances, ~0u when unknown
    template<typename Cmd>
    bool TryEmitStereoDraw(Cmd&& command, uint32_t ElementCount = ~0u) {
      StereoStat(D3D11StereoStat::Draws);

      // Zero cost unless a stereo-tagged target is bound. Dirty
      // bindings must have been applied by the caller already.
      if (likely(!m_state.om.stereoTargets))
        return false;

      StereoStat(D3D11StereoStat::DrawsStereoTarget);

      if (unlikely(!IsStereoReplayEnabled()))
        return false;

      D3D11StereoReplayState state;

      if (!GetStereoDrawReplayState(state, ElementCount))
        return false;

      // Diagnostic (DXVK_STEREO_LAYER_MUTE=vs): the draw is left out
      if (unlikely(state.diagSkip))
        return true;

      EmitStereoReplay(std::move(state), std::move(command));
      return true;
    }

    template<typename Cmd>
    bool TryEmitStereoDispatch(Cmd&& command) {
      StereoStat(D3D11StereoStat::Dispatches);

      if (likely(!m_state.srv[D3D11ShaderType::eCompute].stereoCount
              && !m_state.uav.stereoCount
              && !D3D11Buffer::StereoTwinsExist()))
        return false;

      StereoStat(D3D11StereoStat::DispatchesStereo);

      if (unlikely(!IsStereoReplayEnabled()))
        return false;

      D3D11StereoReplayState state;

      if (!GetStereoDispatchReplayState(state))
        return false;

      // An indirect dispatch whose arguments were written per eye
      if (m_stereoIndirectArgs != nullptr) {
        if (auto twin = m_stereoIndirectArgs->GetStereoTwin(); twin != nullptr) {
          DxvkBufferSlice left = m_stereoIndirectArgs->GetBufferSlice();
          state.argEyes = { left, DxvkBufferSlice(twin, left.offset(), left.length()) };
          state.argSub = true;
        }
      }

      EmitStereoReplay(std::move(state), std::move(command));
      return true;
    }

    /// Argument buffer of the indirect dispatch being recorded
    D3D11Buffer* m_stereoIndirectArgs = nullptr;

    template<typename T>
    const D3D11CommonShader* GetCommonShader(T* pShader) const {
      return pShader != nullptr ? pShader->GetCommonShader() : nullptr;
    }

    static uint32_t GetIndirectCommandStride(const D3D11CmdDrawIndirectData* cmdData, VkDeviceSize offset, uint32_t minStride) {
      if (likely(cmdData->stride))
        return cmdData->offset + cmdData->count * cmdData->stride == offset ? cmdData->stride : 0;

      VkDeviceSize stride = offset - cmdData->offset;
      return stride >= minStride && stride <= 32u ? uint32_t(stride) : 0u;
    }

  private:

    ContextType* GetTypedContext() {
      return static_cast<ContextType*>(this);
    }

    D3D10DeviceLock LockContext() {
      return GetTypedContext()->LockContext();
    }

  };
  
}
