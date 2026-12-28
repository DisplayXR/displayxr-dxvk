#pragma once

#include "../util/util_time.h"

#include "../util/sync/sync_signal.h"

#include "d3d11_context.h"
#include "d3d11_state_object.h"
#include "d3d11_video.h"

namespace dxvk {
  
  class D3D11Buffer;
  class D3D11CommonTexture;

  class D3D11ImmediateContext : public D3D11CommonContext<D3D11ImmediateContext> {
    friend class D3D11CommonContext<D3D11ImmediateContext>;
    friend class D3D11SwapChain;
    friend class D3D11VideoContext;
    friend class D3D11DXGIKeyedMutex;
  public:
    
    D3D11ImmediateContext(
            D3D11Device*    pParent,
      const Rc<DxvkDevice>& Device);
    ~D3D11ImmediateContext();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID  riid,
            void**  ppvObject);

    HRESULT STDMETHODCALLTYPE GetData(
            ID3D11Asynchronous*         pAsync,
            void*                       pData,
            UINT                        DataSize,
            UINT                        GetDataFlags);
    
    void STDMETHODCALLTYPE Begin(
            ID3D11Asynchronous*         pAsync);
    
    void STDMETHODCALLTYPE End(
            ID3D11Asynchronous*         pAsync);
    
    void STDMETHODCALLTYPE Flush();
    
    void STDMETHODCALLTYPE Flush1(
            D3D11_CONTEXT_TYPE          ContextType,
            HANDLE                      hEvent);

    HRESULT STDMETHODCALLTYPE Signal(
            ID3D11Fence*                pFence,
            UINT64                      Value);
    
    HRESULT STDMETHODCALLTYPE Wait(
            ID3D11Fence*                pFence,
            UINT64                      Value);

    void STDMETHODCALLTYPE ExecuteCommandList(
            ID3D11CommandList*  pCommandList,
            BOOL                RestoreContextState);
    
    HRESULT STDMETHODCALLTYPE FinishCommandList(
            BOOL                RestoreDeferredContextState,
            ID3D11CommandList   **ppCommandList);
    
    HRESULT STDMETHODCALLTYPE Map(
            ID3D11Resource*             pResource,
            UINT                        Subresource,
            D3D11_MAP                   MapType,
            UINT                        MapFlags,
            D3D11_MAPPED_SUBRESOURCE*   pMappedResource);
    
    void STDMETHODCALLTYPE Unmap(
            ID3D11Resource*             pResource,
            UINT                        Subresource);
            
    void STDMETHODCALLTYPE SwapDeviceContextState(
            ID3DDeviceContextState*           pState,
            ID3DDeviceContextState**          ppPreviousState);

    void Acquire11on12Resource(
            ID3D11Resource*             pResource,
            VkImageLayout               SrcLayout);

    void Release11on12Resource(
            ID3D11Resource*             pResource,
            VkImageLayout               DstLayout);

    void SynchronizeCsThread(
            uint64_t                          SequenceNumber);

    void ExecuteFlush(
            GpuFlushType                FlushType,
            HANDLE                      hEvent,
            BOOL                        Synchronize);

    /**
     * \brief Sets the stereo shift parameters
     *
     * Stereo fork (M2 step 3). Overwrites the shared push data that
     * the context constructor seeded from the options, see
     * D3D11StereoPushData. Applies to draws recorded after the
     * call; the caller must hold the context lock.
     * \param [in] SepL Left-eye shift in clip units per w
     * \param [in] SepR Right-eye shift in clip units per w
     * \param [in] Convergence Depth (w) of zero disparity
     * \param [in] SepY Vertical shift of both eyes in clip units per w
     */
    /**
     * \brief Marks a frame boundary for the previous-frame stereo parameters
     *
     * Called once per Present before the next frame's SetStereoParams: the
     * parameters pushed so far are the ones the frame that just ended drew with.
     */
    void RotateStereoPrevParams() {
      m_stereoPrevParams = m_stereoParams;
    }

    void SetStereoParams(
            float                       SepL,
            float                       SepR,
            float                       Convergence,
            float                       SepY = 0.0f);

    /**
     * \brief Sets the stereo convergence plane
     *
     * Stereo fork (M3-AUTOCONV-DESIGN.md, section 5). Selects how the
     * shift computes the convergence depth: mode 0 uses the explicit
     * convergence from SetStereoParams, modes 1 and 2 derive it from
     * a depth-buffer value of the picked scene depth texture. Same
     * push and the same locking rule as SetStereoParams; the other
     * fields of the shared block are kept.
     * \param [in] Dc Depth-buffer value of the plane
     * \param [in] Mode 0 = convergence, 1 = reverse-Z, 2 = forward-Z
     */
    void SetStereoPlane(
            float                       Dc,
            uint32_t                    Mode,
            float                       BackRatio = 0.0f);

    D3D10Multithread& GetMultithread() {
        return m_multithread;
    }

    D3D10DeviceLock LockContext() {
      return m_multithread.AcquireLock();
    }

    void InjectCsChunk(
            DxvkCsQueue                 Queue,
            DxvkCsChunkRef&&            Chunk,
            bool                        Synchronize);

