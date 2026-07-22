#include "workload.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <unordered_map>

namespace fs = std::filesystem;

// ---------------------------------------------------------------- synthetic

Workload gen_synth(const SynthCfg& cfg) {
  Workload w;
  std::mt19937 rng((uint32_t)cfg.seed);

  // Machine shape mix, loosely echoing the 2011 trace platform distribution
  // (capacities normalized to the largest machine).
  struct Shape { float cpu, mem; double frac; };
  const Shape shapes[] = {
      {0.50f, 0.50f, 0.55}, {0.50f, 0.25f, 0.30}, {0.50f, 0.75f, 0.05},
      {1.00f, 1.00f, 0.05}, {0.25f, 0.25f, 0.05},
  };
  std::uniform_real_distribution<double> uni(0.0, 1.0);
  for (int i = 0; i < cfg.machines; ++i) {
    double r = uni(rng), acc = 0;
    for (const Shape& s : shapes) {
      acc += s.frac;
      if (r <= acc || &s == &shapes[std::size(shapes) - 1]) {
        w.cluster.add_machine(s.cpu, s.mem);
        break;
      }
    }
  }

  // Task demands: correlated lognormals (heavy-tailed, mostly small tasks).
  const double mu_cpu = std::log(0.02), sig_cpu = 1.0;
  const double mu_mem = std::log(0.02), sig_mem = 1.0;
  const double corr = 0.5;
  const double mu_dur = std::log(300.0), sig_dur = 1.5;
  const double horizon = cfg.hours * 3600.0;
  std::normal_distribution<double> normal(0.0, 1.0);

  auto draw_task = [&](Task* t) {
    double z1 = normal(rng), z2 = normal(rng), z3 = normal(rng);
    double zc = z1;
    double zm = corr * z1 + std::sqrt(1 - corr * corr) * z2;
    t->d.cpu = (float)std::clamp(std::exp(mu_cpu + sig_cpu * zc), 1e-3, 0.45);
    t->d.mem = (float)std::clamp(std::exp(mu_mem + sig_mem * zm), 1e-3, 0.45);
    t->duration = std::clamp(std::exp(mu_dur + sig_dur * z3), 10.0, horizon);
  };

  // Calibrate the Poisson arrival rate empirically so that steady-state
  // allocated CPU (= rate * E[cpu * duration]) hits rho * capacity.
  double e_cpu_dur = 0, e_mem_dur = 0;
  {
    std::mt19937 probe_rng((uint32_t)cfg.seed ^ 0x9e3779b9u);
    std::swap(rng, probe_rng);
    Task t;
    const int kProbe = 20000;
    for (int i = 0; i < kProbe; ++i) {
      draw_task(&t);
      e_cpu_dur += (double)t.d.cpu * t.duration;
      e_mem_dur += (double)t.d.mem * t.duration;
    }
    e_cpu_dur /= kProbe;
    e_mem_dur /= kProbe;
    std::swap(rng, probe_rng);
  }
  // Calibrate against the tightest dimension so rho is the max steady-state
  // allocated fraction across CPU and memory (else the sim overloads).
  double rate = cfg.rho * std::min(w.cluster.total_cap_cpu() / e_cpu_dur,
                                   w.cluster.total_cap_mem() / e_mem_dur);
  std::exponential_distribution<double> gap(rate);

  double t_now = 0;
  while (t_now < horizon && w.tasks.size() < cfg.max_tasks) {
    t_now += gap(rng);
    if (t_now >= horizon) break;
    Task t;
    draw_task(&t);
    t.arrival = t_now;
    w.tasks.push_back(t);
  }
  return w;
}

// ------------------------------------------------------------- trace loader

namespace {

// Reads .csv or .csv.gz line by line (zlib transparently handles both).
class LineReader {
 public:
  explicit LineReader(const std::string& path) { f_ = gzopen(path.c_str(), "rb"); }
  ~LineReader() { if (f_) gzclose(f_); }
  bool ok() const { return f_ != nullptr; }
  bool next(char* buf, int cap) { return gzgets(f_, buf, cap) != nullptr; }

 private:
  gzFile f_ = nullptr;
};

// Splits a CSV line (no quoting in this trace) into at most max_fields
// pointers; commas are replaced with NULs. Returns field count.
int split_csv(char* line, char** fields, int max_fields) {
  int n = 0;
  char* p = line;
  fields[n++] = p;
  while (*p && n < max_fields) {
    if (*p == ',') {
      *p = '\0';
      fields[n++] = p + 1;
    } else if (*p == '\n' || *p == '\r') {
      *p = '\0';
      break;
    }
    ++p;
  }
  return n;
}

std::vector<std::string> sorted_parts(const std::string& dir) {
  std::vector<std::string> files;
  if (!fs::is_directory(dir)) return files;
  for (const auto& e : fs::directory_iterator(dir)) {
    std::string name = e.path().filename().string();
    if (name.rfind("part-", 0) == 0) files.push_back(e.path().string());
  }
  std::sort(files.begin(), files.end());
  return files;
}

struct TaskKey {
  uint64_t job;
  uint32_t index;
  bool operator==(const TaskKey& o) const {
    return job == o.job && index == o.index;
  }
};
struct TaskKeyHash {
  size_t operator()(const TaskKey& k) const {
    uint64_t h = k.job * 0x9e3779b97f4a7c15ull ^ (uint64_t)k.index;
    h ^= h >> 32;
    return (size_t)h;
  }
};

struct TaskRec {
  double submit = -1, sched = -1, end = -1;
  float cpu = 0, mem = 0;
  int16_t priority = 0;
};

}  // namespace

