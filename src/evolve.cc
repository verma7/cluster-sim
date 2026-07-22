// Evolutionary search over a parameterized scoring-function family that
// contains the AlphaEvolve heuristic (Fig. 6) as one point:
//
//   score = -( w0*a^p1 + w1*b^p1 + w2*(b/a)^p2 + w3*(a/b)^p2
//              + w4*(uc'+um') + w5*|nrc-nrm| )
//
// with a = d_cpu/f_cpu, b = d_mem/f_mem, uc'/um' post-placement utilization
// and nrc/nrm normalized residuals. alpha_evolve = w{1,1,1,1,0,0}, p1=p2=1.
//
// Fitness (maximized): demand-weighted placed fraction packing the peak-alive
// snapshot of the workload, averaged over FIT_ORDERS shuffled task orders
// with common random numbers across genomes. A held-out snapshot (busiest
// instant of the second half-day) is reported but never used for selection.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "core.h"
#include "pool.h"
#include "workload.h"

namespace {

constexpr int kFitOrders = 3;

struct Genome {
  float w[6] = {1, 1, 1, 1, 0, 0};
  float p1 = 1.f, p2 = 1.f;
};

Genome alpha_evolve_genome() { return Genome{}; }

float powf_fast(float x, float p) {
  return p == 1.f ? x : std::pow(x, p);
}

float genome_score(const Genome& g, const Cluster& c, int i, Res d) {
  float cc = c.cap_cpu[i], cm = c.cap_mem[i];
  float fc = c.free_cpu[i], fm = c.free_mem[i];
  float a = d.cpu / fc, b = d.mem / fm;
  float rc = fc - d.cpu, rm = fm - d.mem;
  float nrc = rc / cc, nrm = rm / cm;
  float uc = 1.f - nrc, um = 1.f - nrm;
  return -(g.w[0] * powf_fast(a, g.p1) + g.w[1] * powf_fast(b, g.p1) +
           g.w[2] * powf_fast(b / a, g.p2) + g.w[3] * powf_fast(a / b, g.p2) +
           g.w[4] * (uc + um) + g.w[5] * std::fabs(nrc - nrm));
}

int pick_genome(const Genome& g, const Cluster& c, Res d, std::mt19937& rng,
                int sample_k) {
  int n = c.n();
  thread_local std::vector<int> idx;
  const int* ids = nullptr;
  int count = n;
  if (sample_k > 0 && sample_k < n) {
    idx.resize(sample_k);
    for (int j = 0; j < sample_k; ++j) idx[j] = (int)(rng() % n);
    ids = idx.data();
    count = sample_k;
  }
  for (int pass = 0; pass < 2; ++pass) {
    int best = -1;
    float best_score = -1e30f;
    for (int j = 0; j < count; ++j) {
      int i = ids ? ids[j] : j;
      if (!c.fits(i, d)) continue;
      float s = genome_score(g, c, i, d);
      if (s > best_score) {
        best_score = s;
        best = i;
      }
    }
    if (best >= 0 || !ids) return best;
    ids = nullptr;  // sampled pass found nothing: full-scan fallback
    count = n;
  }
  return -1;
}

// Demand-weighted placed fraction over kFitOrders shuffled orders.
double fitness(const Genome& g, const Cluster& base,
               const std::vector<Task>& snap, uint64_t seed, int sample_k) {
  double total = 0;
  for (const Task& t : snap) total += t.d.cpu + t.d.mem;
  double sum = 0;
  for (int o = 0; o < kFitOrders; ++o) {
    std::vector<Task> order = snap;
    std::mt19937 shuffle_rng((uint32_t)(seed + 7919u * (o + 1)));
    std::shuffle(order.begin(), order.end(), shuffle_rng);
    std::mt19937 rng((uint32_t)(seed + 104729u * (o + 1)));
    Cluster c = base;
    c.reset();
    double placed = 0;
    for (const Task& t : order) {
      int m = pick_genome(g, c, t.d, rng, sample_k);
      if (m >= 0) {
        c.place(m, t.d);
        placed += t.d.cpu + t.d.mem;
      }
    }
    sum += placed / total;
  }
  return sum / kFitOrders;
}

Genome mutate(const Genome& parent, std::mt19937& rng, double sigma) {
  std::normal_distribution<double> gauss(0.0, 1.0);
  std::uniform_real_distribution<double> uni(0.0, 1.0);
  Genome g = parent;
  for (float& w : g.w)
    if (uni(rng) < 0.4)
      w = std::clamp(w + (float)(sigma * gauss(rng)), -4.f, 4.f);
  if (uni(rng) < 0.3)
    g.p1 = std::clamp(g.p1 * std::exp((float)(0.15 * gauss(rng))), 0.25f, 3.f);
  if (uni(rng) < 0.3)
    g.p2 = std::clamp(g.p2 * std::exp((float)(0.15 * gauss(rng))), 0.25f, 3.f);
  return g;
}

Genome crossover(const Genome& x, const Genome& y, std::mt19937& rng) {
  Genome g;
  for (int i = 0; i < 6; ++i) g.w[i] = (rng() & 1) ? x.w[i] : y.w[i];
  g.p1 = (rng() & 1) ? x.p1 : y.p1;
  g.p2 = (rng() & 1) ? x.p2 : y.p2;
  return g;
}

void print_genome(const char* tag, const Genome& g, double fit_train,
                  double fit_hold) {
  std::printf(
      "%-12s train %.6f  holdout %.6f  w={%+.3f,%+.3f,%+.3f,%+.3f,%+.3f,"
      "%+.3f} p1=%.3f p2=%.3f\n",
      tag, fit_train, fit_hold, g.w[0], g.w[1], g.w[2], g.w[3], g.w[4],
      g.w[5], g.p1, g.p2);
  std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
  std::string trace_dir = "data";
  double days = 1.0;
  int pop_size = 24, gens = 20, sample_k = 64, threads = 14, elite = 6;
  uint64_t seed = 1;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string k = argv[i];
    const char* v = argv[i + 1];
    if (k == "--trace-dir") trace_dir = v;
    else if (k == "--days") days = atof(v);
    else if (k == "--pop") pop_size = atoi(v);
    else if (k == "--gens") gens = atoi(v);
    else if (k == "--sample-k") sample_k = atoi(v);
    else if (k == "--threads") threads = atoi(v);
    else if (k == "--seed") seed = (uint64_t)atoll(v);
  }

