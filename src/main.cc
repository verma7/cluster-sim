// cluster-sim: fast evaluator for bin-packing scoring functions on
// warehouse-scale workloads (Google 2011 v2 trace or synthetic).
//
// Modes:
//   snapshot (default)  pack the set of tasks alive at the busiest instant,
//                       then report utilization / holes / stranding, cluster
//                       compaction and workload inflation per policy
//   event               discrete-event simulation over the full arrival
//                       trace; reports time-weighted utilization, scheduling
//                       latency percentiles, pending-queue stats

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "core.h"
#include "metrics.h"
#include "policy.h"
#include "pool.h"
#include "sim.h"
#include "workload.h"

namespace {

struct Args {
  std::map<std::string, std::string> kv;
  std::string get(const std::string& k, const std::string& def) const {
    auto it = kv.find(k);
    return it == kv.end() ? def : it->second;
  }
  double num(const std::string& k, double def) const {
    auto it = kv.find(k);
    return it == kv.end() ? def : atof(it->second.c_str());
  }
  bool has(const std::string& k) const { return kv.count(k) > 0; }
};

Args parse_args(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s.rfind("--", 0) != 0) {
      std::fprintf(stderr, "unexpected argument: %s\n", s.c_str());
      exit(2);
    }
    s = s.substr(2);
    auto eq = s.find('=');
    if (eq != std::string::npos) {
      a.kv[s.substr(0, eq)] = s.substr(eq + 1);
    } else if (i + 1 < argc && argv[i + 1][0] != '-') {
      a.kv[s] = argv[++i];
    } else {
      a.kv[s] = "1";
    }
  }
  return a;
}

void usage() {
  std::puts(
      "usage: cluster-sim [--mode snapshot|event]\n"
      "  workload:\n"
      "    --trace-dir DIR      Google 2011 v2 trace directory (else synthetic)\n"
      "    --max-tasks N        cap on trace tasks loaded      [2000000]\n"
      "    --days N             keep only tasks arriving in the first N days\n"
      "    --min-priority N     keep only tasks at priority >= N (9 = prod)\n"
      "    --machines N         synthetic machine count        [2000]\n"
      "    --rho X              synthetic target CPU load      [0.7]\n"
      "    --hours H            synthetic arrival horizon      [6]\n"
      "  scheduling:\n"
      "    --policy P[,P...]    or 'all'                       [all]\n"
      "                         first_fit random best_fit worst_fit dot\n"
      "                         cosine norm2 balance epvm min_strand\n"
      "    --sample-k K         score only K random machines (0 = scan all)\n"
      "  snapshot experiments:\n"
      "    --trials N           Monte Carlo trials             [5]\n"
      "    --threads N          parallel trial threads         [hw]\n"
      "    --slot-cpu X         standard slot size             [0.05]\n"
      "    --slot-mem X                                        [0.05]\n"
      "    --inflate-mode M     scale (grow demands) | clone (grow count)\n"
      "    --max-task-dim X     drop tasks with cpu or mem request > X\n"
      "    --at T               snapshot time (s); default = peak-alive time\n"
      "    --no-compaction / --no-inflation   skip the slow experiments\n"
      "  event sim:\n"
      "    --util-csv PATH      write utilization time series\n"
      "    --util-dt SEC        sampling interval              [60]\n"
      "    --pending-scan-limit N  max failed retries per event [200]\n"
      "    --warmup F           skip first F of arrival span   [0.25]\n"
      "    --measure-full-run   average util over the whole run\n"
      "    --preempt            priority bands; prod (>=9) evicts batch\n"
      "  misc:\n"
      "    --seed N  --json PATH  --help\n");
}

std::vector<Policy> parse_policies(const std::string& s) {
  if (s == "all") return all_policies();
  std::vector<Policy> out;
  size_t start = 0;
  while (start <= s.size()) {
    size_t comma = s.find(',', start);
    std::string tok = s.substr(start, comma == std::string::npos
                                          ? std::string::npos
                                          : comma - start);
    Policy p;
    if (!parse_policy(tok, &p)) {
      std::fprintf(stderr, "unknown policy: %s\n", tok.c_str());
      exit(2);
    }
    out.push_back(p);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return out;
}

struct SnapRow {
  Policy policy;
  double placed_frac, util_cpu, util_mem, holes_frac, strand_cpu, strand_mem;
  double compaction = -1, inflation = -1;
};

}  // namespace

