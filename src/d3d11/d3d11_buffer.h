#pragma once

#include "../dxvk/dxvk_cs.h"
#include "../dxvk/dxvk_device.h"

#include "../d3d10/d3d10_buffer.h"

#include "d3d11_device_child.h"
#include "d3d11_interfaces.h"
#include "d3d11_on_12.h"
#include "d3d11_resource.h"

namespace dxvk {
  
  class D3D11Device;


  /**
   * \brief Buffer map mode
   */
  enum D3D11_COMMON_BUFFER_MAP_MODE {
    D3D11_COMMON_BUFFER_MAP_MODE_NONE,
    D3D11_COMMON_BUFFER_MAP_MODE_DIRECT,
  };


  /**
   * \brief Stream output buffer offset
   *
   * A byte offset into the buffer that
   * stores the byte offset where new
   * data will be written to.
   */
  struct D3D11SOCounter {
    uint32_t byteOffset;
  };
  

  /**
   * \brief Interop interface for buffers
   */
  class D3D11VkInteropBuffer : public IDXGIVkInteropBuffer {

  public:

    D3D11VkInteropBuffer(D3D11Buffer* pBuffer);

    ~D3D11VkInteropBuffer();

    ULONG STDMETHODCALLTYPE AddRef();

    ULONG STDMETHODCALLTYPE Release();

    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID                  riid,
            void**                  ppvObject);

    HRESULT STDMETHODCALLTYPE GetDevice(
            IDXGIVkInteropDevice**  ppDevice);

    HRESULT STDMETHODCALLTYPE GetVulkanBufferInfo(
            VkDeviceAddress*        pGpuAddress,
            VkBuffer*               pHandle,
            VkDeviceSize*           pOffset,
            VkBufferCreateInfo*     pInfo);

  private:

    D3D11Buffer* m_buffer = nullptr;

