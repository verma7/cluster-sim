#pragma once
// Scoring functions (placement policies) for multi-dimensional bin packing.
//
// All policies score every feasible machine and pick the argmax (ties broken
// by lowest machine index). Notation, per dimension and normalized by machine
// capacity: d = demand, f = free-before, c = capacity, a = d_cpu/f_cpu,
// b = d_mem/f_mem, r = f - d (residual after placement), rho = r/c,
// u' = 1 - rho (post-placement utilization), u = pre-placement utilization,
// s = standard slot (PickCfg::slot). Full formulas and intuitions are in the
// README's policy table; one line each here:
//
//   baseline    first_fit (first feasible), random (uniform over feasible)
//   tight pack  best_fit  max u'_c+u'_m       norm2  min |rho|^2
//               cheby     min max(rho_c,rho_m)
//   alignment   dot  max (d/c).(f/c)          cosine  max cos(d/c, f/c)
//               tetris  max d.f (unnormalized)
//               align_fill  max cos(d/c,f/c) + (u'_c+u'_m)/2
//   spread      worst_fit  min u'_c+u'_m
//               epvm  min sum_x 10^{u'_x}-10^{u_x}   (Borg's E-PVM family)
//               convex_spread  min sum_x 1/(1.05-u'_x)
//   dim-aware   balance  min |rho_c-rho_m|
//               min_strand  min stranded residual (+ small best-fit tiebreak)
//               imbalance_wt  min |rho_c-rho_m|(rho_c+rho_m)
//               slot_loss  min standard slots destroyed by the placement
//   evolved     alpha_evolve  max -(a+b+b/a+a/b)  (AlphaEvolve Fig. 6, the
//               heuristic deployed fleet-wide on Borg) and three designed
//               mutations: ae_tight, ae_shape, ae_pow
//   searched    evo_search  champion of bin/evolve's evolutionary search
//               (see the constant block in policy.cc for the exact genome)

#include <random>
#include <string>
#include <vector>

#include "core.h"

enum class Policy {
  FirstFit,
  Random,
  BestFit,
  WorstFit,
  Dot,
  Cosine,
  NormL2,
  Balance,
  Epvm,
  MinStrand,
  AlphaEvolve,
  // Nine designed variants (see README): three mutations of the AlphaEvolve
  // form and six drawn from other packing ideas.
  AeTight,
  AeShape,
  AePow,
  Tetris,
  SlotLoss,
  Cheby,
  AlignFill,
  ImbalanceWt,
  ConvexSpread,
  // Champion of bin/evolve's (mu+lambda) search over the parameterized family
  // containing alpha_evolve (trained on the day-1 peak snapshot, seed 1,
  // 20 generations; beat alpha_evolve on train AND held-out snapshots).
  EvoSearch,
};

const char* policy_name(Policy p);
bool parse_policy(const std::string& s, Policy* out);
std::vector<Policy> all_policies();

struct PickCfg {
  int sample_k = 0;             // 0 = scan all machines; else score k random
                                // machines (power-of-k-choices, Borg-style)
  bool full_scan_fallback = true;  // when sampling finds no fit, rescan all
                                   // machines (needed for the feasibility
                                   // experiments; the event sim disables it
                                   // for pending-queue retries)
  Res slot{0.05f, 0.05f};       // standard slot for min_strand / metrics
};

// Returns the chosen machine index, or -1 if the task fits nowhere.
int pick_machine(const Cluster& c, Res d, Policy p, std::mt19937& rng,
                 const PickCfg& cfg);
