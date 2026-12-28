#pragma once

#include <array>
#include <vector>

#include "d3d11_blend.h"
#include "d3d11_buffer.h"
#include "d3d11_depth_stencil.h"
#include "d3d11_input_layout.h"
#include "d3d11_query.h"
#include "d3d11_rasterizer.h"
#include "d3d11_sampler.h"
#include "d3d11_shader.h"
#include "d3d11_state.h"
#include "d3d11_view_dsv.h"
#include "d3d11_view_rtv.h"
#include "d3d11_view_srv.h"
#include "d3d11_view_uav.h"

namespace dxvk {

  /**
   * \brief Per-stage state
   *
   * Stores an object of the given type for each shader stage.
   * \tparam Object type
   */
  template<typename T>
  class D3D11ShaderStageState {

  public:

          T& operator [] (D3D11ShaderType type)       { return m_state[uint32_t(type)]; }
    const T& operator [] (D3D11ShaderType type) const { return m_state[uint32_t(type)]; }

    /**
     * \brief Calls reset method on all objects
     */
    void reset() {
      for (auto& state : m_state)
        state.reset();
    }

  private:

    std::array<T, 6> m_state = { };

  };


  /**
   * \brief Constant buffer bindings
   *
   * Stores the bound buffer range from a runtime point of view,
   * as well as the range that is actually bound to the context.
   */
  struct D3D11ConstantBufferBinding {
    Com<D3D11Buffer, false> buffer  = nullptr;
    UINT             constantOffset = 0;
    UINT             constantCount  = 0;
    UINT             constantBound  = 0;
  };
  
  struct D3D11ShaderStageCbvBinding {
    std::array<D3D11ConstantBufferBinding, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> buffers = { };

    uint32_t maxCount = 0;

    void reset() {
      for (uint32_t i = 0; i < maxCount; i++)
        buffers[i] = D3D11ConstantBufferBinding();

      maxCount = 0;
    }
  };

  using D3D11CbvBindings = D3D11ShaderStageState<D3D11ShaderStageCbvBinding>;

  /**
   * \brief Updates stereo view counter on a binding change
   *
   * Keeps the count of bound views on stereo-tagged textures in
   * sync when one view replaces another in a binding slot.
   * \param [in,out] Count Counter to update
   * \param [in] pOldView Previously bound view, may be \c nullptr
   * \param [in] pNewView Newly bound view, may be \c nullptr
   */
  template<typename T>
  void UpdateStereoViewCount(
          uint32_t&                 Count,
    const T*                        pOldView,
    const T*                        pNewView) {
    if (unlikely(pOldView && pOldView->IsStereo()))
      Count -= 1u;

    if (unlikely(pNewView && pNewView->IsStereo()))
      Count += 1u;
  }
  
  /**
   * \brief Shader resource bindings
   *
   * Stores bound shader resource views, as well as a bit
   * set of views that are potentially hazardous.
   */
  struct D3D11ShaderStageSrvBinding {
    std::array<Com<D3D11ShaderResourceView, false>, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> views     = { };
    DxvkBindingSet<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>                           hazardous = { };

    uint32_t maxCount = 0;

    /// Number of bound views on stereo-tagged textures. Lets the
    /// dispatch path decide on per-eye replay without scanning slots.
    uint32_t stereoCount = 0;

    void reset() {
      for (uint32_t i = 0; i < maxCount; i++)
        views[i] = nullptr;

      hazardous.clear();
      maxCount = 0;
      stereoCount = 0;
    }
  };
    
  using D3D11SrvBindings = D3D11ShaderStageState<D3D11ShaderStageSrvBinding>;

  /**
   * \brief Sampler bindings
   *
   * Stores bound samplers.
   */
  struct D3D11ShaderStageSamplerBinding {
    std::array<Com<D3D11SamplerState, false>, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers = { };

    uint32_t maxCount = 0;

    void reset() {
      for (uint32_t i = 0; i < maxCount; i++)
        samplers[i] = nullptr;

      maxCount = 0;
    }
  };
    
  using D3D11SamplerBindings = D3D11ShaderStageState<D3D11ShaderStageSamplerBinding>;

