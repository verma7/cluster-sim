// Deterministic sanity tests for the packing core, metrics, and both
// simulation modes. Plain asserts; exits nonzero on failure.

#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <set>

#include "core.h"
#include "metrics.h"
#include "policy.h"
#include "sim.h"
#include "workload.h"

static Cluster uniform_cluster(int n, float cpu, float mem) {
  Cluster c;
  for (int i = 0; i < n; ++i) c.add_machine(cpu, mem);
  return c;
}

static std::vector<Task> uniform_tasks(int n, float cpu, float mem,
                                       double dur = 100) {
  std::vector<Task> v;
  for (int i = 0; i < n; ++i) v.push_back({0, dur, {cpu, mem}});
  return v;
}

int main() {
  std::mt19937 rng(42);
  PickCfg pick;

  // Cluster accounting.
  {
    Cluster c = uniform_cluster(2, 1.f, 1.f);
    assert(c.fits(0, {0.5f, 0.5f}));
    c.place(0, {0.6f, 0.6f});
    assert(!c.fits(0, {0.5f, 0.5f}));
    assert(c.fits(0, {0.4f, 0.4f}));  // exact fit within epsilon
    c.remove(0, {0.6f, 0.6f});
    assert(std::fabs(c.total_free_cpu() - 2.0) < 1e-6);
  }

  // best_fit consolidates, worst_fit spreads.
  {
    Cluster c = uniform_cluster(3, 1.f, 1.f);
    auto tasks = uniform_tasks(3, 0.4f, 0.4f);
    assert(pack(&c, tasks, Policy::BestFit, &rng, pick) == 3);
    int used = 0;
    for (int i = 0; i < c.n(); ++i) used += c.free_cpu[i] < c.cap_cpu[i];
    assert(used == 2);  // 2 tasks on one machine, 1 on the next

    Cluster s = uniform_cluster(3, 1.f, 1.f);
    assert(pack(&s, tasks, Policy::WorstFit, &rng, pick) == 3);
    used = 0;
    for (int i = 0; i < s.n(); ++i) used += s.free_cpu[i] < s.cap_cpu[i];
    assert(used == 3);  // one task per machine
  }

  // Every policy places everything when the workload trivially fits.
  for (Policy p : all_policies()) {
    Cluster c = uniform_cluster(10, 1.f, 1.f);
    auto tasks = uniform_tasks(10, 0.5f, 0.5f);
    size_t placed = pack(&c, tasks, p, &rng, pick);
    assert(placed == 10);
  }

  // Snapshot metrics: 1 machine (1,1) with (0.5,0.9) used -> free (0.5,0.1).
  // With slot (0.2,0.2): 0 slots fit, so all free CPU/mem is stranded.
  {
    Cluster c = uniform_cluster(1, 1.f, 1.f);
    c.place(0, {0.5f, 0.9f});
    SnapMetrics m = snapshot_metrics(c, {0.2f, 0.2f});
    assert(std::fabs(m.util_cpu - 0.5) < 1e-6);
    assert(std::fabs(m.util_mem - 0.9) < 1e-5);
    assert(m.holes == 0);
    assert(std::fabs(m.strand_cpu - 1.0) < 1e-6);
    // Same machine but free (0.5,0.5): 2 slots fit, nothing stranded.
    Cluster c2 = uniform_cluster(1, 1.f, 1.f);
    c2.place(0, {0.5f, 0.5f});
    SnapMetrics m2 = snapshot_metrics(c2, {0.2f, 0.2f});
    assert(m2.holes == 2);
    assert(m2.strand_cpu == 0.0);
  }

  // Compaction: 10 tasks of (0.5,0.5) on 10 (1,1)-machines pack into 5.
  {
    Cluster c = uniform_cluster(10, 1.f, 1.f);
    auto tasks = uniform_tasks(10, 0.5f, 0.5f);
    double ratio = compaction_ratio(c, tasks, Policy::BestFit, pick,
                                    /*trials=*/3, /*seed=*/7, /*threads=*/2);
    assert(std::fabs(ratio - 0.5) < 1e-9);
  }

  // Inflation: same workload on the full cluster inflates to ~2.0x, in both
  // scale mode (demands double) and clone mode (task count doubles).
  {
    Cluster c = uniform_cluster(10, 1.f, 1.f);
    auto tasks = uniform_tasks(10, 0.5f, 0.5f);
    double lambda = inflation_limit(c, tasks, Policy::BestFit, pick, 3, 7, 2);
    assert(lambda > 1.95 && lambda < 2.05);
    double lc = inflation_trial(c, tasks, Policy::BestFit, pick, 7, 0, 8.0,
                                /*clone=*/true);
    assert(lc > 1.95 && lc < 2.05);
  }

  // Event sim: sequential non-overlapping tasks all schedule with zero
  // latency; concurrent overload leaves the excess pending -> latency > 0.
  {
    Cluster c = uniform_cluster(1, 1.f, 1.f);
    std::vector<Task> tasks;
    for (int i = 0; i < 5; ++i) tasks.push_back({i * 200.0, 100, {0.8f, 0.8f}});
    EventCfg cfg;
    cfg.policy = Policy::BestFit;
    cfg.measure_full_run = true;  // exact whole-run average for the assert
    EventResult r = run_event_sim(c, tasks, cfg);
    assert(r.scheduled == 5 && r.unscheduled == 0);
    assert(r.lat_p99 < 1e-9);
    // Utilization: 5 * 100s * 0.8 over 900s horizon (t=0..last finish 900).
    assert(std::fabs(r.avg_util_cpu - (5 * 100 * 0.8) / 900.0) < 1e-6);

    std::vector<Task> burst;
    for (int i = 0; i < 4; ++i) burst.push_back({0.0, 100, {0.8f, 0.8f}});
    EventResult rb = run_event_sim(c, burst, cfg);
    assert(rb.scheduled == 4 && rb.unscheduled == 0);
    assert(rb.lat_p99 > 100.0);  // last task waits ~300s
    assert(rb.peak_pending == 3);
  }

  // Preemption: a prod task (prio 9) arriving on a full machine evicts the
  // batch task (prio 2), places with zero latency, and the victim resumes
  // its remaining duration after the prod task finishes.
  {
    Cluster c = uniform_cluster(1, 1.f, 1.f);
    std::vector<Task> tasks;
    Task batch{0.0, 1000, {0.8f, 0.8f}, 2};
    Task prod{10.0, 100, {0.5f, 0.5f}, 9};
    tasks.push_back(batch);
    tasks.push_back(prod);
    EventCfg cfg;
    cfg.policy = Policy::BestFit;
    cfg.preempt = true;
    EventResult r = run_event_sim(c, tasks, cfg);
    assert(r.evictions == 1);
    assert(r.scheduled == 2 && r.unscheduled == 0);
    assert(r.prod_count == 1 && r.batch_count == 1);
    assert(r.prod_p99 < 1e-9);   // prod placed immediately via eviction
    assert(r.batch_p99 < 1e-9);  // batch's FIRST placement was also instant
    // batch: ran 10s, evicted, resumes at t=110 for its remaining 990s
    // -> run ends at 1100 total horizon.
    assert(std::fabs(r.horizon - 1100.0) < 1e-6);

    // Without preemption the prod task must wait for the batch task.
    cfg.preempt = false;
    EventResult r2 = run_event_sim(c, tasks, cfg);
    assert(r2.evictions == 0);
    assert(r2.lat_p99 > 900.0);
  }

  // Synthetic generator produces a feasible-looking workload.
  {
    SynthCfg cfg;
    cfg.machines = 200;
    cfg.hours = 1;
    cfg.seed = 3;
    Workload w = gen_synth(cfg);
    assert(w.cluster.n() == 200);
    assert(!w.tasks.empty());
    for (const Task& t : w.tasks) {
      assert(t.d.cpu > 0 && t.d.cpu <= 0.45f);
      assert(t.d.mem > 0 && t.d.mem <= 0.45f);
      assert(t.duration >= 10);
    }
    double t_peak = peak_alive_time(w.tasks);
    auto snap = alive_at(w.tasks, t_peak);
    assert(!snap.empty());
  }

  std::puts("all tests passed");
  return 0;
}
