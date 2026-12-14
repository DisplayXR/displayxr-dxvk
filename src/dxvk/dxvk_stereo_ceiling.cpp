#include "dxvk_stereo_ceiling.h"

#include <algorithm>
#include <cmath>

namespace dxvk {

  DxvkStereoCeiling::DxvkStereoCeiling(const DxvkStereoCeilingBudget& budget)
  : m_budget(budget) {

  }


  DxvkStereoCeiling::~DxvkStereoCeiling() {

  }


  DxvkStereoSpread DxvkStereoCeiling::computeSpread(
          float               sepL,
          float               sepR,
          float               qNear,
          float               qFar,
          float               qPlane) {
    DxvkStereoSpread spread;

    if (!(qPlane > 0.0f) || !std::isfinite(qPlane)
     || !std::isfinite(qNear) || !std::isfinite(qFar))
      return spread;

    // Half the between-eye separation: NDC spans 2 units of width.
    float halfSep = 0.5f * std::abs(sepR - sepL);

    // §6b: behind = ½(sepR−sepL)(1 − q_far/q_c), front = ½(sepR−sepL)(q_near/q_c − 1)
    spread.behind  = std::max(0.0f, halfSep * (1.0f - qFar / qPlane));
    spread.inFront = std::max(0.0f, halfSep * (qNear / qPlane - 1.0f));
    spread.total   = spread.behind + spread.inFront;
    return spread;
  }


  float DxvkStereoCeiling::computeTarget(const DxvkStereoSpread& spread) const {
    float s = 1.0f;

    if (m_budget.total > 0.0f && spread.total > 0.0f)
      s = std::min(s, m_budget.total / spread.total);

    if (m_budget.behind > 0.0f && spread.behind > 0.0f)
      s = std::min(s, m_budget.behind / spread.behind);

    if (m_budget.front > 0.0f && spread.inFront > 0.0f)
      s = std::min(s, m_budget.front / spread.inFront);

    if (!std::isfinite(s))
      s = 1.0f;

    return std::clamp(s, ScaleFloor, 1.0f);
  }


  bool DxvkStereoCeiling::withinRelease(const DxvkStereoSpread& spread) const {
    bool ok = true;

    if (m_budget.total > 0.0f)
      ok = ok && spread.total < ReleaseFactor * m_budget.total;

    if (m_budget.behind > 0.0f)
      ok = ok && spread.behind < ReleaseFactor * m_budget.behind;

    if (m_budget.front > 0.0f)
      ok = ok && spread.inFront < ReleaseFactor * m_budget.front;

    return ok;
  }


  float DxvkStereoCeiling::update(
    const DxvkStereoSpread&   spread,
          uint32_t            cuts,
          float               dtSeconds) {
    m_lastSpread = spread;

    float star = computeTarget(spread);

    // Hysteresis: engage at s* < 0.97, release once every spread sits
    // below 0.9 x its budget, so a scene hovering at the limit does not
    // flicker the gain.
    if (!m_engaged) {
      if (star < EngageBelow) {
        m_engaged = true;
        m_transition = true;
      }
    } else if (withinRelease(spread)) {
      m_engaged = false;
      m_transition = true;
    }

    m_target = m_engaged ? star : 1.0f;

    // A confirmed cut in the convergence filter: follow fast, as it does.
    if (!m_haveCuts) {
      m_haveCuts = true;
      m_lastCuts = cuts;
    } else if (cuts != m_lastCuts) {
      m_lastCuts = cuts;
      m_fast = true;
      m_fastElapsed = 0.0f;
    }

    float dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, DtMaxSec) : 0.0f;

    float tau = m_fast
      ? (m_tauCut > 0.0f ? m_tauCut : 0.05f)
      : (m_tau    > 0.0f ? m_tau    : 1.5f);

    // Exact critically damped spring (u_lift_autoconv_filter_step):
    // y = x − target, y(t) = (y0 + (v0 + w y0) t) e^{−wt},
    // v(t) = (v0 − w (v0 + w y0) t) e^{−wt}. No overshoot from rest.
    double w  = 1.0 / double(tau);
    double y0 = double(m_scale) - double(m_target);
    double v0 = double(m_velocity);
    double k  = v0 + w * y0;
    double e  = std::exp(-w * double(dt));
    double y  = (y0 + k * double(dt)) * e;
    double v  = (v0 - w * k * double(dt)) * e;

    // One-way: never above the user's gain.
    m_scale = std::clamp(float(double(m_target) + y), ScaleFloor, 1.0f);
    m_velocity = float(v);

    if (m_fast) {
      m_fastElapsed += dt;

      if (std::abs(m_scale - m_target) < FastDoneDelta || m_fastElapsed > FastMaxSec) {
        m_fast = false;
        // Drop the fast follower's speed before the slow spring takes over.
        m_velocity = 0.0f;
      }
    }

    return m_scale;
  }


  bool DxvkStereoCeiling::takeTransition(bool& nowEngaged) {
    nowEngaged = m_engaged;

    bool result = m_transition;
    m_transition = false;
    return result;
  }


  void DxvkStereoCeiling::setTimeConstants(float tau, float tauCut) {
    if (tau > 0.0f && std::isfinite(tau))
      m_tau = tau;

    if (tauCut > 0.0f && std::isfinite(tauCut))
      m_tauCut = tauCut;
  }


  void DxvkStereoCeiling::reset() {
    m_engaged     = false;
    m_transition  = false;
    m_scale       = 1.0f;
    m_velocity    = 0.0f;
    m_target      = 1.0f;
    m_fast        = false;
    m_fastElapsed = 0.0f;
    m_haveCuts    = false;
    m_lastCuts    = 0u;
    m_lastSpread  = DxvkStereoSpread();
  }

}
