#include "policy.h"

#include <cmath>
#include <cstring>
#include <utility>

static const std::pair<const char*, Policy> kPolicies[] = {
    {"first_fit", Policy::FirstFit}, {"random", Policy::Random},
    {"best_fit", Policy::BestFit},   {"worst_fit", Policy::WorstFit},
    {"dot", Policy::Dot},            {"cosine", Policy::Cosine},
    {"norm2", Policy::NormL2},       {"balance", Policy::Balance},
    {"epvm", Policy::Epvm},          {"min_strand", Policy::MinStrand},
    {"alpha_evolve", Policy::AlphaEvolve},
    {"ae_tight", Policy::AeTight},   {"ae_shape", Policy::AeShape},
    {"ae_pow", Policy::AePow},       {"tetris", Policy::Tetris},
    {"slot_loss", Policy::SlotLoss}, {"cheby", Policy::Cheby},
    {"align_fill", Policy::AlignFill},
    {"imbalance_wt", Policy::ImbalanceWt},
    {"convex_spread", Policy::ConvexSpread},
    {"evo_search", Policy::EvoSearch},
};

const char* policy_name(Policy p) {
  for (auto& [name, pol] : kPolicies)
    if (pol == p) return name;
  return "?";
}

bool parse_policy(const std::string& s, Policy* out) {
  for (auto& [name, pol] : kPolicies)
    if (s == name) {
      *out = pol;
      return true;
    }
  return false;
}

std::vector<Policy> all_policies() {
  std::vector<Policy> v;
  for (auto& [name, pol] : kPolicies) v.push_back(pol);
  return v;
}

template <Policy P>
static inline float score_one(const Cluster& c, int i, Res d,
                              const PickCfg& cfg) {
  float cc = c.cap_cpu[i], cm = c.cap_mem[i];
  float fc = c.free_cpu[i], fm = c.free_mem[i];
  float rc = fc - d.cpu, rm = fm - d.mem;  // residual after placement
  float nrc = rc / cc, nrm = rm / cm;      // normalized residual
  float uc = 1.f - nrc, um = 1.f - nrm;    // post-placement utilization

  if constexpr (P == Policy::BestFit) return uc + um;
  if constexpr (P == Policy::WorstFit) return -(uc + um);
  if constexpr (P == Policy::Dot)
    return (d.cpu / cc) * (fc / cc) + (d.mem / cm) * (fm / cm);
  if constexpr (P == Policy::Cosine) {
    float dc = d.cpu / cc, dm = d.mem / cm, gc = fc / cc, gm = fm / cm;
    float num = dc * gc + dm * gm;
    float den = std::sqrt((dc * dc + dm * dm) * (gc * gc + gm * gm)) + 1e-12f;
    return num / den;
  }
  if constexpr (P == Policy::NormL2) return -(nrc * nrc + nrm * nrm);
  if constexpr (P == Policy::Balance) return -std::fabs(nrc - nrm);
  if constexpr (P == Policy::Epvm) {
    constexpr float kLn10 = 2.302585093f;
    float uc0 = 1.f - fc / cc, um0 = 1.f - fm / cm;
    return -(std::exp(uc * kLn10) - std::exp(uc0 * kLn10) +
             std::exp(um * kLn10) - std::exp(um0 * kLn10));
  }
  if constexpr (P == Policy::MinStrand) {
    float stranded = 0.f;
    if (rm < cfg.slot.mem) stranded += nrc;  // CPU stranded by memory
    if (rc < cfg.slot.cpu) stranded += nrm;  // memory stranded by CPU
    return -stranded + 0.01f * (uc + um);
  }
  if constexpr (P == Policy::AlphaEvolve) {
    // AlphaEvolve paper, Fig. 6. Feasibility (f >= d > 0) guarantees the
    // ratios are positive and finite.
    float a = d.cpu / fc, b = d.mem / fm;
    return -(a + b + b / a + a / b);
  }
  if constexpr (P == Policy::AeTight) {
    float a = d.cpu / fc, b = d.mem / fm;
    return (a + b) - (b / a + a / b);
  }
  if constexpr (P == Policy::AeShape) {
    float a = d.cpu / fc, b = d.mem / fm;
    return -(b / a + a / b);
  }
  if constexpr (P == Policy::AePow) {
    float a = d.cpu / fc, b = d.mem / fm;
    float r1 = b / a, r2 = a / b;
    return -(a + b + r1 * r1 + r2 * r2);
  }
  if constexpr (P == Policy::Tetris)  // raw dot: favors large aligned machines
    return d.cpu * fc + d.mem * fm;
  if constexpr (P == Policy::SlotLoss) {
    auto slots = [&](float x, float y) {
      return std::floor(std::min(x / cfg.slot.cpu, y / cfg.slot.mem));
    };
    float lost = slots(fc, fm) - slots(rc, rm);
    return -lost + 0.01f * (uc + um);  // tiny best-fit tiebreak
  }
  if constexpr (P == Policy::Cheby) return -std::max(nrc, nrm);
  if constexpr (P == Policy::AlignFill) {
    float dc = d.cpu / cc, dm = d.mem / cm, gc = fc / cc, gm = fm / cm;
    float cosv = (dc * gc + dm * gm) /
                 (std::sqrt((dc * dc + dm * dm) * (gc * gc + gm * gm)) + 1e-12f);
    return cosv + 0.5f * (uc + um);
  }
  if constexpr (P == Policy::ImbalanceWt)
    return -std::fabs(nrc - nrm) * (nrc + nrm);
  if constexpr (P == Policy::ConvexSpread)
    return -(1.f / (1.05f - uc) + 1.f / (1.05f - um));
  if constexpr (P == Policy::EvoSearch) {
    // Evolved genome (bin/evolve, day-1 peak snapshot, seed 1, gen 20):
    //   w = {-0.074, -0.195, +0.100, 0, +0.464, +0.648}, p1 = 0.644,
    //   p2 = 1.013 (~1; dropped for speed) over
    //   -(w0*a^p1 + w1*b^p1 + w2*(b/a)^p2 + w3*(a/b)^p2
    //     + w4*(uc+um) + w5*|nrc-nrm|).
    // Reads as: dominant residual-balance penalty, mild spreading, slight
    // tight-fit pull on the per-dimension demand/free ratios.
    float a = d.cpu / fc, b = d.mem / fm;
    return -(-0.074f * std::pow(a, 0.644f) - 0.195f * std::pow(b, 0.644f) +
             0.100f * (b / a) + 0.464f * (uc + um) +
             0.648f * std::fabs(nrc - nrm));
  }
  return 0.f;
}