  Workload w = load_trace(trace_dir, 40'000'000);
  std::erase_if(w.tasks,
                [&](const Task& t) { return t.arrival > days * 86400.0; });

  // Train snapshot: busiest instant overall. Holdout: busiest instant of the
  // second half of the window (never used for selection).
  double t_train = peak_alive_time(w.tasks);
  std::vector<Task> half;
  for (const Task& t : w.tasks)
    if (t.arrival >= days * 43200.0) half.push_back(t);
  double t_hold = peak_alive_time(half);
  std::vector<Task> train = alive_at(w.tasks, t_train);
  std::vector<Task> hold = alive_at(w.tasks, t_hold);
  std::printf("train: t=%.0fs %zu tasks | holdout: t=%.0fs %zu tasks\n",
              t_train, train.size(), t_hold, hold.size());

  auto eval_train = [&](const Genome& g) {
    return fitness(g, w.cluster, train, seed, sample_k);
  };
  auto eval_hold = [&](const Genome& g) {
    return fitness(g, w.cluster, hold, seed + 999, sample_k);
  };

  Genome ae = alpha_evolve_genome();
  double ae_train = eval_train(ae), ae_hold = eval_hold(ae);
  print_genome("alpha_evolve", ae, ae_train, ae_hold);

  // Seed population: alpha_evolve, a few classic-shaped genomes, and random
  // perturbations of alpha_evolve.
  std::mt19937 rng((uint32_t)seed);
  std::vector<Genome> pop;
  pop.push_back(ae);
  {
    Genome g;  // shape-only
    g.w[0] = g.w[1] = 0;
    pop.push_back(g);
    Genome bf;  // best-fit-ish (prefer high post-utilization)
    std::memset(bf.w, 0, sizeof bf.w);
    bf.w[4] = -1;
    pop.push_back(bf);
    Genome wf = bf;  // worst-fit-ish
    wf.w[4] = 1;
    pop.push_back(wf);
    Genome bal;  // balance-ish
    std::memset(bal.w, 0, sizeof bal.w);
    bal.w[5] = 1;
    pop.push_back(bal);
  }
  while ((int)pop.size() < pop_size) pop.push_back(mutate(ae, rng, 0.5));

  std::vector<double> fit(pop.size());
  for (int gen = 0; gen <= gens; ++gen) {
    std::vector<std::function<void()>> jobs;
    for (size_t i = 0; i < pop.size(); ++i)
      jobs.push_back([&, i] { fit[i] = eval_train(pop[i]); });
    run_parallel(jobs, threads);

    std::vector<int> rank(pop.size());
    for (size_t i = 0; i < rank.size(); ++i) rank[i] = (int)i;
    std::sort(rank.begin(), rank.end(),
              [&](int x, int y) { return fit[x] > fit[y]; });

    char tag[32];
    std::snprintf(tag, sizeof tag, "gen %d", gen);
    print_genome(tag, pop[rank[0]], fit[rank[0]], eval_hold(pop[rank[0]]));
    if (gen == gens) {
      const Genome& champ = pop[rank[0]];
      double ch_train = fit[rank[0]], ch_hold = eval_hold(champ);
      std::printf("\nRESULT champion vs alpha_evolve:\n");
      print_genome("champion", champ, ch_train, ch_hold);
      print_genome("alpha_evolve", ae, ae_train, ae_hold);
      std::printf("delta: train %+.6f, holdout %+.6f\n",
                  ch_train - ae_train, ch_hold - ae_hold);
      break;
    }

    double sigma = 0.35 * std::pow(0.92, gen);  // annealed mutation width
    std::vector<Genome> next;
    for (int e = 0; e < elite && e < (int)rank.size(); ++e)
      next.push_back(pop[rank[e]]);
    std::uniform_int_distribution<int> pick_elite(0, elite - 1);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    while ((int)next.size() < pop_size) {
      Genome child;
      if (uni(rng) < 0.3) {
        child = crossover(pop[rank[pick_elite(rng)]],
                          pop[rank[pick_elite(rng)]], rng);
        child = mutate(child, rng, sigma);
      } else {
        child = mutate(pop[rank[pick_elite(rng)]], rng, sigma);
      }
      next.push_back(child);
    }
    pop = std::move(next);
  }
  return 0;
}
