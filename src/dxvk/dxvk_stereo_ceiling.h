#pragma once

#include <cstdint>

namespace dxvk {

  /**
   * \brief Between-eye disparity spread, as fractions of the image width
   *
   * M3-AUTOCONV-DESIGN §6b: with the clip shift x += sep * (w - w_c) the
   * between-eye disparity of content at nearness q is
   * (sepR - sepL) * (1 - q / q_c) in NDC; NDC spans 2, so the fraction
   * of the width is half of that. \c behind is the far end's disparity
   * (q_far, behind the plane), \c inFront the near end's (q_near).
   */
  struct DxvkStereoSpread {
    /// Disparity of the nearest content, in front of the plane (>= 0)
    float inFront = 0.0f;
    /// Disparity of the farthest content, behind the plane (>= 0)
    float behind  = 0.0f;
    /// inFront + behind
    float total   = 0.0f;
  };


  /**
   * \brief Disparity budgets, as fractions of the image width
   *
   * Defaults from the clean gain-0.3 run (§6b): 6 % behind, 6 % in front,
   * 12 % total. 0 switches that term off.
   */
  struct DxvkStereoCeilingBudget {
    float total  = 0.12f;
    float behind = 0.06f;
    float front  = 0.06f;
  };


  /**
   * \brief Disparity ceiling (M3-AUTOCONV-DESIGN §6b)
   *
   * A safety limit over every separation source: scales the separation
   * down so the scene's disparity spread stays inside the budget. The
   * target s* = min(1, B_total / spread, B_behind / behind, B_front / front)
   * is followed with the convergence follower's critically damped spring
   * (tau 1.5 s, the short tau_cut after a confirmed cut), clamped to
   * (0, 1] so it never exceeds the user's gain. Hysteresis: engages at
   * s* < 0.97, releases once every spread is below 0.9 x its budget.
   *
   * The owner (task C) computes the spread from the auto-convergence
   * stats with \ref computeSpread, calls \ref update once per Present and
   * multiplies the returned scale into the pushed sepL / sepR.
   */
  class DxvkStereoCeiling {

  public:

    explicit DxvkStereoCeiling(
      const DxvkStereoCeilingBudget& budget = DxvkStereoCeilingBudget());

    ~DxvkStereoCeiling();

    /**
     * \brief Computes the spread from the separation and the nearness range
     *
     * \param [in] sepL Left-eye clip shift per unit of w (negative)
     * \param [in] sepR Right-eye clip shift per unit of w
     * \param [in] qNear Raw nearness of the nearest content (p98)
     * \param [in] qFar Raw nearness of the farthest content (p2)
     * \param [in] qPlane Raw nearness of the delivered plane (q_c)
     * \returns The spread; all zero when the plane is degenerate
     */
    static DxvkStereoSpread computeSpread(
            float               sepL,
            float               sepR,
            float               qNear,
            float               qFar,
            float               qPlane);

    /**
     * \brief Advances the ceiling by one frame
     *
     * \param [in] spread Current disparity spread
     * \param [in] cuts The auto-convergence filter's cut counter; a
     *    change switches the follower to the short time constant
     * \param [in] dtSeconds Time since the previous update
     * \returns The separation scale to apply, in (0, 1]
     */
    float update(
      const DxvkStereoSpread&   spread,
            uint32_t            cuts,
            float               dtSeconds);

    /**
     * \brief Whether the ceiling is currently limiting the separation
     */
    bool engaged() const {
      return m_engaged;
    }

    /**
     * \brief Last applied scale
     */
    float scale() const {
      return m_scale;
    }

    /**
     * \brief Scale the follower is heading for (s*, or 1 when released)
     */
    float target() const {
      return m_target;
    }

    /**
     * \brief Spread seen by the last update
     */
    const DxvkStereoSpread& lastSpread() const {
      return m_lastSpread;
    }

    /**
     * \brief Consumes an engage / release edge
     *
     * \c true once per transition since the last call; \c nowEngaged
     * says which way. This is what the owner's INFO line keys on.
     */
    bool takeTransition(bool& nowEngaged);

    /**
     * \brief Budgets
     */
    const DxvkStereoCeilingBudget& budget() const {
      return m_budget;
    }

    void setBudget(const DxvkStereoCeilingBudget& budget) {
      m_budget = budget;
    }

    /**
     * \brief Follower time constants, seconds
     */
    void setTimeConstants(float tau, float tauCut);

    /**
     * \brief Back to released, scale 1, no cut history
     */
    void reset();

  private:

    constexpr static float EngageBelow   = 0.97f;
    constexpr static float ReleaseFactor = 0.90f;
    constexpr static float ScaleFloor    = 1.0e-3f;
    constexpr static float FastDoneDelta = 0.01f;
    constexpr static float FastMaxSec    = 0.4f;
    constexpr static float DtMaxSec      = 0.5f;

    DxvkStereoCeilingBudget m_budget;

    float     m_tau         = 1.5f;
    float     m_tauCut      = 0.05f;

    bool      m_engaged     = false;
    bool      m_transition  = false;
    float     m_scale       = 1.0f;
    float     m_velocity    = 0.0f;
    float     m_target      = 1.0f;

    bool      m_fast        = false;
    float     m_fastElapsed = 0.0f;
    bool      m_haveCuts    = false;
    uint32_t  m_lastCuts    = 0u;

    DxvkStereoSpread m_lastSpread;

    float computeTarget(const DxvkStereoSpread& spread) const;

    bool withinRelease(const DxvkStereoSpread& spread) const;

  };

}
