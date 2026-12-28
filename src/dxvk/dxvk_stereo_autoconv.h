#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include "dxvk_buffer.h"
#include "dxvk_context.h"
#include "dxvk_device.h"
#include "dxvk_image.h"

#include "../util/stereo/u_lift_autoconv.h"

namespace dxvk {

  /**
   * \brief Auto-convergence statistics
   *
   * Everything the owner (D3D11SwapChain, task C) needs for its INFO line
   * and for the disparity ceiling (task D). All nearness values are RAW
   * nearness in the depth buffer's own units (reverse-Z: d, forward-Z:
   * 1 - d), not the per-frame normalised h, so that the ceiling's
   * disparity formula (M3-AUTOCONV-DESIGN §6b) can take their ratios.
   */
  struct DxvkStereoAutoConvStats {
    /// Normalised nearness h of the delivered plane (1 - convergence)
    float     h             = 0.0f;
    /// Confidence of the last valid measurement (weighted mass near the mode)
    float     confidence    = 0.0f;
    /// Confirmed scene cuts so far (the filter's counter)
    uint32_t  cuts          = 0u;
    /// Valid grid cells of the last measurement
    uint32_t  samples       = 0u;
    /// Following a confirmed cut with the short time constant
    bool      fast          = false;
    /// A first confident measurement locked the filter
    bool      locked        = false;
    /// No sample has been recorded for more than the stale timeout
    bool      stale         = true;
    /// Robust range of the last reduced frame: p1 / p99 of the block means
    float     rangeMin      = 0.0f;
    float     rangeMax      = 0.0f;
    /// Raw nearness of the delivered plane (q_c in §6b)
    float     planeNearness = 0.0f;
    /// Raw nearness at the centre-weighted p98 (q_near) and p2 (q_far)
    float     nearNearness  = 0.0f;
    float     farNearness   = 0.0f;
    /// Width / height of the last reduced depth image
    uint32_t  depthWidth    = 0u;
    uint32_t  depthHeight   = 0u;
    /// Measurements taken so far / of those held for lack of confidence
    uint32_t  measurements  = 0u;
    uint32_t  held          = 0u;
  };


  /**
   * \brief Which statistic of the scene depth the screen plane follows
   */
  enum class DxvkStereoPlaneRule : uint32_t {
    /// The plane at a centre-weighted percentile of nearness (the 78th by
    /// default: about a fifth of the picture in front of the screen, the
    /// rest behind), followed as a distance. The rule the DXR Play
    /// presenter applies to an engine's own eye pair.
    Stereographer = 0u,
    /// The runtime's rule for converted video (u_lift_autoconv): the mean
    /// of a nearness percentile and the dominant clump, followed in the
    /// frame's normalised depth range.
    Subject       = 1u,
    /// The plane through the scene: one third of the scene's disparity
    /// range in front of the screen, two thirds behind. The scene's ends
    /// are the centre-weighted 5th and 95th percentile of nearness; the
    /// plane's nearness is (2 * near + far) / 3. Followed like the
    /// stereographer rule. The depth placement guideline of the runtime
    /// (docs/guides/depth-and-convergence.md, sections 2 and 5).
    Thirds        = 2u,
  };


  /**
   * \brief Depth-driven auto-convergence (M3-AUTOCONV-DESIGN §4)
   *
   * GPU side: at most every \c period (default 125 ms) \c sample reduces
   * layer 0 of the picked depth image to a 64x36 block grid with a compute
   * shader and copies the result into one slot of a ring of host-visible
   * staging buffers, never waiting for anything.
   *
   * CPU side: \c poll reads the oldest completed slot (a slot is complete
   * when its staging buffer is no longer in use for GPU writes), builds the
   * estimator grid, runs the vendored runtime estimator and its temporal
   * filter, and returns the normalised depth value \c dc of the plane in
   * the depth buffer's own convention.
   *
   * Threading: \c sample is meant to run on the CS thread, as one more
   * \c EmitCs lambda in \c D3D11SwapChain::PresentImage; \c poll runs on
   * the thread that calls Present. The ring hands slots between the two
   * with acquire/release atomics; the estimator state is poll-thread only.
   * The parameter setters are not synchronised: set them before use.
   */
  class DxvkStereoAutoConv {

  public:

    /// Grid the reduction produces (M3-AUTOCONV-DESIGN §4)
    constexpr static uint32_t GridWidth  = 64u;
    constexpr static uint32_t GridHeight = 36u;
    /// Staging slots in flight
    constexpr static uint32_t RingSize   = 3u;

    /// Depth convention, as detected by the context (task B, §2)
    constexpr static uint32_t ModeUndetected = 0u;
    constexpr static uint32_t ModeReverseZ   = 1u;
    constexpr static uint32_t ModeForwardZ   = 2u;

    explicit DxvkStereoAutoConv(const Rc<DxvkDevice>& device);

    ~DxvkStereoAutoConv();

    DxvkStereoAutoConv             (const DxvkStereoAutoConv&) = delete;
    DxvkStereoAutoConv& operator = (const DxvkStereoAutoConv&) = delete;

    /**
     * \brief Records one depth reduction + readback, rate limited
     *
     * Does nothing when the sample period has not elapsed, when the ring
     * is full (the GPU is behind), when \c mode is undetected, or when the
     * image cannot be sampled. Must be called on the CS thread.
     * \param [in] ctx Context to record on (external rendering path)
     * \param [in] depth The picked scene depth image (layer 0 is read)
     * \param [in] mode 1 = reverse-Z, 2 = forward-Z, 0 = undetected
     */
    void sample(
            DxvkContext*          ctx,
      const Rc<DxvkImage>&        depth,
            uint32_t              mode);

