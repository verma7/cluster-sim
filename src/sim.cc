#include "sim.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <numeric>
#include <queue>

#include "pool.h"

// ---------------------------------------------------------- discrete event

namespace {
struct Finish {
  double t;
  int machine;
  Res d;
  bool operator>(const Finish& o) const { return t > o.t; }
};

constexpr int16_t kProdPrio = 9;  // production/monitoring band threshold

EventResult run_event_sim_preempt(const Cluster& base,
                                  const std::vector<Task>& tasks_in,
                                  const EventCfg& cfg);
}  // namespace

EventResult run_event_sim(const Cluster& base, const std::vector<Task>& tasks_in,
                          const EventCfg& cfg) {
  if (cfg.preempt) return run_event_sim_preempt(base, tasks_in, cfg);
  auto wall_start = std::chrono::steady_clock::now();

  Cluster c = base;
  c.reset();
  std::vector<Task> tasks = tasks_in;
  std::sort(tasks.begin(), tasks.end(),
            [](const Task& a, const Task& b) { return a.arrival < b.arrival; });

  std::mt19937 rng((uint32_t)cfg.seed);
  std::priority_queue<Finish, std::vector<Finish>, std::greater<Finish>> finishes;
  std::vector<size_t> pending;  // task indices, FIFO order
  std::vector<double> latencies;
  latencies.reserve(tasks.size());

  EventResult res;
  const double cap_cpu = c.total_cap_cpu(), cap_mem = c.total_cap_mem();
  double used_cpu = 0, used_mem = 0;      // currently allocated
  double acc_cpu = 0, acc_mem = 0;        // time-integrals of allocated
  double t_cur = tasks.empty() ? 0 : tasks[0].arrival;
  const double t_start = t_cur;
  const double t_last_arrival = tasks.empty() ? 0 : tasks.back().arrival;
  double meas_lo = t_start + cfg.warmup_frac * (t_last_arrival - t_start);
  double meas_hi = t_last_arrival;
  if (cfg.measure_full_run) {
    meas_lo = t_start;
    meas_hi = 1e300;
  }

  FILE* util_f = nullptr;
  double next_sample = t_cur;
  long util_rows = 0;
  const long kMaxUtilRows = 400000;  // hard cap: a corrupt timestamp must
                                     // never turn the series into a disk-filler
  if (!cfg.util_csv.empty()) {
    util_f = std::fopen(cfg.util_csv.c_str(), "w");
    if (util_f) std::fprintf(util_f, "time_s,util_cpu,util_mem,pending\n");
  }

  // Pending-queue retries happen many times per task under load; skip the
  // full-scan fallback there when sampling is enabled (a task that misses
  // this round is retried on the next event anyway).
  PickCfg retry_pick = cfg.pick;
  retry_pick.full_scan_fallback = false;

  // Upper bounds on per-dimension max free, maintained incrementally so the
  // pending-drain prefilter never scans all machines per event. Placements
  // only shrink free (bound stays valid but goes stale-high, costing at most
  // extra scoring attempts); finishes grow free and update the bound in
  // O(1). An exact recompute every 4096 drains sheds the staleness.
  float max_fc_ub = 0, max_fm_ub = 0;
  auto recompute_ub = [&] {
    max_fc_ub = 0;
    max_fm_ub = 0;
    for (int i = 0; i < c.n(); ++i) {
      max_fc_ub = std::max(max_fc_ub, c.free_cpu[i]);
      max_fm_ub = std::max(max_fm_ub, c.free_mem[i]);
    }
  };
  recompute_ub();
  int drains_since_exact = 0;

  auto try_place = [&](size_t ti, double now, const PickCfg& pick) -> bool {
    int m = pick_machine(c, tasks[ti].d, cfg.policy, rng, pick);
    if (m < 0) return false;
    c.place(m, tasks[ti].d);
    used_cpu += tasks[ti].d.cpu;
    used_mem += tasks[ti].d.mem;
    finishes.push({now + tasks[ti].duration, m, tasks[ti].d});
    latencies.push_back(now - tasks[ti].arrival);
    ++res.scheduled;
    return true;
  };

  auto drain_pending = [&](double now) {
    if (pending.empty()) return;
    if (++drains_since_exact >= 4096) {
      recompute_ub();
      drains_since_exact = 0;
    }
    // Cheap prefilter: a task larger than the per-dimension max-free upper
    // bound cannot fit anywhere, so skip it without a scoring scan.
    size_t fails = 0, kept = 0;
    for (size_t j = 0; j < pending.size(); ++j) {
      Res d = tasks[pending[j]].d;
      if (fails >= (size_t)cfg.pending_scan_limit ||
          d.cpu > max_fc_ub + 1e-6f || d.mem > max_fm_ub + 1e-6f) {
        pending[kept++] = pending[j];
        continue;
      }
      if (try_place(pending[j], now, retry_pick)) {
        fails = 0;
      } else {
        pending[kept++] = pending[j];
        ++fails;
      }
    }
    pending.resize(kept);
  };

  size_t ti = 0;
  const size_t n = tasks.size();
  while (ti < n || !finishes.empty()) {
    double t_next = 1e300;
    if (ti < n) t_next = tasks[ti].arrival;
    if (!finishes.empty()) t_next = std::min(t_next, finishes.top().t);

    // Advance time, integrating allocation and sampling the CSV series.
    if (t_next > t_cur) {
      if (util_f) {
        while (next_sample < t_next && util_rows < kMaxUtilRows) {
          std::fprintf(util_f, "%.1f,%.6f,%.6f,%zu\n", next_sample - t_start,
                       used_cpu / cap_cpu, used_mem / cap_mem, pending.size());
          next_sample += cfg.util_dt;
          ++util_rows;
        }
        if (util_rows >= kMaxUtilRows && next_sample < t_next) {
          std::fprintf(stderr, "util csv: sample cap reached, truncating\n");
          std::fclose(util_f);
          util_f = nullptr;
        }
      }
      double dt = std::min(t_next, meas_hi) - std::max(t_cur, meas_lo);
      if (dt > 0) {
        acc_cpu += used_cpu * dt;
        acc_mem += used_mem * dt;
      }
      t_cur = t_next;
    }

    bool freed = false;
    while (!finishes.empty() && finishes.top().t <= t_cur) {
      const Finish& f = finishes.top();
      c.remove(f.machine, f.d);
      max_fc_ub = std::max(max_fc_ub, c.free_cpu[f.machine]);
      max_fm_ub = std::max(max_fm_ub, c.free_mem[f.machine]);
      used_cpu -= f.d.cpu;
      used_mem -= f.d.mem;
      finishes.pop();
      freed = true;
    }
    bool arrived = false;
    while (ti < n && tasks[ti].arrival <= t_cur) {
      if (!pending.empty() || !try_place(ti, t_cur, cfg.pick))
        pending.push_back(ti);
      ++ti;
      arrived = true;
    }
    if (freed || (arrived && !pending.empty())) drain_pending(t_cur);
    res.peak_pending = std::max(res.peak_pending, pending.size());
  }

  if (util_f) std::fclose(util_f);

  res.unscheduled = pending.size();
  res.horizon = t_cur - t_start;
  double meas_span = std::min(t_cur, meas_hi) - meas_lo;
  if (meas_span > 0) {
    res.avg_util_cpu = acc_cpu / (meas_span * cap_cpu);
    res.avg_util_mem = acc_mem / (meas_span * cap_mem);
  }
  res.lat_p50 = percentile(latencies, 50);
  res.lat_p90 = percentile(latencies, 90);
  res.lat_p99 = percentile(latencies, 99);
  res.wall_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                               wall_start).count();
  if (res.wall_sec > 0) res.placements_per_sec = res.scheduled / res.wall_sec;
  return res;
}