  /**
   * \brief UAV bindings
   *
   * Stores bound UAVs. For compute shader UAVs,
   * we also store a bit mask of bound UAVs.
   */
  using D3D11ShaderStageUavBinding = std::array<Com<D3D11UnorderedAccessView, false>, D3D11_1_UAV_SLOT_COUNT>;
  
  struct D3D11UavBindings {
    D3D11ShaderStageUavBinding              views = { };
    DxvkBindingSet<D3D11_1_UAV_SLOT_COUNT>  mask  = { };

    uint32_t maxCount = 0;

    /// Number of bound views on stereo-tagged textures, see
    /// D3D11ShaderStageSrvBinding::stereoCount.
    uint32_t stereoCount = 0;

    void reset() {
      for (uint32_t i = 0; i < maxCount; i++)
        views[i] = nullptr;

      mask.clear();
      maxCount = 0;
      stereoCount = 0;
    }
  };

  /**
   * \brief Input assembly state
   *
   * Stores vertex buffers, the index buffer, the
   * input layout, and the dynamic primitive topology.
   */
  struct D3D11VertexBufferBinding {
    Com<D3D11Buffer, false> buffer = nullptr;
    UINT                    offset = 0;
    UINT                    stride = 0;
  };
  
  struct D3D11IndexBufferBinding {
    Com<D3D11Buffer, false> buffer = nullptr;
    UINT                    offset = 0;
    DXGI_FORMAT             format = DXGI_FORMAT_UNKNOWN;
  };

  struct D3D11ContextStateIA {
    Com<D3D11InputLayout, false> inputLayout       = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY     primitiveTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    
    std::array<D3D11VertexBufferBinding, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertexBuffers = { };
    D3D11IndexBufferBinding                                                         indexBuffer   = { };

    uint32_t maxVbCount = 0;

    void reset() {
      inputLayout = nullptr;

      primitiveTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

      for (uint32_t i = 0; i < maxVbCount; i++)
        vertexBuffers[i] = D3D11VertexBufferBinding();

      indexBuffer = D3D11IndexBufferBinding();
    }
  };
  
  /**
   * \brief Output merger state
   *
   * Stores RTV, DSV, and graphics UAV bindings, as well as related state.
   */
  using D3D11RenderTargetViewBinding = std::array<Com<D3D11RenderTargetView, false>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>;
  
  struct D3D11ContextStateOM {
    D3D11ShaderStageUavBinding        uavs  = { };
    D3D11RenderTargetViewBinding      rtvs  = { };
    Com<D3D11DepthStencilView, false> dsv   = { };
    
    Com<D3D11BlendState, false>        cbState = nullptr;
    Com<D3D11DepthStencilState, false> dsState = nullptr;
    
    FLOAT blendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

    UINT  sampleCount    = 0u;
    UINT  sampleMask     = D3D11_DEFAULT_SAMPLE_MASK;
    UINT  stencilRef     = D3D11_DEFAULT_STENCIL_REFERENCE;

    UINT  maxRtv         = 0u;
    UINT  minUav         = D3D11_1_UAV_SLOT_COUNT;
    UINT  maxUav         = 0u;

    /// Whether any bound RTV or the DSV is on a stereo-tagged
    /// texture. Recomputed whenever the framebuffer is bound, and
    /// the one check every draw pays for per-eye classification.
    bool  stereoTargets  = false;

    /// d3d11.sbsUiSplit: width of the back buffer bound as render
    /// target 0, or 0 when the option is off or it is not a back buffer.
    UINT  sbsUiWidth     = 0u;
    UINT  sbsUiHeight    = 0u;

    /// d3d11.sbsUiSplitOffscreen: render target 0 is not the back buffer but has its size
    bool  sbsUiOffscreen = false;

    /// DXVK_SBS_UI_DIAG: size of render target 0 when no split applies to it
    UINT  sbsRt0Width    = 0u;
    UINT  sbsRt0Height   = 0u;

