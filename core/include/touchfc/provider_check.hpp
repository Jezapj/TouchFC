#pragma once

#include "touchfc/match_info.hpp"

#include <cstdint>

namespace touchfc {

// The provider's score for a fixture: live (state 2) the score it shows now,
// which lags the broadcast by up to a minute or two; final (state 3) the
// final score. Both with the scoring plays (time, kind, scorer). A check on
// the scorebug read that does not come from the pixels.
struct ProviderScore {
  static constexpr int kPlays = 24;
  std::uint8_t state = 0;  // 0 unknown, 1 not started, 2 in play, 3 finished
  int score[2] = {-1, -1};  // home, away (team order)
  int n = 0;                // scoring plays, in match order
  GoalInfo play[kPlays]{};  // minute, sec, side, kind, own goal, name
};

// The provider's view of side s showing v at match clock clock_ms (-1
// unknown): 1 it fits, 0 no view, -1 it does not fit.
// Live: fits when it is the provider's score, does not fit below it, and has
// no view above it (the provider lags). Final: more than the final score does
// not fit; with the clock and the plays known, v must lie between the goals
// scored by two minutes before and those by two minutes after (eight around
// 45 and 90, where a stopped clock hides stoppage time). An own goal may
// count for either side (providers credit it differently).
inline int provider_view(const ProviderScore& p, int s, int v, int clock_ms) noexcept {
  if (v < 0 || s < 0 || s > 1) return 0;
  if (p.state == 2) return p.score[s] < 0 ? 0 : v == p.score[s] ? 1 : v < p.score[s] ? -1 : 0;
  if (p.state != 3 || p.score[s] < 0) return 0;
  if (v > p.score[s]) return -1;
  const int total = p.score[0] + p.score[1];
  if (clock_ms < 0 || p.n < total) return 0;  // no clock, or plays missing
  const int m = clock_ms / 60000 + 1;
  const int slack = (m >= 45 && m <= 47) || (m >= 90 && m <= 92) ? 8 : 2;
  int lo = 0, hi = 0;
  for (int k = 0; k < p.n && k < ProviderScore::kPlays; ++k) {
    const GoalInfo& g = p.play[k];
    const bool mine = g.side == s;
    if (mine && !g.own_goal && g.minute <= m - 2) ++lo;
    if ((mine || g.own_goal) && g.minute <= m + slack) ++hi;
  }
  if (hi > p.score[s]) hi = p.score[s];
  return v >= lo && v <= hi ? 1 : -1;
}

// Side s's goals the match clock is past by slack_ms (each play's time plus
// slack at or before clock_ms), at most the provider's score; -1 no view
// (not in play or finished, no clock, or plays missing). The scorebug and
// the shot detector get that long to find a goal before the provider's is
// taken.
inline int provider_due(const ProviderScore& p, int s, int clock_ms, int slack_ms) noexcept {
  if (s < 0 || s > 1 || (p.state != 2 && p.state != 3) || p.score[s] < 0 || clock_ms < 0) return -1;
  if (p.n < p.score[0] + p.score[1]) return -1;
  int n = 0;
  for (int k = 0; k < p.n && k < ProviderScore::kPlays; ++k)
    if (p.play[k].side == s && static_cast<std::int64_t>(p.play[k].sec) * 1000 + slack_ms <= clock_ms) ++n;
  return n < p.score[s] ? n : p.score[s];
}

// The kth play of side s (0 its first goal), nullptr if not listed.
inline const GoalInfo* provider_play(const ProviderScore& p, int s, int k) noexcept {
  for (int i = 0; i < p.n && i < ProviderScore::kPlays; ++i)
    if (p.play[i].side == s && k-- == 0) return &p.play[i];
  return nullptr;
}

// Whether the provider backs side s going from cur (-1 unknown) to v: 1 yes,
// -1 no, 0 no view (no provider score). Live, a stream may be behind or
// ahead of it: a score up to the provider's is backed (it has counted that
// goal), a goal taken back only when the provider does not have it either.
// Finished: provider_view (the clock and the plays place it).
inline int provider_backs(const ProviderScore& p, int s, int cur, int v, int clock_ms) noexcept {
  if (v < 0 || s < 0 || s > 1 || v == cur) return 0;
  if (p.state == 3) return provider_view(p, s, v, clock_ms);
  if (p.state != 2 || p.score[s] < 0) return 0;
  if (cur < 0 || v > cur) return v <= p.score[s] ? 1 : -1;
  return p.score[s] <= v ? 1 : -1;
}

// Both sides of a change (cur to h, a) in one: -1 if a changed side does not
// fit, 1 if every changed side fits, else 0.
inline int provider_prior(const ProviderScore& p, int cur_h, int cur_a, int h, int a, int clock_ms) noexcept {
  const int cur[2] = {cur_h, cur_a}, rd[2] = {h, a};
  int fits = 0, changed = 0;
  for (int s = 0; s < 2; ++s) {
    if (rd[s] < 0 || rd[s] == cur[s]) continue;
    ++changed;
    const int v = provider_view(p, s, rd[s], clock_ms);
    if (v < 0) return -1;
    fits += v;
  }
  return changed && fits == changed ? 1 : 0;
}

}  // namespace touchfc