Workload load_trace(const std::string& dir, size_t max_tasks) {
  Workload w;
  char buf[1 << 16];
  char* fields[16];

  // machine_events columns: 0 time, 1 machine_id, 2 event (0=ADD, 1=REMOVE,
  // 2=UPDATE), 3 platform, 4 cpus, 5 memory. We build the cluster from
  // ADD/UPDATE capacities (latest wins) and ignore removals, i.e. simulate
  // against the full machine fleet.
  {
    std::unordered_map<uint64_t, Res> machines;
    for (const std::string& path : sorted_parts(dir + "/machine_events")) {
      LineReader r(path);
      if (!r.ok()) continue;
      while (r.next(buf, sizeof buf)) {
        int nf = split_csv(buf, fields, 16);
        if (nf < 6 || !*fields[4] || !*fields[5]) continue;
        int event = atoi(fields[2]);
        if (event == 1) continue;
        uint64_t id = strtoull(fields[1], nullptr, 10);
        machines[id] = {(float)atof(fields[4]), (float)atof(fields[5])};
      }
    }
    for (auto& [id, cap] : machines)
      if (cap.cpu > 0 && cap.mem > 0) w.cluster.add_machine(cap.cpu, cap.mem);
    std::fprintf(stderr, "trace: %d machines\n", w.cluster.n());
  }

  // task_events columns: 0 time(us), 1 missing, 2 job_id, 3 task_index,
  // 4 machine_id, 5 event, 6 user, 7 class, 8 priority, 9 cpu_req,
  // 10 mem_req, 11 disk_req, 12 constraint. Events: 0 SUBMIT, 1 SCHEDULE,
  // 2 EVICT, 3 FAIL, 4 FINISH, 5 KILL, 6 LOST, 7/8 UPDATE.
  std::unordered_map<TaskKey, TaskRec, TaskKeyHash> recs;
  double trace_end = 0;
  bool capped = false;
  for (const std::string& path : sorted_parts(dir + "/task_events")) {
    if (capped) break;
    LineReader r(path);
    if (!r.ok()) continue;
    while (r.next(buf, sizeof buf)) {
      int nf = split_csv(buf, fields, 16);
      if (nf < 6) continue;
      double t = strtod(fields[0], nullptr) * 1e-6;  // us -> s
      // The trace marks events beyond the observation window with a 2^63-1
      // sentinel timestamp; treat those rows as unobserved (tasks without a
      // real end event fall back to trace_end below).
      if (t > 1e8) continue;
      trace_end = std::max(trace_end, t);
      int event = atoi(fields[5]);
      TaskKey key{strtoull(fields[2], nullptr, 10),
                  (uint32_t)strtoul(fields[3], nullptr, 10)};
      auto it = recs.find(key);
      if (it == recs.end()) {
        if (recs.size() >= max_tasks) {
          capped = true;
          continue;  // stop admitting new tasks, still finish this file for
                     // end events of known tasks
        }
        it = recs.emplace(key, TaskRec{}).first;
      }
      TaskRec& rec = it->second;
      switch (event) {
        case 0:  // SUBMIT
          if (rec.submit < 0) rec.submit = t;
          if (nf > 10 && *fields[9]) rec.cpu = (float)atof(fields[9]);
          if (nf > 10 && *fields[10]) rec.mem = (float)atof(fields[10]);
          if (nf > 8 && *fields[8]) rec.priority = (int16_t)atoi(fields[8]);
          break;
        case 1:  // SCHEDULE
          if (rec.sched < 0) rec.sched = t;
          break;
        case 2: case 3: case 4: case 5: case 6:  // terminal-ish
          rec.end = std::max(rec.end, t);
          break;
        default:
          break;
      }
    }
    std::fprintf(stderr, "trace: %s -> %zu tasks so far\n",
                 fs::path(path).filename().string().c_str(), recs.size());
  }

  w.tasks.reserve(recs.size());
  for (auto& [key, rec] : recs) {
    if (rec.cpu <= 0 || rec.mem <= 0) continue;
    if (rec.sched < 0) continue;  // never ran in the observed window
    double start = rec.submit >= 0 ? rec.submit : rec.sched;
    double end = rec.end > rec.sched ? rec.end : trace_end;
    Task t;
    t.arrival = start;
    t.duration = std::max(1.0, end - rec.sched);
    t.d = {rec.cpu, rec.mem};
    t.priority = rec.priority;
    w.tasks.push_back(t);
  }
  std::sort(w.tasks.begin(), w.tasks.end(),
            [](const Task& a, const Task& b) { return a.arrival < b.arrival; });
  std::fprintf(stderr, "trace: %zu usable tasks\n", w.tasks.size());
  return w;
}

// ------------------------------------------------------------------ helpers

double peak_alive_time(const std::vector<Task>& tasks) {
  std::vector<std::pair<double, int>> ev;
  ev.reserve(tasks.size() * 2);
  for (const Task& t : tasks) {
    ev.push_back({t.arrival, +1});
    ev.push_back({t.arrival + t.duration, -1});
  }
  std::sort(ev.begin(), ev.end());
  long alive = 0, best = 0;
  double best_t = 0;
  for (auto& [t, d] : ev) {
    alive += d;
    if (alive > best) {
      best = alive;
      best_t = t;
    }
  }
  return best_t;
}

std::vector<Task> alive_at(const std::vector<Task>& tasks, double t) {
  std::vector<Task> out;
  for (const Task& task : tasks)
    if (task.arrival <= t && t < task.arrival + task.duration)
      out.push_back(task);
  return out;
}