    void reset() {
      for (uint32_t i = minUav; i < maxUav; i++)
        uavs[i] = nullptr;

      for (uint32_t i = 0; i < maxRtv; i++)
        rtvs[i] = nullptr;

      dsv = nullptr;

      cbState = nullptr;
      dsState = nullptr;

      for (uint32_t i = 0; i < 4; i++)
        blendFactor[i] = 1.0f;

      sampleCount = 0u;
      sampleMask = D3D11_DEFAULT_SAMPLE_MASK;
      stencilRef = D3D11_DEFAULT_STENCIL_REFERENCE;

      maxRtv = 0u;
      minUav = D3D11_1_UAV_SLOT_COUNT;
      maxUav = 0u;

      stereoTargets = false;
      sbsUiWidth = 0u;
      sbsUiHeight = 0u;
      sbsUiOffscreen = false;
      sbsRt0Width = 0u;
      sbsRt0Height = 0u;
    }
  };
  
  /**
   * \brief Scene depth candidate
   *
   * Stereo fork (M3-AUTOCONV-DESIGN.md, section 3). One entry per
   * stereo-tagged depth texture that was bound as the DSV, or cleared,
   * during the current frame; keyed by the backend image. The draw
   * counters are per frame, the clear evidence is sticky across frames
   * so that a frame without a clear keeps its Z convention.
   */
  struct D3D11SceneDepthEntry {
    /// Backend image of the depth texture (kept alive by the table)
    Rc<DxvkImage> image;
    /// Image size, for the width gate and the tie-break
    VkExtent3D    extent = { };
    /// Draws recorded with this DSV bound and depth testing enabled
    uint32_t      depthTestedDraws = 0u;
    /// Of those, draws with DepthFunc GREATER or GREATER_EQUAL
    uint32_t      greaterDraws = 0u;
    /// Of those, draws with DepthFunc LESS or LESS_EQUAL
    uint32_t      lessDraws = 0u;
    /// Consecutive frames without a depth-tested draw
    uint32_t      idleFrames = 0u;
    /// Whether a depth clear of this texture was ever seen
    bool          clearSeen = false;
    /// Depth value of the last clear
    float         clearValue = 0.0f;
    /// Whether a draw wrote depth since the last clear
    bool          writtenSinceClear = false;
    /// Depth clears this frame, and in the frame before
    uint32_t      clears = 0u;
    uint32_t      clearsPrev = 0u;
    /// Depth-writing draws this frame, and in the frame before
    uint32_t      writes = 0u;
    uint32_t      writesPrev = 0u;
  };

  /**
   * \brief Scene depth tracking state
   *
   * Lives on the context rather than in D3D11ContextState: device
   * context state objects copy that struct wholesale, and this table
   * is frame-scoped, not API state.
   */
  struct D3D11SceneDepthState {
    /// Candidates seen this frame (and recently idle ones)
    std::vector<D3D11SceneDepthEntry> entries;
    /// Entry index for the DSV currently bound, -1 = none
    int32_t                           current = -1;
    /// The DSV the current entry was resolved for; the draw path
    /// checks it against the bound DSV so that a state reset that
    /// bypasses BindFramebuffer can never count into a stale entry
    const D3D11DepthStencilView*      currentDsv = nullptr;

    /**
     * \brief Finds or creates the entry for an image
     * \param [in] image Backend image
     * \returns Entry index
     */
    int32_t find(DxvkImage* image) {
      for (size_t i = 0; i < entries.size(); i++) {
        if (entries[i].image.ptr() == image)
          return int32_t(i);
      }

      auto& e = entries.emplace_back();
      e.image = Rc<DxvkImage>(image);
      e.extent = image->info().extent;
      return int32_t(entries.size() - 1u);
    }
  };

  /**
   * \brief Scene depth pick
   *
   * The depth texture picked for the previous completed frame, see
   * D3D11CommonContext::RotateSceneDepthFrame. Null image = no pick.
   */
  struct D3D11SceneDepthPick {
    /// Picked depth image, null if no candidate qualified
    Rc<DxvkImage> image;
    /// Z convention: 0 = undetected, 1 = reverse-Z, 2 = forward-Z
    uint32_t      mode = 0u;
    /// Image size, for the log line
    VkExtent3D    extent = { };
    /// Depth-tested draws into it during that frame
    uint32_t      depthTestedDraws = 0u;
  };

  /**
   * \brief Indirect draw state
   *
   * Stores the current indirct draw
   * argument and draw count buffer.
   */
  struct D3D11ContextStateID {
    uint64_t argBufferCookie = 0u;
    uint64_t cntBufferCookie = 0u;

    void reset() {
      argBufferCookie = 0u;
      cntBufferCookie = 0u;
    }
  };

