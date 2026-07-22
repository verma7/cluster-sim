#pragma once
// Minimal parallel-for over a pre-built job list: workers pull the next job
// index from an atomic counter. Jobs must be independent; results should be
// written to distinct, preallocated slots.

#include <atomic>
#include <functional>
#include <thread>
#include <vector>

inline void run_parallel(std::vector<std::function<void()>>& jobs,
                         int threads) {
  if (threads <= 1 || jobs.size() <= 1) {
    for (auto& j : jobs) j();
    return;
  }
  std::atomic<size_t> next{0};
  size_t nworkers = std::min<size_t>((size_t)threads, jobs.size());
  std::vector<std::thread> workers;
  workers.reserve(nworkers);
  for (size_t w = 0; w < nworkers; ++w) {
    workers.emplace_back([&] {
      for (size_t j = next.fetch_add(1); j < jobs.size();
           j = next.fetch_add(1))
        jobs[j]();
    });
  }
  for (auto& t : workers) t.join();
}
