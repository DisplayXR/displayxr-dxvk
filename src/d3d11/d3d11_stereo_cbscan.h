#pragma once

#include <cstddef>
#include <cstdint>

namespace dxvk {

  /**
   * \brief Constant-buffer discovery scan (stereo option A, step 1)
   *
   * Enabled with DXVK_STEREO_CBSCAN=1. Searches uploaded constant
   * buffer contents for 4x4 perspective-projection matrices and logs
   * where they are, so that the engine's per-view uniform buffer and
   * the layout of its camera fields can be identified without any
   * knowledge of the engine. Optionally dumps the raw bytes of each
   * distinct matching buffer size once to DXVK_STEREO_CBSCAN_DIR.
   * Diagnostic only: it never modifies data.
   */
  void stereoCbScan(
    const void*                       pBufferId,
          uint32_t                    bufferSize,
          uint32_t                    offset,
    const void*                       pData,
          uint32_t                    length,
    const char*                       pPath);

  /**
   * \brief Whether the scan is enabled
   */
  bool stereoCbScanEnabled();

}