    std::atomic<bool> m_locked = { false };

  };


  /**
   * \brief Stereo: where a per-object constant buffer puts its object
   *
   * Filled when a constant buffer upload starts with an affine
   * object-to-world matrix followed by its inverse, while the camera's
   * view matrix is known. \c atEye: the object's origin is the camera
   * position (object-to-view translation zero within float noise).
   * \c rM, \c rV: the 3x3 parts of the object and the view matrix, the
   * object's with its scale divided out.
   */
  struct D3D11StereoObjectTag {
    bool  valid = false;
    bool  atEye = false;
    float tOv   = 0.0f;
    float tol   = 0.0f;
    float rM[9] = { };
    float rV[9] = { };
    /// For the draw log: the first matrix as uploaded, and how far the
    /// matrix after it is from being its inverse, in units of rounding
    /// (negative: the buffer ends before it)
    bool  seen    = false;
    float tV[3]   = { };
    float cam[3]  = { };
    float raw[16] = { };
    float inverseError = -1.0f;
  };

  class D3D11Buffer : public D3D11DeviceChild<ID3D11Buffer> {
    static constexpr VkDeviceSize BufferSliceAlignment = 64;
  public:
    
    D3D11Buffer(
            D3D11Device*                pDevice,
      const D3D11_BUFFER_DESC*          pDesc,
      const D3D11_ON_12_RESOURCE_INFO*  p11on12Info);

    ~D3D11Buffer();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID  riid,
            void**  ppvObject) final;
    
    void STDMETHODCALLTYPE GetType(
            D3D11_RESOURCE_DIMENSION *pResourceDimension) final;
    
    UINT STDMETHODCALLTYPE GetEvictionPriority() final;
    
    void STDMETHODCALLTYPE SetEvictionPriority(UINT EvictionPriority) final;
    
    void STDMETHODCALLTYPE GetDesc(
            D3D11_BUFFER_DESC *pDesc) final;
    
    void STDMETHODCALLTYPE SetDebugName(const char* pName) final;

    bool CheckViewCompatibility(
            UINT                BindFlags,
            DXGI_FORMAT         Format) const;

    const D3D11_BUFFER_DESC* Desc() const {
      return &m_desc;
    }

    BOOL IsTilePool() const {
      return bool(m_desc.MiscFlags & D3D11_RESOURCE_MISC_TILE_POOL);
    }

    D3D11_COMMON_BUFFER_MAP_MODE GetMapMode() const {
      return m_mapMode;
    }

    uint64_t GetCookie() const {
      return m_cookie;
    }

    Rc<DxvkBuffer> GetBuffer() const {
      return m_buffer;
    }

    Rc<DxvkSparsePageAllocator> GetSparseAllocator() const {
      return m_sparseAllocator;
    }
    
    DxvkBufferSlice GetBufferSlice() const {
      return DxvkBufferSlice(m_buffer, 0, m_desc.ByteWidth);
    }
    
    DxvkBufferSlice GetBufferSlice(VkDeviceSize offset) const {
      VkDeviceSize size = m_desc.ByteWidth;
      offset = std::min(offset, size);
      return DxvkBufferSlice(m_buffer, offset, size - offset);
    }
    
    DxvkBufferSlice GetBufferSlice(VkDeviceSize offset, VkDeviceSize length) const {
      VkDeviceSize size = m_desc.ByteWidth;
      offset = std::min(offset, size);
      return DxvkBufferSlice(m_buffer, offset, std::min(length, size - offset));
    }

    VkDeviceSize GetRemainingSize(VkDeviceSize offset) const {
      VkDeviceSize size = m_desc.ByteWidth;
      offset = std::min(offset, size);
      return size - offset;
    }

    DxvkBufferSlice GetSOCounter() {
      return m_soCounter != nullptr
        ? DxvkBufferSlice(m_soCounter)
        : DxvkBufferSlice();
    }
    
    Rc<DxvkResourceAllocation> AllocSlice(DxvkLocalAllocationCache* cache) {
      return m_buffer->allocateStorage(cache);
    }
    
    Rc<DxvkResourceAllocation> DiscardSlice(DxvkLocalAllocationCache* cache) {
      auto allocation = m_buffer->allocateStorage(cache);
      m_mapPtr = allocation->mapPtr();
      return allocation;
    }

    void* GetMapPtr() const {
      return m_mapPtr;
    }

    /**
     * \brief Stereo option A: per-eye patched copies of a view uniform buffer
     *
     * Created on first use with the same properties as the buffer itself.
     * Valid only while the last upload verified as a view buffer.
     */
    void EnsureStereoEyeBuffers();

    Rc<DxvkBuffer> GetStereoEyeBuffer(uint32_t eye) const {
      return m_stereoEye[eye];
    }

    DxvkBufferSlice GetStereoEyeSlice(uint32_t eye, VkDeviceSize offset, VkDeviceSize length) const {
      VkDeviceSize size = m_desc.ByteWidth;
      offset = std::min(offset, size);
      return DxvkBufferSlice(m_stereoEye[eye], offset, std::min(length, size - offset));
    }

    bool HasStereoEyeCopies() const {
      return m_stereoEyeValid;
    }

    void SetStereoEyeCopiesValid(bool valid, bool shear = true) {
      m_stereoEyeValid = valid;
      m_stereoEyeShear = valid && shear;
    }

    /// Depth (w) of the screen plane the eye copies were sheared about,
    /// 0 = unknown. Set when the copies are written.
    void SetStereoEyeCopiesPlane(float plane) {
      m_stereoEyePlane = plane;
    }

    float StereoEyeCopiesPlane() const {
      return m_stereoEyeShear ? m_stereoEyePlane : 0.0f;
    }

    /// Stereo: what the last upload of this constant buffer said about the
    /// object it places, when it starts with an object-to-world matrix
    /// followed by its inverse (see D3D11StereoObjectTag)
    void SetStereoObjectTag(const D3D11StereoObjectTag& tag) {
      m_stereoObject = tag;
    }

    void ClearStereoObjectTag() {
      m_stereoObject.valid = false;
      m_stereoObject.seen = false;
    }

    const D3D11StereoObjectTag& StereoObjectTag() const {
      return m_stereoObject;
    }

    /// The eye copies shear clip space (the generic vertex shift must stay off)
    bool StereoEyeCopiesShear() const {
      return m_stereoEyeShear;
    }

    /**
     * \brief Stereo: right-eye copy of a buffer that a compute pass fills per eye
     *
     * A list builder (light tiles, culling) that reads per-eye textures writes
     * a different result for each eye. The buffer itself holds the left eye's
     * result, the twin the right eye's. Created on first use, same properties.
     */
    Rc<DxvkBuffer> EnsureStereoTwin(bool* created);

    Rc<DxvkBuffer> GetStereoTwin() const {
      return m_stereoTwin;
    }

    static bool StereoTwinsExist() {
      return s_stereoTwinsExist.load(std::memory_order_relaxed);
    }

    D3D10Buffer* GetD3D10Iface() {
      return &m_d3d10;
    }

    bool HasSequenceNumber() const {
      return m_mapMode != D3D11_COMMON_BUFFER_MAP_MODE_NONE
          && !(m_desc.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS)
          && !(m_desc.BindFlags);
    }

    void TrackSequenceNumber(uint64_t Seq) {
      m_seq = Seq;
    }

    uint64_t GetSequenceNumber() {
      return HasSequenceNumber() ? m_seq
        : DxvkCsThread::SynchronizeAll;
    }

    /**
     * \brief Retrieves D3D11on12 resource info
     * \returns 11on12 resource info
     */
    D3D11_ON_12_RESOURCE_INFO Get11on12Info() const {
      return m_11on12;
    }

    /**
     * \brief Normalizes buffer description
     * 
     * \param [in] pDesc Buffer description
     * \returns \c S_OK if the parameters are valid
     */
    static HRESULT NormalizeBufferProperties(
            D3D11_BUFFER_DESC*      pDesc);

    /**
     * \brief Initializes D3D11 buffer description from D3D12
     *
     * \param [in] pResource D3D12 resource
     * \param [in] pResourceFlags D3D11 flag overrides
     * \param [out] pBufferDesc D3D11 buffer description
     * \returns \c S_OK if the parameters are valid
     */
    static HRESULT GetDescFromD3D12(
            ID3D12Resource*         pResource,
      const D3D11_RESOURCE_FLAGS*   pResourceFlags,
            D3D11_BUFFER_DESC*      pBufferDesc);

  private:
    
    D3D11_BUFFER_DESC             m_desc;
    D3D11_ON_12_RESOURCE_INFO     m_11on12;
    D3D11_COMMON_BUFFER_MAP_MODE  m_mapMode;
    
    Rc<DxvkBuffer>                m_buffer;
    uint64_t                      m_cookie = 0u;

    Rc<DxvkBuffer>                m_soCounter;
    Rc<DxvkSparsePageAllocator>   m_sparseAllocator;
    uint64_t                      m_seq = 0ull;

    void*                         m_mapPtr = nullptr;

    std::array<Rc<DxvkBuffer>, 2> m_stereoEye = { };
    bool                          m_stereoEyeValid = false;
    bool                          m_stereoEyeShear = false;
    float                         m_stereoEyePlane = 0.0f;
    D3D11StereoObjectTag          m_stereoObject;
    Rc<DxvkBuffer>                m_stereoTwin;
    static inline std::atomic<bool> s_stereoTwinsExist = { false };

    D3D11DXGIResource             m_resource;
    D3D10Buffer                   m_d3d10;
    D3D11VkInteropBuffer          m_interop;

    D3DDestructionNotifier        m_destructionNotifier;

    BOOL CheckFormatFeatureSupport(
            VkFormat              Format,
            VkFormatFeatureFlags2 Features) const;
    
    VkMemoryPropertyFlags GetMemoryFlags() const;

    Rc<DxvkBuffer> CreateSoCounterBuffer();

    static D3D11_COMMON_BUFFER_MAP_MODE DetermineMapMode(
            VkMemoryPropertyFlags MemFlags);

  };


  /**
   * \brief Retrieves buffer from resource pointer
   * 
   * \param [in] pResource The resource to query
   * \returns Pointer to buffer, or \c nullptr
   */
  D3D11Buffer* GetCommonBuffer(
          ID3D11Resource*       pResource);
  
}