// ------------------------------------------------- preemptive event engine

namespace {

EventResult run_event_sim_preempt(const Cluster& base,
                                  const std::vector<Task>& tasks_in,
                                  const EventCfg& cfg) {
  auto wall_start = std::chrono::steady_clock::now();

  Cluster c = base;
  c.reset();
  std::vector<Task> tasks = tasks_in;  // durations mutate when victims resume
  std::sort(tasks.begin(), tasks.end(),
            [](const Task& a, const Task& b) { return a.arrival < b.arrival; });

  std::mt19937 rng((uint32_t)cfg.seed);
  PickCfg retry_pick = cfg.pick;
  retry_pick.full_scan_fallback = false;

  // Running-task registry with per-machine lists (O(1) detach) and lazily
  // deleted finish-heap entries.
  struct Run {
    size_t ti;
    int machine;
    Res d;
    int16_t prio;
    double end;
    int pos;  // index in mach_runs[machine]
    bool alive;
  };
  struct FinEv {
    double t;
    int64_t id;
    bool operator>(const FinEv& o) const { return t > o.t; }
  };
  std::vector<Run> runs;
  runs.reserve(tasks.size() + 1024);
  std::vector<std::vector<int64_t>> mach_runs(c.n());
  std::priority_queue<FinEv, std::vector<FinEv>, std::greater<FinEv>> finishes;

  // Per-machine batch (priority < kProdPrio) demand, maintained incrementally
  // so the preemption scan is O(machines), not O(running tasks).
  std::vector<float> evictable_cpu(c.n(), 0.f), evictable_mem(c.n(), 0.f);

  constexpr int kBands = 12;
  std::array<std::deque<size_t>, kBands> pend;
  size_t pend_total = 0;
  std::vector<uint8_t> first_placed(tasks.size(), 0);
  std::vector<double> lat_prod, lat_batch;

  EventResult res;
  const double cap_cpu = c.total_cap_cpu(), cap_mem = c.total_cap_mem();
  double used_cpu = 0, used_mem = 0, acc_cpu = 0, acc_mem = 0;
  double t_cur = tasks.empty() ? 0 : tasks[0].arrival;
  const double t_start = t_cur;
  const double t_last_arrival = tasks.empty() ? 0 : tasks.back().arrival;
  double meas_lo = t_start + cfg.warmup_frac * (t_last_arrival - t_start);
  double meas_hi = t_last_arrival;
  if (cfg.measure_full_run) {
    meas_lo = t_start;
    meas_hi = 1e300;
  }

  float max_fc_ub = 0, max_fm_ub = 0;
  auto recompute_ub = [&] {
    max_fc_ub = 0;
    max_fm_ub = 0;
    for (int i = 0; i < c.n(); ++i) {
      max_fc_ub = std::max(max_fc_ub, c.free_cpu[i]);
      max_fm_ub = std::max(max_fm_ub, c.free_mem[i]);
    }
  };
  recompute_ub();
  int drains_since_exact = 0;

  FILE* util_f = nullptr;
  double next_sample = t_cur;
  long util_rows = 0;
  const long kMaxUtilRows = 400000;
  if (!cfg.util_csv.empty()) {
    util_f = std::fopen(cfg.util_csv.c_str(), "w");
    if (util_f) std::fprintf(util_f, "time_s,util_cpu,util_mem,pending\n");
  }

  auto do_place = [&](size_t ti, int m, double now) {
    Res d = tasks[ti].d;
    c.place(m, d);
    used_cpu += d.cpu;
    used_mem += d.mem;
    int64_t id = (int64_t)runs.size();
    runs.push_back(Run{ti, m, d, tasks[ti].priority,
                       now + tasks[ti].duration, (int)mach_runs[m].size(),
                       true});
    mach_runs[m].push_back(id);
    finishes.push({runs[id].end, id});
    if (tasks[ti].priority < kProdPrio) {
      evictable_cpu[m] += d.cpu;
      evictable_mem[m] += d.mem;
    }
    if (!first_placed[ti]) {
      first_placed[ti] = 1;
      (tasks[ti].priority >= kProdPrio ? lat_prod : lat_batch)
          .push_back(now - tasks[ti].arrival);
      ++res.scheduled;
    }
  };

  // Removes a run from the cluster and its machine list (finish or evict).
  auto detach_run = [&](int64_t id) {
    Run& r = runs[id];
    r.alive = false;
    c.remove(r.machine, r.d);
    max_fc_ub = std::max(max_fc_ub, c.free_cpu[r.machine]);
    max_fm_ub = std::max(max_fm_ub, c.free_mem[r.machine]);
    used_cpu -= r.d.cpu;
    used_mem -= r.d.mem;
    if (r.prio < kProdPrio) {
      evictable_cpu[r.machine] =
          std::max(0.f, evictable_cpu[r.machine] - r.d.cpu);
      evictable_mem[r.machine] =
          std::max(0.f, evictable_mem[r.machine] - r.d.mem);
    }
    auto& list = mach_runs[r.machine];
    int pos = r.pos;
    list[pos] = list.back();
    runs[list[pos]].pos = pos;
    list.pop_back();
  };

  // Production task that fits nowhere: pick the feasible machine needing the
  // least eviction, evict batch runs (lowest priority, largest demand first)
  // until the task fits, and requeue victims with their remaining duration.
  auto try_preempt = [&](size_t ti, double now) -> bool {
    Res d = tasks[ti].d;
    int best_m = -1;
    float best_deficit = 1e30f;
    for (int m = 0; m < c.n(); ++m) {
      if (d.cpu > c.cap_cpu[m] + 1e-6f || d.mem > c.cap_mem[m] + 1e-6f)
        continue;
      if (c.free_cpu[m] + evictable_cpu[m] < d.cpu - 1e-6f ||
          c.free_mem[m] + evictable_mem[m] < d.mem - 1e-6f)
        continue;
      float deficit = std::max(0.f, d.cpu - c.free_cpu[m]) +
                      std::max(0.f, d.mem - c.free_mem[m]);
      if (deficit < best_deficit) {
        best_deficit = deficit;
        best_m = m;
      }
    }
    if (best_m < 0) return false;

    std::vector<int64_t> victims;
    for (int64_t id : mach_runs[best_m])
      if (runs[id].prio < kProdPrio) victims.push_back(id);
    std::sort(victims.begin(), victims.end(), [&](int64_t x, int64_t y) {
      if (runs[x].prio != runs[y].prio) return runs[x].prio < runs[y].prio;
      return runs[x].d.cpu + runs[x].d.mem > runs[y].d.cpu + runs[y].d.mem;
    });
    for (int64_t id : victims) {
      if (c.fits(best_m, d)) break;
      Run victim = runs[id];
      detach_run(id);
      tasks[victim.ti].duration = std::max(1.0, victim.end - now);
      pend[std::clamp<int>(victim.prio, 0, kBands - 1)].push_back(victim.ti);
      ++pend_total;
      ++res.evictions;
    }
    if (!c.fits(best_m, d)) return false;  // fp-epsilon corner; leave pending
    do_place(ti, best_m, now);
    return true;
  };

  auto try_place = [&](size_t ti, double now, const PickCfg& pick) -> bool {
    int m = pick_machine(c, tasks[ti].d, cfg.policy, rng, pick);
    if (m >= 0) {
      do_place(ti, m, now);
      return true;
    }
    if (tasks[ti].priority >= kProdPrio) return try_preempt(ti, now);
    return false;
  };

  auto drain_pending = [&](double now) {
    if (pend_total == 0) return;
    if (++drains_since_exact >= 4096) {
      recompute_ub();
      drains_since_exact = 0;
    }
    size_t fails = 0;
    for (int band = kBands - 1; band >= 0; --band) {
      auto& q = pend[band];
      size_t sz = q.size();
      for (size_t k = 0; k < sz; ++k) {
        size_t ti = q.front();
        q.pop_front();
        Res d = tasks[ti].d;
        bool skip = fails >= (size_t)cfg.pending_scan_limit ||
                    (d.cpu > max_fc_ub + 1e-6f || d.mem > max_fm_ub + 1e-6f);
        // Production tasks always get a real attempt (they can preempt).
        if (skip && band < kProdPrio) {
          q.push_back(ti);
          continue;
        }
        if (try_place(ti, now, band >= kProdPrio ? cfg.pick : retry_pick)) {
          --pend_total;
          fails = 0;
        } else {
          q.push_back(ti);
          ++fails;
        }
      }
    }
  };

  size_t ti = 0;
  const size_t n = tasks.size();
  while (true) {
    while (!finishes.empty() && !runs[finishes.top().id].alive)
      finishes.pop();  // lazily drop evicted runs
    if (ti >= n && finishes.empty()) break;

    double t_next = 1e300;
    if (ti < n) t_next = tasks[ti].arrival;
    if (!finishes.empty()) t_next = std::min(t_next, finishes.top().t);

    if (t_next > t_cur) {
      if (util_f) {
        while (next_sample < t_next && util_rows < kMaxUtilRows) {
          std::fprintf(util_f, "%.1f,%.6f,%.6f,%zu\n", next_sample - t_start,
                       used_cpu / cap_cpu, used_mem / cap_mem, pend_total);
          next_sample += cfg.util_dt;
          ++util_rows;
        }
        if (util_rows >= kMaxUtilRows && next_sample < t_next) {
          std::fclose(util_f);
          util_f = nullptr;
        }
      }
      double dt = std::min(t_next, meas_hi) - std::max(t_cur, meas_lo);
      if (dt > 0) {
        acc_cpu += used_cpu * dt;
        acc_mem += used_mem * dt;
      }
      t_cur = t_next;
    }

    bool freed = false;
    while (!finishes.empty() && finishes.top().t <= t_cur) {
      int64_t id = finishes.top().id;
      finishes.pop();
      if (!runs[id].alive) continue;
      detach_run(id);
      freed = true;
    }
    bool arrived = false;
    while (ti < n && tasks[ti].arrival <= t_cur) {
      pend[std::clamp<int>(tasks[ti].priority, 0, kBands - 1)].push_back(ti);
      ++pend_total;
      ++ti;
      arrived = true;
    }
    if (freed || arrived) drain_pending(t_cur);
    res.peak_pending = std::max(res.peak_pending, pend_total);
  }

  if (util_f) std::fclose(util_f);

  res.unscheduled = pend_total;
  res.horizon = t_cur - t_start;
  double meas_span = std::min(t_cur, meas_hi) - meas_lo;
  if (meas_span > 0) {
    res.avg_util_cpu = acc_cpu / (meas_span * cap_cpu);
    res.avg_util_mem = acc_mem / (meas_span * cap_mem);
  }
  res.prod_count = lat_prod.size();
  res.batch_count = lat_batch.size();
  res.prod_p50 = percentile(lat_prod, 50);
  res.prod_p99 = percentile(lat_prod, 99);
  res.batch_p50 = percentile(lat_batch, 50);
  res.batch_p99 = percentile(lat_batch, 99);
  std::vector<double> all;
  all.reserve(lat_prod.size() + lat_batch.size());
  all.insert(all.end(), lat_prod.begin(), lat_prod.end());
  all.insert(all.end(), lat_batch.begin(), lat_batch.end());
  res.lat_p50 = percentile(all, 50);
  res.lat_p90 = percentile(all, 90);
  res.lat_p99 = percentile(all, 99);
  res.wall_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                               wall_start).count();
  if (res.wall_sec > 0) res.placements_per_sec = res.scheduled / res.wall_sec;
  return res;
}

}  // namespace

