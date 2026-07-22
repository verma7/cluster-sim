#pragma once
// Core types for the cluster scheduling simulator.
// Resources are 2-dimensional (CPU, memory) in normalized units, matching the
// Google 2011 v2 cluster trace convention (largest machine = 1.0).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

struct Res {
  float cpu = 0.f;
  float mem = 0.f;
};

struct Task {
  double arrival = 0;   // seconds
  double duration = 0;  // seconds
  Res d;                // resource request
  int16_t priority = 0; // trace priority 0-11 (0 for synthetic tasks)
};

// Machines stored struct-of-arrays so the scoring scan over all machines is a
// tight, cache-friendly loop.
struct Cluster {
  std::vector<float> cap_cpu, cap_mem;
  std::vector<float> free_cpu, free_mem;

  int n() const { return (int)cap_cpu.size(); }

  void add_machine(float c, float m) {
    cap_cpu.push_back(c);
    cap_mem.push_back(m);
    free_cpu.push_back(c);
    free_mem.push_back(m);
  }

  void reset() {
    free_cpu = cap_cpu;
    free_mem = cap_mem;
  }

  bool fits(int i, Res d) const {
    return free_cpu[i] >= d.cpu - 1e-6f && free_mem[i] >= d.mem - 1e-6f;
  }

  void place(int i, Res d) {
    free_cpu[i] = std::max(0.f, free_cpu[i] - d.cpu);
    free_mem[i] = std::max(0.f, free_mem[i] - d.mem);
  }

  void remove(int i, Res d) {
    free_cpu[i] = std::min(cap_cpu[i], free_cpu[i] + d.cpu);
    free_mem[i] = std::min(cap_mem[i], free_mem[i] + d.mem);
  }

  double total_cap_cpu() const {
    double s = 0;
    for (float v : cap_cpu) s += v;
    return s;
  }
  double total_cap_mem() const {
    double s = 0;
    for (float v : cap_mem) s += v;
    return s;
  }
  double total_free_cpu() const {
    double s = 0;
    for (float v : free_cpu) s += v;
    return s;
  }
  double total_free_mem() const {
    double s = 0;
    for (float v : free_mem) s += v;
    return s;
  }

  // Cluster made of the machines at the given indices (fresh, all-free).
  Cluster subset(const std::vector<int>& idx, int count) const {
    Cluster c;
    c.cap_cpu.reserve(count);
    for (int j = 0; j < count; ++j) {
      int i = idx[j];
      c.add_machine(cap_cpu[i], cap_mem[i]);
    }
    return c;
  }
};

struct Workload {
  Cluster cluster;
  std::vector<Task> tasks;
};
