#pragma once
// Packing-quality metrics, following "Evaluating job packing in
// warehouse-scale computing" (Verma, Korupolu, Wilkes; IEEE Cluster 2014).

#include <vector>

#include "core.h"

struct SnapMetrics {
  double util_cpu = 0;    // allocated CPU / total CPU capacity
  double util_mem = 0;
  long holes = 0;         // number of standard slots that fit in free space
  long empty_slots = 0;   // slots that would fit in a completely empty cluster
  double strand_cpu = 0;  // fraction of free CPU on machines that cannot host
                          // even one standard slot (stranded)
  double strand_mem = 0;
  double free_cpu = 0;    // total free CPU (normalized units)
  double free_mem = 0;
};

// Compute utilization / hole-filling / stranding for the current cluster
// state, using `slot` as the standard task size.
SnapMetrics snapshot_metrics(const Cluster& c, Res slot);

// p in [0,100]. Sorts v in place. Returns 0 for empty input.
double percentile(std::vector<double>& v, double p);
