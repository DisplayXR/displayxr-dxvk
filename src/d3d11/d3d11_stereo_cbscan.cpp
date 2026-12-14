#include "d3d11_stereo_cbscan.h"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <tuple>

#include "../util/log/log.h"
#include "../util/util_env.h"
#include "../util/util_string.h"

namespace dxvk {

  namespace {

    struct ScanState {
      bool        init    = false;
      bool        enabled = false;
      std::string dumpDir;
      uint32_t    logged  = 0;
      std::mutex  mutex;
      std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;  // (bufferSize, offset, transposed)
      std::set<uint32_t> dumped;                                 // buffer sizes dumped
    };

    ScanState& state() {
      static ScanState s;
      if (!s.init) {
        s.init = true;
        s.enabled = env::getEnvVar("DXVK_STEREO_CBSCAN") == "1";
        s.dumpDir = env::getEnvVar("DXVK_STEREO_CBSCAN_DIR");
      }
      return s;
    }

    bool isSmall(float v, float eps) { return std::fabs(v) < eps; }

    // m[r][c] in the order the 16 floats are laid out in memory. A perspective
    // projection in row-vector convention (clip = v * M) has column 3 = (0,0,+-1,0):
    // w_clip = +-z_view; in column-vector convention the same holds for row 3.
    bool isPerspective(const float* f, bool transposed) {
      auto m = [&] (int r, int c) { return transposed ? f[c * 4 + r] : f[r * 4 + c]; };

      for (int i = 0; i < 16; i++) {
        if (!std::isfinite(f[i]))
          return false;
      }

      if (!isSmall(m(0, 3), 1e-5f) || !isSmall(m(1, 3), 1e-5f) || !isSmall(m(3, 3), 1e-5f))
        return false;
      if (std::fabs(std::fabs(m(2, 3)) - 1.0f) > 1e-4f)
        return false;
      if (std::fabs(m(0, 0)) < 0.05f || std::fabs(m(1, 1)) < 0.05f)
        return false;
      if (!isSmall(m(0, 1), 1e-3f) || !isSmall(m(1, 0), 1e-3f))
        return false;
      if (isSmall(m(3, 2), 1e-7f))
        return false;
      return true;
    }

  }


  bool stereoCbScanEnabled() {
    return state().enabled;
  }


  void stereoCbScan(
    const void*                       pBufferId,
          uint32_t                    bufferSize,
          uint32_t                    offset,
    const void*                       pData,
          uint32_t                    length,
    const char*                       pPath) {
    ScanState& s = state();

    if (!s.enabled || !pData || length < 64)
      return;

    const auto* bytes = reinterpret_cast<const uint8_t*>(pData);
    bool hit = false;

    std::lock_guard<std::mutex> lock(s.mutex);

    // DXVK_STEREO_CBSCAN_ALL=1: dump uploads 300 to 315 of every distinct buffer
    // size (mid-run, past start-up), for layouts the scan cannot see
    static int dumpAll = -1;
    static std::map<uint32_t, uint32_t> uploads;
    if (dumpAll < 0)
      dumpAll = env::getEnvVar("DXVK_STEREO_CBSCAN_ALL") == "1" ? 1 : 0;
    uint32_t uploadIndex = dumpAll && uploads.size() < 256u ? ++uploads[bufferSize] : 0u;
    if (dumpAll && !s.dumpDir.empty() && uploadIndex >= 300u && uploadIndex < 316u) {
      std::string path = str::format(s.dumpDir, "/all_", bufferSize, "_", uploadIndex - 300u, ".bin");
      if (FILE* fp = std::fopen(path.c_str(), "wb")) {
        std::fwrite(pData, 1, length, fp);
        std::fclose(fp);
      }
    }

    for (uint32_t o = 0; o + 64 <= length; o += 16) {
      float f[16];
      std::memcpy(f, bytes + o, sizeof(f));

      for (uint32_t t = 0; t < 2; t++) {
        if (!isPerspective(f, t != 0))
          continue;

        hit = true;
        auto key = std::make_tuple(bufferSize, offset + o, t);

        if (s.seen.insert(key).second && s.logged < 400) {
          s.logged++;
          Logger::info(str::format("stereo cbscan: ", pPath, " buffer ", pBufferId,
            " size ", bufferSize, " +", offset + o, t ? " (transposed)" : " (memory order)",
            ": [", f[0], " ", f[1], " ", f[2], " ", f[3], " | ", f[4], " ", f[5], " ", f[6], " ", f[7],
            " | ", f[8], " ", f[9], " ", f[10], " ", f[11], " | ", f[12], " ", f[13], " ", f[14], " ", f[15], "]"));
        }
      }
    }

    // Targeted dumps: DXVK_STEREO_CBSCAN_DUMPOFF=<byte offset> dumps (up to 6) whole uploads whose
    // matrix at that offset is a true perspective in memory order (m[2][3] = +-1, m[3][3] = 0).
    static int dumpOff = -2;
    static uint32_t targeted = 0;
    if (dumpOff == -2) {
      std::string v = env::getEnvVar("DXVK_STEREO_CBSCAN_DUMPOFF");
      dumpOff = v.empty() ? -1 : std::atoi(v.c_str());
    }
    if (dumpOff >= 0 && !s.dumpDir.empty() && targeted < 6 && uint32_t(dumpOff) + 64 <= length) {
      float g[16];
      std::memcpy(g, bytes + dumpOff, sizeof(g));
      if (isPerspective(g, false) && std::fabs(g[15]) < 1e-5f) {
        std::string path = str::format(s.dumpDir, "/persp_", bufferSize, "_", targeted, ".bin");
        if (FILE* fp = std::fopen(path.c_str(), "wb")) {
          std::fwrite(pData, 1, length, fp);
          std::fclose(fp);
          Logger::info(str::format("stereo cbscan: perspective upload dumped to ", path));
        }
        targeted++;
      }
      return;
    }

    if (hit && !s.dumpDir.empty() && s.dumped.insert(bufferSize).second && s.dumped.size() <= 32) {
      std::string path = str::format(s.dumpDir, "/cb_", bufferSize, "_off", offset, ".bin");
      if (FILE* fp = std::fopen(path.c_str(), "wb")) {
        std::fwrite(pData, 1, length, fp);
        std::fclose(fp);
        Logger::info(str::format("stereo cbscan: dumped ", length, " bytes to ", path));
      }
    }
  }

}
