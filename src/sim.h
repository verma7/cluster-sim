#pragma once
// Discrete-event simulation and snapshot packing experiments.

#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "core.h"
#include "metrics.h"
#include "policy.h"

// ---------------------------------------------------------- discrete event

struct EventCfg {
  Policy policy = Policy::BestFit;
  PickCfg pick;
  uint64_t seed = 1;
  int pending_scan_limit = 200;  // stop retrying pending tasks after this
                                 // many consecutive scoring-scan failures per
                                 // event (cheap prefilter skips don't count)
  std::string util_csv;            // if set, write time,used_cpu,used_mem rows
  double util_dt = 60.0;           // seconds between samples
  // Utilization is averaged over a measurement window that skips the initial
  // warmup fraction of the arrival span and ends at the last arrival, so the
  // empty-cluster ramp-up and post-arrival drain-out don't dilute it.
  double warmup_frac = 0.25;
  bool measure_full_run = false;   // true = average over the whole run instead
  // Borg-style priority scheduling: pending tasks drain highest band first,
  // and a production/monitoring task (priority >= 9) that fits nowhere may
  // evict batch tasks (priority < 9; lowest-priority, largest-demand first,
  // on the machine needing the least eviction). Production tasks are never
  // evicted; victims re-queue and later resume their remaining duration.
  bool preempt = false;
};

struct EventResult {
  double avg_util_cpu = 0, avg_util_mem = 0;  // time-weighted allocated/cap
  double lat_p50 = 0, lat_p90 = 0, lat_p99 = 0;  // scheduling delay, seconds
  size_t scheduled = 0, unscheduled = 0;
  size_t peak_pending = 0;
  double horizon = 0;         // simulated seconds
  double wall_sec = 0;
  double placements_per_sec = 0;
  // Preemption-mode extras (first-placement latency split by band).
  size_t evictions = 0;
  size_t prod_count = 0, batch_count = 0;
  double prod_p50 = 0, prod_p99 = 0;
  double batch_p50 = 0, batch_p99 = 0;
};

EventResult run_event_sim(const Cluster& base, const std::vector<Task>& tasks,
                          const EventCfg& cfg);

// ------------------------------------------------------------- snapshot

// Place tasks (in the given order) onto c. Returns number placed.
size_t pack(Cluster* c, const std::vector<Task>& tasks, Policy p,
            std::mt19937* rng, const PickCfg& cfg);

// Single Monte Carlo trials of the 2014-paper experiments. Deterministic in
// (seed, trial); independent across trials, so callers can schedule them on
// a thread pool at any granularity.

// Cluster compaction (metric 4): smallest fraction of the cluster's machines
// (random subset, binary search) onto which the whole workload still packs.
// Lower = better packing.
double compaction_trial(const Cluster& base, const std::vector<Task>& tasks,
                        Policy p, const PickCfg& cfg, uint64_t seed,
                        int trial);

// Workload inflation (metric 3): largest multiplier lambda such that the
// inflated workload still fully packs on the full cluster (binary search).
// Higher = better. Two inflation modes:
//   scale (clone=false): every task's demand is multiplied by lambda —
//     capped by the largest task vs the largest machine (whales bind it).
//   clone (clone=true): horizontal scaling — pack round(lambda * N) tasks
//     drawn cyclically from the shuffled workload (task sizes unchanged).
double inflation_trial(const Cluster& base, const std::vector<Task>& tasks,
                       Policy p, const PickCfg& cfg, uint64_t seed, int trial,
                       double hi = 8.0, bool clone = false);

// Medians over `trials` runs of the above, parallelized across `threads`.
double compaction_ratio(const Cluster& base, const std::vector<Task>& tasks,
                        Policy p, const PickCfg& cfg, int trials,
                        uint64_t seed, int threads);
double inflation_limit(const Cluster& base, const std::vector<Task>& tasks,
                       Policy p, const PickCfg& cfg, int trials, uint64_t seed,
                       int threads, double hi = 8.0);