// ------------------------------------------------------------- snapshot

size_t pack(Cluster* c, const std::vector<Task>& tasks, Policy p,
            std::mt19937* rng, const PickCfg& cfg) {
  size_t placed = 0;
  for (const Task& t : tasks) {
    int m = pick_machine(*c, t.d, p, *rng, cfg);
    if (m >= 0) {
      c->place(m, t.d);
      ++placed;
    }
  }
  return placed;
}

double compaction_trial(const Cluster& base, const std::vector<Task>& tasks,
                        Policy p, const PickCfg& cfg, uint64_t seed,
                        int trial) {
  const int n = base.n();
  std::mt19937 rng((uint32_t)(seed + 1000003u * (trial + 1)));
  std::vector<int> perm(n);
  std::iota(perm.begin(), perm.end(), 0);
  std::shuffle(perm.begin(), perm.end(), rng);
  std::vector<Task> order = tasks;
  std::shuffle(order.begin(), order.end(), rng);

  auto packs_on = [&](int m) {
    Cluster c = base.subset(perm, m);
    std::mt19937 r((uint32_t)(seed + 7919u * (trial + 1)));
    // Early exit on the first unplaceable task: success requires all tasks,
    // and each miss costs a full fallback scan, so don't keep packing a
    // probe that has already failed.
    for (const Task& t : order) {
      int mi = pick_machine(c, t.d, p, r, cfg);
      if (mi < 0) return false;
      c.place(mi, t.d);
    }
    return true;
  };
  if (!packs_on(n)) return 1.0;  // doesn't even fit the full cluster
  int lo = 1, hi = n;  // invariant: packs_on(hi) true
  while (lo < hi) {
    int mid = lo + (hi - lo) / 2;
    if (packs_on(mid)) hi = mid; else lo = mid + 1;
  }
  return (double)hi / n;
}