int main(int argc, char** argv) {
  Args args = parse_args(argc, argv);
  if (args.has("help")) {
    usage();
    return 0;
  }

  const std::string mode = args.get("mode", "snapshot");
  const uint64_t seed = (uint64_t)args.num("seed", 1);
  std::vector<Policy> policies = parse_policies(args.get("policy", "all"));

  PickCfg pick;
  pick.sample_k = (int)args.num("sample-k", 0);
  pick.slot = {(float)args.num("slot-cpu", 0.05),
               (float)args.num("slot-mem", 0.05)};

  // ---- workload
  Workload w;
  if (args.has("trace-dir")) {
    w = load_trace(args.get("trace-dir", ""),
                   (size_t)args.num("max-tasks", 2'000'000));
    if (w.cluster.n() == 0 || w.tasks.empty()) {
      std::fprintf(stderr, "no machines or tasks loaded from trace\n");
      return 1;
    }
  } else {
    SynthCfg cfg;
    cfg.machines = (int)args.num("machines", 2000);
    cfg.rho = args.num("rho", 0.7);
    cfg.hours = args.num("hours", 6);
    cfg.seed = seed;
    w = gen_synth(cfg);
  }

  // --days N keeps only tasks ARRIVING in the first N days; kept tasks keep
  // their true durations, so long-running services still occupy capacity.
  if (args.has("days")) {
    double limit = args.num("days", 1) * 86400.0;
    std::erase_if(w.tasks, [&](const Task& t) { return t.arrival > limit; });
    std::fprintf(stderr, "day filter: %zu tasks arrive within %.1f days\n",
                 w.tasks.size(), limit / 86400.0);
  }

  // --min-priority N keeps only tasks at trace priority >= N (e.g. 9 for the
  // production + monitoring bands).
  if (args.has("min-priority")) {
    int minp = (int)args.num("min-priority", 9);
    std::erase_if(w.tasks, [&](const Task& t) { return t.priority < minp; });
    std::fprintf(stderr, "priority filter: %zu tasks at priority >= %d\n",
                 w.tasks.size(), minp);
  }

  // --max-task-dim X drops whale tasks whose CPU or memory request exceeds X
  // (normalized units) — e.g. 0.9 removes the near-machine-sized outliers
  // that cap scale-mode inflation.
  if (args.has("max-task-dim")) {
    float lim = (float)args.num("max-task-dim", 0.9);
    size_t before = w.tasks.size();
    std::erase_if(w.tasks,
                  [&](const Task& t) { return t.d.cpu > lim || t.d.mem > lim; });
    std::fprintf(stderr, "whale filter: dropped %zu tasks with any dim > %.2f\n",
                 before - w.tasks.size(), lim);
  }

  double dem_cpu = 0, dem_mem = 0;
  for (const Task& t : w.tasks) {
    dem_cpu += t.d.cpu;
    dem_mem += t.d.mem;
  }
  std::printf(
      "workload: %d machines (cap %.1f cpu, %.1f mem), %zu tasks "
      "(total demand %.1f cpu, %.1f mem)\n",
      w.cluster.n(), w.cluster.total_cap_cpu(), w.cluster.total_cap_mem(),
      w.tasks.size(), dem_cpu, dem_mem);

  FILE* json = nullptr;
  if (args.has("json")) {
    json = std::fopen(args.get("json", "").c_str(), "w");
    if (json) std::fprintf(json, "[\n");
  }
  bool json_first = true;

  const int threads = (int)args.num(
      "threads", (double)std::max(1u, std::thread::hardware_concurrency()));

  const bool preempt = args.has("preempt");
  if (mode == "event") {
    // One job per policy; runs are independent (each copies the cluster and
    // task list). Note per-policy wall_s / place/s reflect contended runs
    // when several policies share the machine; use --threads 1 for clean
    // single-policy speed numbers.
    std::vector<EventResult> results(policies.size());
    std::vector<std::function<void()>> jobs;
    for (size_t pi = 0; pi < policies.size(); ++pi) {
      jobs.push_back([&, pi] {
        EventCfg cfg;
        cfg.policy = policies[pi];
        cfg.pick = pick;
        cfg.seed = seed;
        cfg.util_dt = args.num("util-dt", 60);
        cfg.pending_scan_limit = (int)args.num("pending-scan-limit", 200);
        cfg.warmup_frac = args.num("warmup", 0.25);
        cfg.measure_full_run = args.has("measure-full-run");
        cfg.preempt = preempt;
        if (args.has("util-csv"))
          cfg.util_csv = args.get("util-csv", "") + "." +
                         policy_name(policies[pi]) + ".csv";
        results[pi] = run_event_sim(w.cluster, w.tasks, cfg);
      });
    }
    run_parallel(jobs, threads);

    if (preempt)
      std::printf(
          "\n%-13s %8s %8s %9s %9s %10s %10s %9s %8s %8s\n", "policy",
          "utilCPU%", "utilMem%", "prodP50s", "prodP99s", "batchP50s",
          "batchP99s", "evict", "unsched", "wall_s");
    else
      std::printf(
          "\n%-11s %8s %8s %9s %9s %9s %8s %8s %8s %11s\n", "policy",
          "utilCPU%", "utilMem%", "latP50s", "latP90s", "latP99s", "unsched",
          "peakPend", "wall_s", "place/s");
    for (size_t pi = 0; pi < policies.size(); ++pi) {
      Policy p = policies[pi];
      const EventResult& r = results[pi];
      if (preempt)
        std::printf(
            "%-13s %8.2f %8.2f %9.2f %9.2f %10.2f %10.2f %9zu %8zu %8.2f\n",
            policy_name(p), 100 * r.avg_util_cpu, 100 * r.avg_util_mem,
            r.prod_p50, r.prod_p99, r.batch_p50, r.batch_p99, r.evictions,
            r.unscheduled, r.wall_sec);
      else
        std::printf(
            "%-11s %8.2f %8.2f %9.2f %9.2f %9.2f %8zu %8zu %8.2f %11.0f\n",
            policy_name(p), 100 * r.avg_util_cpu, 100 * r.avg_util_mem,
            r.lat_p50, r.lat_p90, r.lat_p99, r.unscheduled, r.peak_pending,
            r.wall_sec, r.placements_per_sec);
      if (json) {
        std::fprintf(json,
                     "%s{\"mode\":\"event\",\"policy\":\"%s\",\"util_cpu\":%g,"
                     "\"util_mem\":%g,\"lat_p50\":%g,\"lat_p90\":%g,"
                     "\"lat_p99\":%g,\"scheduled\":%zu,\"unscheduled\":%zu,"
                     "\"peak_pending\":%zu,\"wall_sec\":%g,\"evictions\":%zu,"
                     "\"prod_p50\":%g,\"prod_p99\":%g,\"batch_p50\":%g,"
                     "\"batch_p99\":%g,\"prod_count\":%zu,\"batch_count\":%zu}",
                     json_first ? "" : ",\n", policy_name(p), r.avg_util_cpu,
                     r.avg_util_mem, r.lat_p50, r.lat_p90, r.lat_p99,
                     r.scheduled, r.unscheduled, r.peak_pending, r.wall_sec,
                     r.evictions, r.prod_p50, r.prod_p99, r.batch_p50,
                     r.batch_p99, r.prod_count, r.batch_count);
        json_first = false;
      }
    }
  } else if (mode == "snapshot") {
    double at = args.has("at") ? args.num("at", 0) : peak_alive_time(w.tasks);
    std::vector<Task> snap = alive_at(w.tasks, at);
    double s_cpu = 0, s_mem = 0;
    for (const Task& t : snap) {
      s_cpu += t.d.cpu;
      s_mem += t.d.mem;
    }
    std::printf(
        "snapshot: t=%.0fs, %zu tasks alive, demand %.1f/%.1f cpu "
        "(%.0f%% of cap), %.1f/%.1f mem (%.0f%%)\n",
        at, snap.size(), s_cpu, w.cluster.total_cap_cpu(),
        100 * s_cpu / w.cluster.total_cap_cpu(), s_mem,
        w.cluster.total_cap_mem(), 100 * s_mem / w.cluster.total_cap_mem());
    if (snap.empty()) {
      std::fprintf(stderr, "empty snapshot; nothing to pack\n");
      return 1;
    }

    const int trials = (int)args.num("trials", 5);
    const bool do_compact = !args.has("no-compaction");
    const bool do_inflate = !args.has("no-inflation");
    const bool inflate_clone = args.get("inflate-mode", "scale") == "clone";

    // Every (policy, trial, experiment) combination is an independent job;
    // run them all on one shared pool for maximum parallelism.
    struct Cell {
      double placed = 0, ucpu = 0, umem = 0, holes = 0, scpu = 0, smem = 0;
    };
    std::vector<std::vector<Cell>> metric(policies.size(),
                                          std::vector<Cell>(trials));
    std::vector<std::vector<double>> compact(policies.size(),
                                             std::vector<double>(trials));
    std::vector<std::vector<double>> inflate(policies.size(),
                                             std::vector<double>(trials));
    std::vector<std::function<void()>> jobs;
    for (size_t pi = 0; pi < policies.size(); ++pi) {
      Policy p = policies[pi];
      for (int trial = 0; trial < trials; ++trial) {
        jobs.push_back([&, pi, p, trial] {
          std::mt19937 rng((uint32_t)(seed + 31337u * (trial + 1)));
          std::vector<Task> order = snap;
          std::shuffle(order.begin(), order.end(), rng);
          Cluster c = w.cluster;
          c.reset();
          Cell& cell = metric[pi][trial];
          cell.placed = (double)pack(&c, order, p, &rng, pick) / order.size();
          SnapMetrics m = snapshot_metrics(c, pick.slot);
          cell.ucpu = m.util_cpu;
          cell.umem = m.util_mem;
          cell.holes = m.empty_slots ? (double)m.holes / m.empty_slots : 0;
          cell.scpu = m.strand_cpu;
          cell.smem = m.strand_mem;
        });
        if (do_compact)
          jobs.push_back([&, pi, p, trial] {
            compact[pi][trial] =
                compaction_trial(w.cluster, snap, p, pick, seed, trial);
          });
        if (do_inflate)
          jobs.push_back([&, pi, p, trial] {
            inflate[pi][trial] = inflation_trial(w.cluster, snap, p, pick,
                                                 seed, trial, 8.0,
                                                 inflate_clone);
          });
      }
    }
    run_parallel(jobs, threads);

    std::printf(
        "\n%-11s %8s %8s %8s %8s %9s %9s %9s %9s\n", "policy", "placed%",
        "utilCPU%", "utilMem%", "holes%", "strCPU%", "strMem%", "compact",
        "inflate");
    for (size_t pi = 0; pi < policies.size(); ++pi) {
      Policy p = policies[pi];
      double placed = 0, ucpu = 0, umem = 0, holes = 0, scpu = 0, smem = 0;
      for (const Cell& cell : metric[pi]) {
        placed += cell.placed;
        ucpu += cell.ucpu;
        umem += cell.umem;
        holes += cell.holes;
        scpu += cell.scpu;
        smem += cell.smem;
      }
      SnapRow row{p,
                  placed / trials,
                  ucpu / trials,
                  umem / trials,
                  holes / trials,
                  scpu / trials,
                  smem / trials};
      if (do_compact) row.compaction = percentile(compact[pi], 50);
      if (do_inflate) row.inflation = percentile(inflate[pi], 50);
      std::printf("%-11s %8.2f %8.2f %8.2f %8.2f %9.2f %9.2f", policy_name(p),
                  100 * row.placed_frac, 100 * row.util_cpu,
                  100 * row.util_mem, 100 * row.holes_frac,
                  100 * row.strand_cpu, 100 * row.strand_mem);
      if (row.compaction >= 0) std::printf(" %9.3f", row.compaction);
      else std::printf(" %9s", "-");
      if (row.inflation >= 0) std::printf(" %9.3f", row.inflation);
      else std::printf(" %9s", "-");
      std::printf("\n");
      std::fflush(stdout);
      if (json) {
        std::fprintf(
            json,
            "%s{\"mode\":\"snapshot\",\"policy\":\"%s\",\"placed\":%g,"
            "\"util_cpu\":%g,\"util_mem\":%g,\"holes\":%g,\"strand_cpu\":%g,"
            "\"strand_mem\":%g,\"compaction\":%g,\"inflation\":%g}",
            json_first ? "" : ",\n", policy_name(p), row.placed_frac,
            row.util_cpu, row.util_mem, row.holes_frac, row.strand_cpu,
            row.strand_mem, row.compaction, row.inflation);
        json_first = false;
      }
    }
    std::printf(
        "\nplaced%%: tasks placed / snapshot tasks   holes%%: free space still\n"
        "usable in %.2f/%.2f slots   str%%: free resource stranded on machines\n"
        "that fit no slot   compact: min fraction of machines that still fits\n"
        "the workload (lower=better)   inflate: max demand multiplier that\n"
        "still fits (higher=better)\n",
        pick.slot.cpu, pick.slot.mem);
  } else {
    std::fprintf(stderr, "unknown mode: %s\n", mode.c_str());
    return 2;
  }

  if (json) {
    std::fprintf(json, "\n]\n");
    std::fclose(json);
  }
  return 0;
}