    template<typename Fn>
    void InjectCs(
            DxvkCsQueue                 Queue,
            Fn&&                        Command) {
      auto chunk = AllocCsChunk();
      chunk->push(std::move(Command));

      InjectCsChunk(Queue, std::move(chunk), false);
    }

  private:
    
    DxvkCsThread            m_csThread;
    uint64_t                m_csSeqNum = 0ull;

    uint32_t                m_mappedImageCount = 0u;
    // stereo option A: WRITE_DISCARD-mapped constant buffers awaiting their
    // Unmap. Engines may map several before unmapping any, so keep them all.
    struct CbScanMap {
      D3D11Buffer*          buffer;
      void*                 ptr;
    };

    small_vector<CbScanMap, 8> m_cbScanMaps;

    // d3d11.stereoStats: presents since the last log line and the
    // backend counters at that point
    uint32_t                m_stereoStatsFrames = 0u;
    DxvkStatCounters        m_stereoStatsPrev;

    void LogStereoStats(uint32_t Interval);

    Rc<sync::CallbackFence> m_submissionFence;
    uint64_t                m_submissionId = 0ull;

    uint64_t                m_flushSeqNum = 0ull;
    GpuFlushTracker         m_flushTracker;

    Rc<sync::Fence>         m_stagingBufferFence;

    VkDeviceSize            m_discardMemoryCounter = 0u;
    VkDeviceSize            m_discardMemoryOnFlush = 0u;

    D3D10Multithread        m_multithread;
    D3D11VideoContext       m_videoContext;

    Com<D3D11DeviceContextState, false> m_stateObject;

    D3DDestructionNotifier  m_destructionNotifier;

    std::string             m_flushReason;

    bool                    m_hasPendingUnresolvedPass = false;

    uint64_t m_stereoCbCalls = 0u;
    uint64_t m_stereoCbBytes = 0u;
    uint64_t m_stereoCbMatched = 0u;

    // Stereo: the view matrix of the last camera a Unity per-frame buffer
    // carried (column vectors, as stored), for the object tags
    float    m_stereoViewMatrix[16] = { };
    bool     m_stereoViewValid = false;

    void TagStereoObject(
            D3D11Buffer*                pBuffer,
      const void*                       pData,
            uint32_t                    Size);
    uint64_t m_stereoCbScanned = 0u;
    uint64_t m_stereoCbPartial = 0u;
    uint64_t m_stereoCbPartialDropped = 0u;
    uint64_t m_stereoUpdMatchNs = 0u;
    uint64_t m_stereoMapMatchNs = 0u;
    uint64_t m_stereoMapBytes = 0u;
    uint64_t m_stereoMapCopyNs = 0u;
    std::vector<uint8_t> m_stereoMapCopy;
    uint64_t m_stereoCbMatchNs = 0u;

    bool StereoViewCbEnabled();

    void UpdateStereoViewCb(
            D3D11Buffer*                pBuffer,
      const void*                       pData,
            uint32_t                    Size,
            bool                        ScreenScan = false,
            bool                        FromMap = false);

    void UpdateStereoViewCbFromUpdate(
            D3D11Buffer*                pBuffer,
            uint32_t                    Offset,
            uint32_t                    Length,
      const void*                       pData);

    HRESULT MapBuffer(
            D3D11Buffer*                pResource,
            D3D11_MAP                   MapType,
            UINT                        MapFlags,
            D3D11_MAPPED_SUBRESOURCE*   pMappedResource);
    
    HRESULT MapImage(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource,
            D3D11_MAP                   MapType,
            UINT                        MapFlags,
            D3D11_MAPPED_SUBRESOURCE*   pMappedResource);
    
    void UnmapImage(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource);
    
    void ReadbackImageBuffer(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource);

    void UpdateDirtyImageRegion(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource,
      const D3D11_COMMON_TEXTURE_REGION* pRegion);

    void UpdateMappedBuffer(
            D3D11Buffer*                pDstBuffer,
            UINT                        Offset,
            UINT                        Length,
      const void*                       pSrcData,
            UINT                        CopyFlags);

    void SynchronizeDevice();

    void EndFrame(
            Rc<DxvkLatencyTracker>      LatencyTracker);
    
    bool WaitForResource(
      const DxvkPagedResource&          Resource,
            uint64_t                    SequenceNumber,
            D3D11_MAP                   MapType,
            UINT                        MapFlags);
    
    void EmitCsChunk(DxvkCsChunkRef&& chunk);

    void TrackTextureSequenceNumber(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource);

    void TrackBufferSequenceNumber(
            D3D11Buffer*                pResource);

    uint64_t GetCurrentSequenceNumber();

    uint64_t GetPendingCsChunks();

    void ApplyDirtyNullBindings();

    void ConsiderFlush(
            GpuFlushType                FlushType);

    void ThrottleAllocation();

    void ThrottleDiscard(
            VkDeviceSize                Size);

    void NotifyRenderPassBoundary(
            bool                        IsMultisampled);

    void NotifyResolve();

    void RequestFlush(
            D3D11_CONTEXT_TYPE          ContextType,
            HANDLE                      hEvent);

    DxvkStagingBufferStats GetStagingMemoryStatistics();

    static GpuFlushType GetMaxFlushType(
            D3D11Device*    pParent,
      const Rc<DxvkDevice>& Device);

  };
  
}
