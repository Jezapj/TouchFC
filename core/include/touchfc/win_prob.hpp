#pragma once

#include <algorithm>
#include <cmath>

namespace touchfc {

// Match outcome odds from two independent Poisson goal counts. Pre-match the
// goal means come from the bookmaker's 1X2 odds (fit_goal_means); in play the
// rest of the match is scaled by the time left, nudged by the vision xG rate
// and red cards, and added to the current score. A rough model for the
// overlay, not a betting one.
struct Outcome {
  float home = 0.f, draw = 0.f, away = 0.f;
};

inline constexpr int kWinGoalsMax = 10;  // goals per side summed over (the tail past it is tiny)
inline constexpr float kWinPriorHome = 1.45f, kWinPriorAway = 1.2f;  // league-average means, no odds
inline constexpr float kMatchMinutes = 95.f;  // 90 plus typical stoppage

// American moneyline (+150, -200) to the implied probability, margin included.
inline float moneyline_prob(float ml) noexcept {
  if (ml >= 100.f) return 100.f / (ml + 100.f);
  if (ml <= -100.f) return -ml / (-ml + 100.f);
  return 0.f;
}

// Final result probabilities: score now (gh, ga), and lh, la more goals expected.
inline Outcome poisson_outcome(float lh, float la, int gh = 0, int ga = 0) noexcept {
  float ph[kWinGoalsMax + 1], pa[kWinGoalsMax + 1];
  auto fill = [](float l, float* p) {
    l = std::fmax(0.f, l);
    p[0] = std::exp(-l);
    for (int k = 1; k <= kWinGoalsMax; ++k) p[k] = p[k - 1] * l / static_cast<float>(k);
  };
  fill(lh, ph);
  fill(la, pa);
  Outcome o;
  for (int i = 0; i <= kWinGoalsMax; ++i)
    for (int j = 0; j <= kWinGoalsMax; ++j) {
      const float p = ph[i] * pa[j];
      const int d = (gh + i) - (ga + j);
      (d > 0 ? o.home : d < 0 ? o.away : o.draw) += p;
    }
  const float s = o.home + o.draw + o.away;
  if (s > 0.f) {
    o.home /= s;
    o.draw /= s;
    o.away /= s;
  }
  return o;
}

// Goal means whose outcome matches p (home, draw, away; normalised here).
// Nested bisection: for a total, the split that gives home minus away; then
// the total that gives the draw (fewer goals, more draws).
inline void fit_goal_means(const float p[3], float& lh, float& la) noexcept {
  const float s = p[0] + p[1] + p[2];
  lh = kWinPriorHome;
  la = kWinPriorAway;
  if (!(s > 0.f)) return;
  const float tgt_diff = (p[0] - p[2]) / s, tgt_draw = p[1] / s;
  auto split = [&](float total, float& h, float& a) {
    float lo = -0.98f, hi = 0.98f;  // share: h = total (1 + share) / 2
    for (int it = 0; it < 30; ++it) {
      const float mid = 0.5f * (lo + hi);
      const Outcome o = poisson_outcome(0.5f * total * (1.f + mid), 0.5f * total * (1.f - mid));
      (o.home - o.away < tgt_diff ? lo : hi) = mid;
    }
    const float sh = 0.5f * (lo + hi);
    h = 0.5f * total * (1.f + sh);
    a = 0.5f * total * (1.f - sh);
  };
  float lo = 0.6f, hi = 6.f;
  for (int it = 0; it < 30; ++it) {
    const float mid = 0.5f * (lo + hi);
    float h, a;
    split(mid, h, a);
    (poisson_outcome(h, a).draw > tgt_draw ? lo : hi) = mid;
  }
  split(0.5f * (lo + hi), lh, la);
}

struct WinInput {
  float pre_h = kWinPriorHome, pre_a = kWinPriorAway;  // pre-match goal means
  float minute = 0.f;           // match clock, minutes played
  int goals_h = 0, goals_a = 0;
  float xg_h = 0.f, xg_a = 0.f;  // vision xG so far
  float seen_min = 0.f;         // minutes of play that xG covers
  int reds_h = 0, reds_a = 0;
};

// Live odds. The vision xG rate counts for at most 40% of the rest of the
// match, more as more play has been seen. A red card costs its side about a
// quarter of its rate and gives the other side a sixth more.
inline Outcome live_outcome(const WinInput& in) noexcept {
  const float left = std::fmax(0.f, kMatchMinutes - std::fmax(0.f, in.minute)) / kMatchMinutes;
  float rh = in.pre_h, ra = in.pre_a;
  if (in.seen_min > 1.f) {
    const float w = 0.4f * in.seen_min / (in.seen_min + 30.f);
    const float per = kMatchMinutes / in.seen_min;
    rh = (1.f - w) * rh + w * std::fmin(6.f, in.xg_h * per);
    ra = (1.f - w) * ra + w * std::fmin(6.f, in.xg_a * per);
  }
  const int rd_h = std::clamp(in.reds_h, 0, 3), rd_a = std::clamp(in.reds_a, 0, 3);
  rh *= std::pow(0.75f, static_cast<float>(rd_h)) * std::pow(1.17f, static_cast<float>(rd_a));
  ra *= std::pow(0.75f, static_cast<float>(rd_a)) * std::pow(1.17f, static_cast<float>(rd_h));
  return poisson_outcome(rh * left, ra * left, in.goals_h, in.goals_a);
}

}  // namespace touchfc
