#include "metrics.h"

#include <algorithm>
#include <cmath>

SnapMetrics snapshot_metrics(const Cluster& c, Res slot) {
  SnapMetrics m;
  double used_cpu = 0, used_mem = 0, cap_cpu = 0, cap_mem = 0;
  double stranded_cpu = 0, stranded_mem = 0;
  for (int i = 0; i < c.n(); ++i) {
    cap_cpu += c.cap_cpu[i];
    cap_mem += c.cap_mem[i];
    used_cpu += c.cap_cpu[i] - c.free_cpu[i];
    used_mem += c.cap_mem[i] - c.free_mem[i];
    m.free_cpu += c.free_cpu[i];
    m.free_mem += c.free_mem[i];
    long s = (long)std::min(std::floor(c.free_cpu[i] / slot.cpu),
                            std::floor(c.free_mem[i] / slot.mem));
    m.holes += s;
    m.empty_slots += (long)std::min(std::floor(c.cap_cpu[i] / slot.cpu),
                                    std::floor(c.cap_mem[i] / slot.mem));
    if (s == 0) {  // machine can't host a single slot: leftovers are stranded
      stranded_cpu += c.free_cpu[i];
      stranded_mem += c.free_mem[i];
    }
  }
  m.util_cpu = cap_cpu > 0 ? used_cpu / cap_cpu : 0;
  m.util_mem = cap_mem > 0 ? used_mem / cap_mem : 0;
  m.strand_cpu = m.free_cpu > 0 ? stranded_cpu / m.free_cpu : 0;
  m.strand_mem = m.free_mem > 0 ? stranded_mem / m.free_mem : 0;
  return m;
}

double percentile(std::vector<double>& v, double p) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  double idx = p / 100.0 * (v.size() - 1);
  size_t lo = (size_t)idx;
  size_t hi = std::min(lo + 1, v.size() - 1);
  double frac = idx - lo;
  return v[lo] * (1 - frac) + v[hi] * frac;
}