template <Policy P>
static int scan(const Cluster& c, Res d, const PickCfg& cfg, const int* idx,
                int n) {
  int best = -1;
  float best_score = -1e30f;
  for (int j = 0; j < n; ++j) {
    int i = idx ? idx[j] : j;
    if (!c.fits(i, d)) continue;
    if constexpr (P == Policy::FirstFit) return i;
    float s = score_one<P>(c, i, d, cfg);
    if (s > best_score) {
      best_score = s;
      best = i;
    }
  }
  return best;
}

static int scan_random(const Cluster& c, Res d, std::mt19937& rng,
                       const int* idx, int n) {
  // Reservoir sample one feasible machine.
  int chosen = -1, count = 0;
  for (int j = 0; j < n; ++j) {
    int i = idx ? idx[j] : j;
    if (!c.fits(i, d)) continue;
    ++count;
    if ((int)(rng() % count) == 0) chosen = i;
  }
  return chosen;
}

static int dispatch(const Cluster& c, Res d, Policy p, std::mt19937& rng,
                    const PickCfg& cfg, const int* idx, int n) {
  switch (p) {
    case Policy::FirstFit:  return scan<Policy::FirstFit>(c, d, cfg, idx, n);
    case Policy::Random:    return scan_random(c, d, rng, idx, n);
    case Policy::BestFit:   return scan<Policy::BestFit>(c, d, cfg, idx, n);
    case Policy::WorstFit:  return scan<Policy::WorstFit>(c, d, cfg, idx, n);
    case Policy::Dot:       return scan<Policy::Dot>(c, d, cfg, idx, n);
    case Policy::Cosine:    return scan<Policy::Cosine>(c, d, cfg, idx, n);
    case Policy::NormL2:    return scan<Policy::NormL2>(c, d, cfg, idx, n);
    case Policy::Balance:   return scan<Policy::Balance>(c, d, cfg, idx, n);
    case Policy::Epvm:      return scan<Policy::Epvm>(c, d, cfg, idx, n);
    case Policy::MinStrand: return scan<Policy::MinStrand>(c, d, cfg, idx, n);
    case Policy::AlphaEvolve:
      return scan<Policy::AlphaEvolve>(c, d, cfg, idx, n);
    case Policy::AeTight:   return scan<Policy::AeTight>(c, d, cfg, idx, n);
    case Policy::AeShape:   return scan<Policy::AeShape>(c, d, cfg, idx, n);
    case Policy::AePow:     return scan<Policy::AePow>(c, d, cfg, idx, n);
    case Policy::Tetris:    return scan<Policy::Tetris>(c, d, cfg, idx, n);
    case Policy::SlotLoss:  return scan<Policy::SlotLoss>(c, d, cfg, idx, n);
    case Policy::Cheby:     return scan<Policy::Cheby>(c, d, cfg, idx, n);
    case Policy::AlignFill: return scan<Policy::AlignFill>(c, d, cfg, idx, n);
    case Policy::ImbalanceWt:
      return scan<Policy::ImbalanceWt>(c, d, cfg, idx, n);
    case Policy::ConvexSpread:
      return scan<Policy::ConvexSpread>(c, d, cfg, idx, n);
    case Policy::EvoSearch: return scan<Policy::EvoSearch>(c, d, cfg, idx, n);
  }
  return -1;
}

int pick_machine(const Cluster& c, Res d, Policy p, std::mt19937& rng,
                 const PickCfg& cfg) {
  int n = c.n();
  if (cfg.sample_k > 0 && cfg.sample_k < n) {
    thread_local std::vector<int> idx;
    idx.resize(cfg.sample_k);
    for (int j = 0; j < cfg.sample_k; ++j) idx[j] = (int)(rng() % n);
    int m = dispatch(c, d, p, rng, cfg, idx.data(), cfg.sample_k);
    if (m >= 0 || !cfg.full_scan_fallback) return m;
    // Fall through to a full scan so sampling never causes spurious
    // infeasibility in the packing experiments.
  }
  return dispatch(c, d, p, rng, cfg, nullptr, n);
}