double inflation_trial(const Cluster& base, const std::vector<Task>& tasks,
                       Policy p, const PickCfg& cfg, uint64_t seed, int trial,
                       double hi, bool clone) {
  std::mt19937 rng((uint32_t)(seed + 104729u * (trial + 1)));
  std::vector<Task> order = tasks;
  std::shuffle(order.begin(), order.end(), rng);

  auto packs_at = [&](double lambda) {
    Cluster c = base;
    c.reset();
    std::mt19937 r((uint32_t)(seed + 15485863u * (trial + 1)));
    if (clone) {
      size_t total = (size_t)llround(lambda * (double)order.size());
      for (size_t i = 0; i < total; ++i) {
        const Task& t = order[i % order.size()];
        int m = pick_machine(c, t.d, p, r, cfg);
        if (m < 0) return false;
        c.place(m, t.d);
      }
      return true;
    }
    for (const Task& t : order) {
      Res d{(float)(t.d.cpu * lambda), (float)(t.d.mem * lambda)};
      int m = pick_machine(c, d, p, r, cfg);
      if (m < 0) return false;
      c.place(m, d);
    }
    return true;
  };

  double lo = 0.0, high = hi;
  if (!packs_at(1.0)) high = 1.0; else lo = 1.0;
  for (int it = 0; it < 16; ++it) {
    double mid = 0.5 * (lo + high);
    if (packs_at(mid)) lo = mid; else high = mid;
  }
  return lo;
}

double compaction_ratio(const Cluster& base, const std::vector<Task>& tasks,
                        Policy p, const PickCfg& cfg, int trials,
                        uint64_t seed, int threads) {
  std::vector<double> results(trials);
  std::vector<std::function<void()>> jobs;
  for (int i = 0; i < trials; ++i)
    jobs.push_back(
        [&, i] { results[i] = compaction_trial(base, tasks, p, cfg, seed, i); });
  run_parallel(jobs, threads);
  return percentile(results, 50);
}

double inflation_limit(const Cluster& base, const std::vector<Task>& tasks,
                       Policy p, const PickCfg& cfg, int trials, uint64_t seed,
                       int threads, double hi) {
  std::vector<double> results(trials);
  std::vector<std::function<void()>> jobs;
  for (int i = 0; i < trials; ++i)
    jobs.push_back(
        [&, i] { results[i] = inflation_trial(base, tasks, p, cfg, seed, i, hi); });
  run_parallel(jobs, threads);
  return percentile(results, 50);
}