    /**
     * \brief Consumes completed samples and advances the follower
     *
     * Call once per Present. Non-blocking: only slots whose staging
     * buffer the GPU has finished writing are read.
     * \param [out] dc Normalised depth value of the plane, in the depth
     *    buffer's own convention (§4: qmin + (1 - c)(qmax - qmin) for
     *    reverse-Z, 1 - that for forward-Z)
     * \param [out] mode Convention the value is expressed in
     * \param [out] stats Diagnostics for the INFO line and the ceiling
     * \returns \c true when \c dc is usable: the filter has locked, the
     *    convention is known and a sample arrived within the stale
     *    timeout. \c false means tier 3 (the fixed fallback).
     */
    bool poll(
            float&                dc,
            uint32_t&             mode,
            DxvkStereoAutoConvStats& stats);

    /**
     * \brief Sets the sample rate
     * \param [in] hz Samples per second, clamped to (0, 60]
     */
    void setRateHz(float hz);

    /**
     * \brief Sets the stale timeout
     *
     * \c poll returns \c false once no sample has been recorded for this
     * long (§0: "no scene depth picked for 2 s").
     */
    void setStaleTimeoutSeconds(float seconds);

    /**
     * \brief Estimator tunables (percentile, blend, far_exclude, ...)
     * Set before the first \c poll; read on the poll thread only.
     */
    u_lift_autoconv_params& estimatorParams() {
      return m_params;
    }

    /**
     * \brief Temporal filter tunables (tau, tau_cut, deadband, cut_jump, ...)
     */
    u_lift_autoconv_filter_params& filterParams() {
      return m_filterParams;
    }

    /**
     * \brief Selects the plane rule. Set before the first \c poll.
     */
    void setPlaneRule(DxvkStereoPlaneRule rule) {
      m_rule = rule;
    }

    /**
     * \brief Resets the temporal state (e.g. on a mode change)
     */
    void reset();

    /**
     * \brief Current time in nanoseconds on DXVK's high-resolution clock
     */
    static uint64_t nowNs();

  private:

    struct PushConstants {
      uint32_t width;
      uint32_t height;
      uint32_t mode;
      uint32_t reserved;
    };

    /// Mirrors block_t in dxvk_stereo_depth_reduce.comp
    struct Block {
      float     maxNearness;
      float     meanNearness;
      uint32_t  validCount;
      uint32_t  reserved;
    };

    constexpr static uint32_t BlockCount = GridWidth * GridHeight;
    constexpr static VkDeviceSize BufferSize = BlockCount * sizeof(Block);

    struct Slot {
      Rc<DxvkBuffer>      buffer;
      uint32_t            mode    = 0u;
      uint32_t            width   = 0u;
      uint32_t            height  = 0u;
      uint64_t            timeNs  = 0u;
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

    // Sample-thread state
    std::atomic<uint64_t>             m_periodNs      = { 125ull * 1000ull * 1000ull };
    std::atomic<uint64_t>             m_lastSampleNs  = { 0u };
    std::atomic<uint64_t>             m_staleNs       = { 2000ull * 1000ull * 1000ull };
    bool                              m_warnedUnsampleable = false;

    // Poll-thread state
    u_lift_autoconv_params            m_params        = { };
    u_lift_autoconv_filter_params     m_filterParams  = { };
    u_lift_autoconv_filter            m_filter        = { };
    u_lift_autoconv_estimate          m_lastEstimate  = { };
    u_lift_autoconv_grid              m_grid          = { };
    std::vector<float>                m_sortScratch;

    uint32_t                          m_mode          = ModeUndetected;
    float                             m_rangeMin      = 0.0f;
    float                             m_rangeMax      = 0.0f;
    float                             m_nearH         = 0.0f;
    float                             m_farH          = 0.0f;
    uint32_t                          m_depthWidth    = 0u;
    uint32_t                          m_depthHeight   = 0u;
    uint64_t                          m_lastMeasureNs = 0u;

    // Stereographer rule (poll-thread state). The followed quantity is the
    // plane's distance in units of 1 / nearness, so a change of the frame's
    // depth range does not move the plane by itself.
    struct WeightedSample {
      float q;
      float w;
    };

    struct DistanceFollower {
      bool      have        = false;
      double    x           = 0.0;
      double    v           = 0.0;
      double    target      = 0.0;
      bool      fast        = false;
      float     fastElapsed = 0.0f;
      uint64_t  lastNs      = 0u;
      float     hist[3]     = { };
      uint32_t  histCount   = 0u;
      uint32_t  cuts        = 0u;
      uint32_t  measurements = 0u;
      uint32_t  held        = 0u;
      float     share       = 0.0f;
      uint32_t  samples     = 0u;
    };

    DxvkStereoPlaneRule               m_rule          = DxvkStereoPlaneRule::Stereographer;
    std::vector<WeightedSample>       m_weighted;
    DistanceFollower                  m_follow;
    float                             m_nearQ         = 0.0f;
    float                             m_farQ          = 0.0f;

    void measureStereographer(
      const Block*                blocks);

    bool stepStereographer(
            uint64_t              nowNs,
            float&                planeNearness);

    void createPipeline();

    void createBuffers();

    bool prepareImage(
            DxvkContext*          ctx,
      const Rc<DxvkImage>&        depth);

    void processSlot(
            Slot&                 slot,
            uint64_t              nowNs);

    static float planeNearness(
            float                 convergence,
            float                 rangeMin,
            float                 rangeMax);

  };

}
