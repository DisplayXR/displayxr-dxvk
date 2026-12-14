#pragma once

#include <array>

#include "../dxvk/dxvk_device.h"

#include "../d3d10/d3d10_view_rtv.h"

#include "d3d11_device_child.h"
#include "d3d11_view.h"

namespace dxvk {
  
  class D3D11Device;
  
  /**
   * \brief Render target view
   */
  class D3D11RenderTargetView : public D3D11DeviceChild<ID3D11RenderTargetView1> {
    
  public:
    
    D3D11RenderTargetView(
            D3D11Device*                      pDevice,
            ID3D11Resource*                   pResource,
      const D3D11_RENDER_TARGET_VIEW_DESC1*   pDesc);
    
    ~D3D11RenderTargetView();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) final;
    
    void STDMETHODCALLTYPE GetResource(ID3D11Resource** ppResource) final;
    
    void STDMETHODCALLTYPE GetDesc(D3D11_RENDER_TARGET_VIEW_DESC* pDesc) final;

    void STDMETHODCALLTYPE GetDesc1(D3D11_RENDER_TARGET_VIEW_DESC1* pDesc) final;

    const D3D11_VK_VIEW_INFO& GetViewInfo() const {
      return m_info;
    }

    BOOL HasBindFlag(UINT Flags) const {
      return m_info.BindFlags & Flags;
    }

    D3D11_RESOURCE_DIMENSION GetResourceType() const {
      D3D11_RESOURCE_DIMENSION type;
      m_resource->GetType(&type);
      return type;
    }
    
    Rc<DxvkBufferView> GetBufferView() const {
      return m_buffer;
    }

    Rc<DxvkImageView> GetImageView() const {
      return m_view;
    }

    /**
     * \brief Checks whether the view is on a stereo-tagged texture
     *
     * If so, \ref GetImageView returns the FULL two-layer view and
     * per-eye views are available through \ref GetLayerView.
     * \returns \c true if per-eye layer views exist
     */
    bool IsStereo() const {
      return m_layerViews[1] != nullptr;
    }

    /// The viewed resource, without a reference
    ID3D11Resource* GetRawResource() const {
      return m_resource;
    }

    /**
     * \brief Retrieves per-eye layer view
     *
     * On a stereo-tagged texture, returns the single-layer view of
     * the given eye layer. Otherwise returns the regular view.
     * \param [in] Layer Eye layer, 0 = left, 1 = right
     * \returns Image view covering only that layer
     */
    Rc<DxvkImageView> GetLayerView(uint32_t Layer) const {
      return m_layerViews[Layer] != nullptr ? m_layerViews[Layer] : m_view;
    }

    UINT GetSampleCount() const {
      return UINT(m_view->image()->info().sampleCount);
    }

    D3D10RenderTargetView* GetD3D10Iface() {
      return &m_d3d10;
    }

    static HRESULT GetDescFromResource(
            ID3D11Resource*                   pResource,
            D3D11_RENDER_TARGET_VIEW_DESC1*   pDesc);
    
    static D3D11_RENDER_TARGET_VIEW_DESC1 PromoteDesc(
      const D3D11_RENDER_TARGET_VIEW_DESC*    pDesc,
            UINT                              Plane);
    
    static HRESULT NormalizeDesc(
            ID3D11Resource*                   pResource,
            D3D11_RENDER_TARGET_VIEW_DESC1*   pDesc);
    
    static UINT GetPlaneSlice(
      const D3D11_RENDER_TARGET_VIEW_DESC1*   pDesc);

  private:
    
    ID3D11Resource*                   m_resource;
    D3D11_RENDER_TARGET_VIEW_DESC1    m_desc;
    D3D11_VK_VIEW_INFO                m_info;
    Rc<DxvkImageView>                 m_view;
    Rc<DxvkBufferView>                m_buffer;
    D3D10RenderTargetView             m_d3d10;

    std::array<Rc<DxvkImageView>, 2>  m_layerViews = { };

    D3DDestructionNotifier            m_destructionNotifier;

  };
  
}
