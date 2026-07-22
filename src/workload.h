#pragma once
// Workload sources: synthetic generator and Google 2011 v2 trace loader.

#include <cstdint>
#include <string>
#include <vector>

#include "core.h"

struct SynthCfg {
  int machines = 2000;
  double rho = 0.70;      // target steady-state allocated fraction of CPU
  double hours = 6.0;     // arrival horizon
  uint64_t seed = 1;
  size_t max_tasks = 5'000'000;
};

// Heterogeneous machines (mix of shapes echoing the 2011 trace) plus tasks
// with correlated lognormal CPU/mem demands, lognormal durations, and Poisson
// arrivals calibrated so steady-state allocated CPU ~= rho * capacity.
Workload gen_synth(const SynthCfg& cfg);

// Load Google 2011 v2 trace from a directory containing machine_events/ and
// task_events/ subdirectories of part-*.csv[.gz] files. Reads parts in order
// and stops adding new tasks once max_tasks is reached.
Workload load_trace(const std::string& dir, size_t max_tasks);

// Time (seconds) at which the number of concurrently running tasks peaks.
double peak_alive_time(const std::vector<Task>& tasks);

// Tasks whose [arrival, arrival+duration) interval covers time t.
std::vector<Task> alive_at(const std::vector<Task>& tasks, double t);
