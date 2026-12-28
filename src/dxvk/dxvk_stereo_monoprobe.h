#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "dxvk_buffer.h"
#include "dxvk_context.h"
#include "dxvk_device.h"
#include "dxvk_image.h"

#include "../util/stereo/dxr_flat_detect.h"

namespace dxvk {

  /**
   * \brief Flat-picture probe for automatic 2D
   *
   * Decides whether the two eye layers of the back buffer show one flat
   * picture (identical, or identical up to a single horizontal shift:
   * menus, loading screens, a flat image placed at a depth), so the
   * owner can switch the display to 2D while they do.
   *
   * GPU side: at most every \c period (100 ms) \c sample reduces both
   * layers to the detector grid (dxr_flat_detect.h) with a compute
   * shader and copies the result into one slot of a ring of host-visible
   * staging buffers, never waiting for anything. Same pattern as
   * DxvkStereoAutoConv.
   *
   * CPU side: \c poll reads the oldest completed slot (its staging buffer
   * is no longer being written by the GPU) and runs the detector's shift
   * search on it. The hysteresis stays with the owner, which knows
   * whether a mode request went through.
   *
   * Threading: \c sample runs on the CS thread (an \c EmitCs lambda);
   * \c poll on the thread that calls Present. The ring hands slots
   * between the two with acquire/release atomics.
   */
  class DxvkStereoMonoProbe {

  public:

    constexpr static uint32_t RingSize = 3u;

    explicit DxvkStereoMonoProbe(const Rc<DxvkDevice>& device);

    ~DxvkStereoMonoProbe();

    DxvkStereoMonoProbe             (const DxvkStereoMonoProbe&) = delete;
    DxvkStereoMonoProbe& operator = (const DxvkStereoMonoProbe&) = delete;

    /**
     * \brief Records one reduction + readback, rate limited
     *
     * Does nothing when the period has not elapsed, when the ring is
     * full (the GPU is behind), or when the image cannot be sampled.
     * Must be called on the CS thread.
     * \param [in] ctx Context to record on (external rendering path)
     * \param [in] image Back buffer, two layers (one = mono, flat)
     */
    void sample(
            DxvkContext*          ctx,
      const Rc<DxvkImage>&        image);

    /**
     * \brief Takes the oldest completed probe, if any
     *
     * Non-blocking. Probes older than the newest completed one are
     * still evaluated in order, so the owner's hysteresis counts every
     * probe exactly once.
     * \param [out] result The detector's measurement of that probe
     * \returns \c true when a probe was evaluated
     */
    bool poll(dxr_flat_measurement& result);

    /**
     * \brief Detector tunables (thresholds, hysteresis lengths)
     */
    const dxr_flat_params& params() const {
      return m_params;
    }

  private:

    struct PushConstants {
      uint32_t width;
      uint32_t height;
      uint32_t layers;
      uint32_t encode;
    };

    constexpr static uint32_t     LumaCount  = 2u * DXR_FLAT_CELLS;
    /// An eye with no cell above this luma (0..255) is black
    constexpr static float        DarkCellMax = 6.0f;
    constexpr static VkDeviceSize BufferSize = LumaCount * sizeof(float);

    struct Slot {
      Rc<DxvkBuffer>      buffer;
      /// Set by the CS thread after the copy was recorded and tracked;
      /// cleared by the poll thread after the slot was read.
      std::atomic<bool>   pending = { false };
    };

    Rc<DxvkDevice>                    m_device;
    const DxvkPipelineLayout*         m_layout    = nullptr;
    VkPipeline                        m_pipeline  = VK_NULL_HANDLE;

    Rc<DxvkBuffer>                    m_gpuBuffer;
    std::array<Slot, RingSize>        m_slots;
    uint32_t                          m_writeIndex = 0u;
    uint32_t                          m_readIndex  = 0u;

    std::atomic<uint64_t>             m_periodNs     = { 100ull * 1000ull * 1000ull };
    std::atomic<uint64_t>             m_lastSampleNs = { 0u };
    bool                              m_warnedUnsampleable = false;

    dxr_flat_params                   m_params = dxr_flat_params_default();

    void createPipeline();

    void createBuffers();

    static bool encodesOnRead(VkFormat format);

  };

}