  /**
   * \brief Rasterizer state
   *
   * Stores viewport info and the rasterizer state object.
   */
  struct D3D11ContextStateRS {
    uint32_t numViewports = 0;
    uint32_t numScissors  = 0;
    
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = { };
    std::array<D3D11_RECT,     D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors  = { };
    
    Com<D3D11RasterizerState, false> state;

    void reset() {
      for (uint32_t i = 0; i < numViewports; i++)
        viewports[i] = D3D11_VIEWPORT();

      for (uint32_t i = 0; i < numScissors; i++)
        scissors[i] = D3D11_RECT();

      numViewports = 0;
      numScissors = 0;

      state = nullptr;
    }
  };

  /**
   * \brief Stream output binding
   *
   * Stores stream output buffers with offset.
   */
  struct D3D11ContextSoTarget {
    Com<D3D11Buffer, false> buffer = nullptr;
    UINT                    offset = 0;
  };

  struct D3D11ContextStateSO {
    std::array<D3D11ContextSoTarget, D3D11_SO_BUFFER_SLOT_COUNT> targets = { };

    void reset() {
      for (uint32_t i = 0; i < targets.size(); i++)
        targets[i] = D3D11ContextSoTarget();
    }
  };
  
  /**
   * \brief Predication state
   *
   * Stores predication info.
   */
  struct D3D11ContextStatePR {
    Com<D3D11Query, false> predicateObject = nullptr;
    BOOL                   predicateValue  = false;

    void reset() {
      predicateObject = nullptr;
      predicateValue = false;
    }
  };


  /**
   * \brief Lazy binding state
   *
   * Keeps track of what state needs to be
   * re-applied to the context.
   */
  struct D3D11LazyBindings {
    D3D11ShaderTypeFlags shadersUsed = 0u;
    D3D11ShaderTypeFlags shadersDirty = 0u;
    D3D11ShaderTypeFlags graphicsUavShaders = 0u;

    D3D11ShaderStageState<D3D11BindingMask> bindingsUsed;
    D3D11ShaderStageState<D3D11BindingMask> bindingsDirty;

    void reset() {
      shadersUsed = 0u;
      shadersDirty = 0u;
      graphicsUavShaders = 0u;

      bindingsUsed.reset();
      bindingsDirty.reset();
    }
  };


  struct D3D11ClassInstanceState {
    static constexpr uint32_t MaxInstances = 256u;

    uint32_t instanceCount = 0u;
    std::array<Com<D3D11ClassInstance, false>, MaxInstances> instances;

    void reset() {
      for (uint32_t i = 0u; i < instanceCount; i++)
        instances[i] = nullptr;

      instanceCount = 0u;
    }
  };

  using D3D11ClassInstances = D3D11ShaderStageState<D3D11ClassInstanceState>;

  
  /**
   * \brief Context state
   */
  struct D3D11ContextState {
    Com<D3D11VertexShader, false>    vs;
    Com<D3D11HullShader, false>      hs;
    Com<D3D11DomainShader, false>    ds;
    Com<D3D11GeometryShader, false>  gs;
    Com<D3D11PixelShader, false>     ps;
    Com<D3D11ComputeShader, false>   cs;

    D3D11ContextStateID id;
    D3D11ContextStateIA ia;
    D3D11ContextStateOM om;
    D3D11ContextStateRS rs;
    D3D11ContextStateSO so;
    D3D11ContextStatePR pr;

    D3D11CbvBindings    cbv;
    D3D11SrvBindings    srv;
    D3D11UavBindings    uav;
    D3D11SamplerBindings samplers;

    D3D11LazyBindings   lazy;
    D3D11ClassInstances instances;
  };

  /**
   * \brief Maximum used binding numbers in a shader stage
   */
  struct D3D11MaxUsedStageBindings {
    uint32_t cbvCount     : 5;
    uint32_t srvCount     : 9;
    uint32_t uavCount     : 7;
    uint32_t samplerCount : 5;
    uint32_t reserved     : 6;
  };

  /**
   * \brief Maximum used binding numbers for all context state
   */
  struct D3D11MaxUsedBindings {
    std::array<D3D11MaxUsedStageBindings, D3D11ShaderTypeCount> stages;
    uint32_t  vbCount;
    uint32_t  soCount;
  };

}
