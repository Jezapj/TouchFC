#pragma once

#include "touchfc/events.hpp"
#include "touchfc/match_info.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace touchfc {

// M18: match flow. Momentum per match minute, defensive line heights, the
// half-time change of ends, pop-up news for present, the lineup graphic's
// layout and scorer names from OCR text. Fixed-size, no allocation: the
// trackers run on T3.

// T3 -> present, for the pop-ups.
enum class FeedKind : std::uint8_t { Shot = 0, KeyPass, Turnover, Goal, SecondHalf, Card, Sub };  // Card, Sub: present only

struct FeedItem {
  FeedKind kind = FeedKind::Shot;
  std::uint8_t team = 0;  // 1 A, 2 B: the team that shot, passed, won the ball or scored
  std::uint8_t pad[2]{};
  float xg = 0.f;         // shots and key passes
};

inline constexpr int kFlowBins = 130;  // one per match minute
inline constexpr float kFlowShotBase = 1.f;
inline constexpr float kFlowShotXg = 4.f;
inline constexpr float kFlowKeyPass = 0.5f;
inline constexpr float kFlowKeyPassXg = 2.f;
inline constexpr float kFlowGoal = 3.f;
inline constexpr float kFlowThirdMult = 3.5f;  // possession in the attacking third counts this much more
inline constexpr float kFlowPass = 0.3f;       // a completed pass ending in the attacking third
inline constexpr float kFlowPassXt = 6.f;      // ... plus this times the xT it gained
inline constexpr float kFlowHighWin = 0.4f;    // the ball won in the other team's half
inline constexpr int kFlowShots = 64;          // shots kept for the chart's marks
inline constexpr int kFlowPasses = 160;        // passes kept per team for the pass map

// A pass in half metres, turned so the passing team attacks +x.
struct PassMark {
  std::int8_t sx = 0, sy = 0, ex = 0, ey = 0;
  std::uint8_t ok = 0;
  float x0() const noexcept { return 0.5f * static_cast<float>(sx); }
  float y0() const noexcept { return 0.5f * static_cast<float>(sy); }
  float x1() const noexcept { return 0.5f * static_cast<float>(ex); }
  float y1() const noexcept { return 0.5f * static_cast<float>(ey); }
};

// Back line height is metres from the team's own goal line.
struct LineStats {
  float sum_m[2]{};    // height x seconds
  float seen_s[2]{};   // seconds the line was in view
  float high_s[2]{};   // ... and at or past the high-line mark
  float cur_m[2] = {-1.f, -1.f};  // smoothed; -1 not seen yet
  float box_s[2]{};    // seconds with two or more players in the other box
  float play_s = 0.f;  // in-play seconds with a valid pitch

  float avg_m(int t) const noexcept { return seen_s[t] > 0.f ? sum_m[t] / seen_s[t] : -1.f; }
  float high_pct(int t) const noexcept { return seen_s[t] > 0.f ? 100.f * high_s[t] / seen_s[t] : 0.f; }
  float box_pct(int t) const noexcept { return play_s > 0.f ? 100.f * box_s[t] / play_s : 0.f; }
  void swap() noexcept {
    std::swap(sum_m[0], sum_m[1]);
    std::swap(seen_s[0], seen_s[1]);
    std::swap(high_s[0], high_s[1]);
    std::swap(cur_m[0], cur_m[1]);
    std::swap(box_s[0], box_s[1]);
  }
};

struct FlowSnapshot {
  float threat[2][kFlowBins]{};  // attacking threat per team per minute
  LineStats line{};
  std::int16_t cur_bin = 0;
  std::int16_t max_bin = -1;    // last minute with data
  std::int16_t half2_bin = -1;  // minute the second half started
  std::uint8_t goal_n = 0;
  std::uint8_t pad = 0;
  struct Mark {
    std::uint8_t bin = 0;
    std::uint8_t team = 0;  // 1 or 2
  } goals[16]{};
  struct ShotMark {
    std::uint8_t bin = 0;
    std::uint8_t team = 0;  // 1 or 2
    std::uint8_t xg = 0;    // hundredths
    std::uint8_t pad = 0;
  } shots[kFlowShots]{};    // the first kFlowShots of the match
  std::uint16_t shot_n = 0;
  std::uint16_t pad2 = 0;
  // The last kFlowPasses passes per team, a ring: pass_n counts every pass.
  PassMark passes[2][kFlowPasses]{};
  std::uint32_t pass_n[2]{};
  int pass_count(int t) const noexcept {
    return pass_n[t] < static_cast<std::uint32_t>(kFlowPasses) ? static_cast<int>(pass_n[t]) : kFlowPasses;
  }
};

static_assert(std::is_trivially_copyable_v<FlowSnapshot>);
static_assert(std::is_trivially_copyable_v<FeedItem>);

// Chart value for a minute: team A's threat minus team B's, smoothed 1-2-1 so
// one shot does not make a spike one bin wide. Positive: A more threatening.
inline float flow_value(const FlowSnapshot& s, int bin) noexcept {
  auto d = [&](int b) { return b < 0 || b >= kFlowBins ? 0.f : s.threat[0][b] - s.threat[1][b]; };
  return 0.25f * d(bin - 1) + 0.5f * d(bin) + 0.25f * d(bin + 1);
}

// The chart's curve over the first n minutes: A's threat minus B's, each
// minute a Gaussian blend of the three either side (sigma 1.3 minutes) so
// pressure reads as a wave, not one spike per event; then scaled so the
// typical minute sits near half height (1.4 x the 75th percentile of the
// magnitudes, at least 0.6) and squashed by tanh into -1..1, so a goal or a
// big chance tops out instead of flattening everything else.
inline void flow_curve(const FlowSnapshot& s, float* out, int n) noexcept {
  if (n <= 0) return;
  if (n > kFlowBins) n = kFlowBins;
  constexpr int kR = 3;
  float w[kR + 1];
  for (int d = 0; d <= kR; ++d) w[d] = std::exp(-0.5f * static_cast<float>(d * d) / (1.3f * 1.3f));
  float mag[kFlowBins];
  for (int b = 0; b < n; ++b) {
    float v = 0.f, ws = 0.f;
    for (int d = -kR; d <= kR; ++d) {
      const int k = b + d;
      if (k < 0 || k >= n) continue;
      const float wk = w[d < 0 ? -d : d];
      v += wk * (s.threat[0][k] - s.threat[1][k]);
      ws += wk;
    }
    out[b] = ws > 0.f ? v / ws : 0.f;
    mag[b] = std::fabs(out[b]);
  }
  std::sort(mag, mag + n);
  const float scale = std::fmax(0.6f, 1.4f * mag[(n - 1) * 3 / 4]);
  for (int b = 0; b < n; ++b) out[b] = std::tanh(out[b] / scale);
}

struct LinePlayer {
  float x = 0.f, y = 0.f;
  std::uint8_t team = 0;    // 1 or 2
  std::uint8_t keeper = 0;  // the detector's goalkeeper class
};

// Height of one team's back line. dir: +1 when that team attacks +x.
// view_x0..view_x1 is the pitch x range in the picture: the broadcast shows
// about a third of the pitch, so the deepest players on screen are the back
// line only when the picture reaches behind them (or to the goal line).
inline bool def_line_m(const LinePlayer* p, int n, int team, int dir, float view_x0, float view_x1,
                       float& out) noexcept {
  float ax[32];
  int m = 0;
  for (int i = 0; i < n && m < 32; ++i)
    if (p[i].team == team && !p[i].keeper) ax[m++] = dir >= 0 ? p[i].x : -p[i].x;
  if (m < 3) return false;
  std::sort(ax, ax + m);
  int first = 0;
  // A keeper the detector called a player: alone near the goal line.
  if (ax[0] < -52.5f + 12.f && ax[1] - ax[0] > 8.f) first = 1;
  if (m - first < 3) return false;
  const float edge = dir >= 0 ? view_x0 : -view_x1;  // own-goal side of the picture
  if (edge > -52.5f + 2.f && ax[first] < edge + 4.f) return false;
  const int k = m - first >= 5 ? 3 : 2;
  float sum = 0.f;
  for (int i = 0; i < k; ++i) sum += ax[first + i];
  out = std::clamp(sum / static_cast<float>(k) + 52.5f, 0.f, 105.f);
  return true;
}

// Accumulates the flow on T3. Bins are match minutes (the caller picks the
// scorebug clock or the play clock).
class MatchFlow {
 public:
  const FlowSnapshot& snapshot() const noexcept { return s_; }

  void set_bin(int bin) noexcept { s_.cur_bin = static_cast<std::int16_t>(clamp_bin(bin)); }

  // A frame in play with a holder: possession weighted by how dangerous the
  // ball's position is for that team (xT), so a spell in the box counts for
  // far more than one in the team's own half. The attacking third counts
  // extra, so sustained pressure shows without a shot.
  void possession(float dt, std::uint8_t team, float bx, float by, int attack_dir) noexcept {
    if ((team != 1 && team != 2) || dt <= 0.f || dt > 0.5f) return;
    const int dir = team == 2 ? -attack_dir : attack_dir;
    const bool third = bx * static_cast<float>(dir) > 17.5f;
    add(team, xt_at(bx, by, dir) * (third ? kFlowThirdMult : 1.f) * dt);
  }
  void shot(std::uint8_t team, float xg) noexcept {
    add(team, kFlowShotBase + kFlowShotXg * xg);
    if ((team == 1 || team == 2) && s_.shot_n < kFlowShots)
      s_.shots[s_.shot_n++] = {static_cast<std::uint8_t>(s_.cur_bin), team,
                               static_cast<std::uint8_t>(std::lround(std::fmin(1.f, std::fmax(0.f, xg)) * 100.f)), 0};
  }
  // A ball won in the other team's half: the press is part of the pressure.
  void high_win(std::uint8_t team) noexcept { add(team, kFlowHighWin); }
  void key_pass(std::uint8_t team, float xg = 0.f) noexcept { add(team, kFlowKeyPass + kFlowKeyPassXg * xg); }
  // Every pass goes to the pass map; a completed one that ends in the
  // attacking third adds a little threat. attack_dir: team A's.
  void pass(std::uint8_t team, float sx, float sy, float ex, float ey, bool ok, int attack_dir) noexcept {
    if (team != 1 && team != 2) return;
    const int dir = team == 2 ? -attack_dir : attack_dir;
    const float f = static_cast<float>(dir);
    auto q = [&](float m) {
      const float v = std::round(2.f * f * m);
      return static_cast<std::int8_t>(v < -127.f ? -127.f : v > 127.f ? 127.f : v);
    };
    const int t = team - 1;
    s_.passes[t][s_.pass_n[t] % kFlowPasses] = {q(sx), q(sy), q(ex), q(ey), static_cast<std::uint8_t>(ok ? 1 : 0)};
    ++s_.pass_n[t];
    if (ok && ex * f > 17.5f)
      add(team, kFlowPass + kFlowPassXt * std::fmax(0.f, xt_at(ex, ey, dir) - xt_at(sx, sy, dir)));
  }
  // The mark on the chart, and a jump for the scoring team.
  void goal(std::uint8_t team) noexcept {
    if (team != 1 && team != 2) return;
    add(team, kFlowGoal);
    if (s_.goal_n < 16) s_.goals[s_.goal_n++] = {static_cast<std::uint8_t>(s_.cur_bin), team};
  }
  // A goal the scorebug took back (a misread, or ruled out): the team's
  // newest mark goes, and the jump it added.
  void undo_goal(std::uint8_t team) noexcept {
    for (int i = s_.goal_n - 1; i >= 0; --i) {
      if (s_.goals[i].team != team) continue;
      const int b = s_.goals[i].bin;
      s_.threat[team - 1][b] = std::fmax(0.f, s_.threat[team - 1][b] - kFlowGoal);
      for (int k = i; k + 1 < s_.goal_n; ++k) s_.goals[k] = s_.goals[k + 1];
      --s_.goal_n;
      return;
    }
  }
  // A shot added for a goal that was taken back: the team's newest mark goes,
  // and the threat it added.
  void undo_shot(std::uint8_t team) noexcept {
    for (int i = s_.shot_n - 1; i >= 0; --i) {
      if (s_.shots[i].team != team) continue;
      const int b = s_.shots[i].bin;
      const float xg = static_cast<float>(s_.shots[i].xg) * 0.01f;
      s_.threat[team - 1][b] = std::fmax(0.f, s_.threat[team - 1][b] - (kFlowShotBase + kFlowShotXg * xg));
      for (int k = i; k + 1 < s_.shot_n; ++k) s_.shots[k] = s_.shots[k + 1];
      --s_.shot_n;
      return;
    }
  }
  // The user's reset: threat, shots, passes and lines from zero. The minute,
  // the half-time mark and the goals are the match's, not ours, so they stay.
  void reset() noexcept {
    FlowSnapshot n{};
    n.cur_bin = s_.cur_bin;
    n.half2_bin = s_.half2_bin;
    n.goal_n = s_.goal_n;
    for (int i = 0; i < s_.goal_n; ++i) n.goals[i] = s_.goals[i];
    s_ = n;
  }
  void second_half() noexcept { s_.half2_bin = s_.cur_bin; }
  void first_half() noexcept { s_.half2_bin = -1; }

  // attack_dir: team A's. high_m: a line this far from its goal is high.
  void line(float dt, const LinePlayer* p, int n, int attack_dir, float view_x0, float view_x1,
            float high_m) noexcept {
    if (dt <= 0.f || dt > 0.5f) return;
    LineStats& l = s_.line;
    l.play_s += dt;
    for (int t = 0; t < 2; ++t) {
      const int dir = t == 0 ? attack_dir : -attack_dir;
      float h = 0.f;
      if (def_line_m(p, n, t + 1, dir, view_x0, view_x1, h)) {
        l.sum_m[t] += h * dt;
        l.seen_s[t] += dt;
        if (h >= high_m) l.high_s[t] += dt;
        l.cur_m[t] = l.cur_m[t] < 0.f ? h : l.cur_m[t] + std::fmin(1.f, dt / 1.5f) * (h - l.cur_m[t]);
      }
      int in_box = 0;
      for (int i = 0; i < n; ++i) {
        if (p[i].team != t + 1 || p[i].keeper) continue;
        const float ax = dir >= 0 ? p[i].x : -p[i].x;
        if (ax > 36.f && ax <= 52.5f && std::fabs(p[i].y) < 20.16f) ++in_box;
      }
      if (in_box >= 2) l.box_s[t] += dt;
    }
  }

  void swap_teams() noexcept {
    for (int b = 0; b < kFlowBins; ++b) std::swap(s_.threat[0][b], s_.threat[1][b]);
    for (int i = 0; i < s_.goal_n; ++i) s_.goals[i].team = static_cast<std::uint8_t>(3 - s_.goals[i].team);
    for (int i = 0; i < s_.shot_n; ++i) s_.shots[i].team = static_cast<std::uint8_t>(3 - s_.shots[i].team);
    s_.line.swap();
    std::swap(s_.passes[0], s_.passes[1]);
    std::swap(s_.pass_n[0], s_.pass_n[1]);
  }

 private:
  static int clamp_bin(int b) noexcept { return b < 0 ? 0 : b >= kFlowBins ? kFlowBins - 1 : b; }
  void add(std::uint8_t team, float v) noexcept {
    if (team != 1 && team != 2) return;
    s_.threat[team - 1][s_.cur_bin] += v;
    if (s_.cur_bin > s_.max_bin) s_.max_bin = s_.cur_bin;
  }
  FlowSnapshot s_{};
};

// The teams change ends at half time. The break is the one long gap in play:
// with a scorebug clock it must come after the 40th minute; without one, after
// 25 minutes of match and twice as long. True once, on the first frame in play
// of the second half.
class HalfTime {
 public:
  bool step(float t_s, bool dead, int clock_ms, float gap_s) noexcept {
    if (done_ || dead) return false;
    bool start = false;
    if (last_live_ >= 0.f && gap_s > 0.f) {
      const float gap = t_s - last_live_;
      if (clock_before_ >= 0) start = gap >= gap_s && clock_before_ >= 40 * 60000 && clock_before_ < 60 * 60000;
      else start = gap >= 2.f * gap_s && last_live_ - first_live_ >= 25.f * 60.f;
    }
    if (first_live_ < 0.f) first_live_ = t_s;
    last_live_ = t_s;
    clock_before_ = clock_ms;
    done_ = start;
    return start;
  }
  bool second_half() const noexcept { return done_; }
  // The user's pick; automatic detection stops once in the second half.
  void force(bool second) noexcept { done_ = second; }

 private:
  float first_live_ = -1.f, last_live_ = -1.f;
  int clock_before_ = -1;
  bool done_ = false;
};

namespace detail {
inline char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
// Letters, and the bytes of an accented letter in UTF-8.
inline bool wordch(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (static_cast<unsigned char>(c) & 0x80u) != 0;
}
// needle as a whole word in hay, ASCII case-insensitive.
inline bool find_word(const char* hay, const char* needle, int nlen) noexcept {
  const int hlen = static_cast<int>(std::strlen(hay));
  for (int i = 0; i + nlen <= hlen; ++i) {
    if (i > 0 && wordch(hay[i - 1])) continue;
    if (i + nlen < hlen && wordch(hay[i + nlen])) continue;
    int k = 0;
    while (k < nlen && lower(hay[i + k]) == lower(needle[k])) ++k;
    if (k == nlen) return true;
  }
  return false;
}
}  // namespace detail

// The surname a broadcaster prints: the last word of the name.
inline const char* surname(const char* name) noexcept {
  const char* s = name;
  for (const char* p = name; *p; ++p)
    if (*p == ' ' && p[1]) s = p + 1;
  return s;
}

// A squad surname in OCR text (the goal caption beside the scorebug). The
// longest match wins; surnames under 3 letters are skipped. side: 0 home.
inline bool find_player(const char* text, const MatchInfo& m, int& side, int& idx) noexcept {
  int best = 0, bs = 0, bi = 0;
  for (int s = 0; s < 2; ++s) {
    const TeamInfo& t = m.team[s];
    for (int i = 0; i < t.n && i < kSquadMax; ++i) {
      const char* sn = surname(t.squad[i].name);
      const int len = static_cast<int>(std::strlen(sn));
      if (len < 3) continue;
      // Among equal surnames, a player on the pitch beats one on the bench.
      const bool better = len > best || (len == best && t.squad[i].starter && !m.team[bs].squad[bi].starter);
      if (!better || !detail::find_word(text, sn, len)) continue;
      best = len;
      bs = s;
      bi = i;
    }
  }
  if (best == 0) return false;
  side = bs;
  idx = bi;
  return true;
}

// A card caption in OCR text: "RED CARD", "Yellow card", "REDCARD", or
// "SECOND YELLOW" (a red). Whole words only: "Fred Cardoso" is not one.
// 0 none, kCardYellow or kCardRed.
inline std::uint8_t card_caption(const char* text) noexcept {
  char w[32][16];
  int n = 0;
  for (const char* p = text; *p && n < 32;) {
    if (!detail::wordch(*p)) {
      ++p;
      continue;
    }
    int k = 0;
    while (detail::wordch(*p)) {
      if (k < 15) w[n][k++] = detail::lower(*p);
      ++p;
    }
    w[n][k] = 0;
    ++n;
  }
  auto is = [&](int i, const char* s) { return i < n && std::strcmp(w[i], s) == 0; };
  std::uint8_t out = 0;
  for (int i = 0; i < n; ++i) {
    if (is(i, "redcard") || (is(i, "red") && is(i + 1, "card")) || (is(i, "second") && is(i + 1, "yellow")))
      return kCardRed;
    if (is(i, "yellowcard") || (is(i, "yellow") && is(i + 1, "card"))) out = kCardYellow;
  }
  return out;
}

// Lineup graphic. depth 0 is the keeper, 1 the furthest forward; lat -1 is the
// team's left, +1 its right.
struct XiSpot {
  std::uint8_t idx = 0;  // squad index
  float depth = 0.f;
  float lat = 0.f;
};

// How far forward a provider position code plays: keeper 0, back line 1,
// wing-back 2, holding 3, midfield 4, attacking midfield and wide forwards 5,
// second strikers ("CF-L" behind an "F") 6, the striker 7. Unknown: midfield.
inline int position_depth(const char* pos) noexcept {
  char c[8]{};
  int n = 0;
  for (; pos[n] && pos[n] != '-' && n < 7; ++n) c[n] = pos[n];
  auto is = [&](const char* k) { return std::strcmp(c, k) == 0; };
  if (is("G") || is("GK")) return 0;
  if (is("CD") || is("CB") || is("LB") || is("RB") || is("D") || is("SW")) return 1;
  if (is("LWB") || is("RWB") || is("WB")) return 2;
  if (is("DM") || is("CDM")) return 3;
  if (is("AM") || is("CAM") || is("LW") || is("RW") || is("LF") || is("RF")) return 5;
  if (is("CF") || is("SS")) return 6;
  if (is("F") || is("ST")) return 7;
  return 4;
}

// Starters into the rows of the formation ("4-2-3-1"), back to front by
// position code, the provider's formation place breaking ties, each row left
// to right from the code ("CD-L", "RB"). The place alone is not row order:
// in a 4-2-3-1 the left winger is 11 and the striker 9. No usable formation:
// 4-3-3 for eleven. Returns the count (up to 11).
inline int layout_xi(const TeamInfo& t, XiSpot out[11]) noexcept {
  std::uint8_t ids[11];
  int n = 0;
  for (int i = 0; i < t.n && i < kSquadMax && n < 11; ++i)
    if (t.squad[i].starter) ids[n++] = static_cast<std::uint8_t>(i);
  if (n == 0) return 0;
  // Stable: players without a place keep the roster order, after the placed.
  std::stable_sort(ids, ids + n, [&](std::uint8_t a, std::uint8_t b) {
    const int da = position_depth(t.squad[a].pos), db = position_depth(t.squad[b].pos);
    if (da != db) return da < db;
    const int pa = t.squad[a].place ? t.squad[a].place : 99, pb = t.squad[b].place ? t.squad[b].place : 99;
    return pa < pb;
  });
  int rows[8] = {1};
  int nr = 1, sum = 1;
  for (const char* c = t.formation; *c && nr < 8; ++c)
    if (*c >= '1' && *c <= '9') {
      rows[nr++] = *c - '0';
      sum += *c - '0';
    }
  if (sum != n) {
    nr = 1;
    if (n == 11) {
      rows[1] = 4;
      rows[2] = 3;
      rows[3] = 3;
      nr = 4;
    } else if (n > 1) {
      rows[1] = n - 1;
      nr = 2;
    }
  }
  // Wide players ("LB", "RF") outside the left and right of a pair ("CD-L").
  auto lat_key = [&](std::uint8_t id) {
    const char* p = t.squad[id].pos;
    const std::size_t len = std::strlen(p);
    if (len >= 2 && p[len - 2] == '-') return p[len - 1] == 'L' ? -1 : p[len - 1] == 'R' ? 1 : 0;
    return p[0] == 'L' ? -2 : p[0] == 'R' ? 2 : 0;
  };
  int k = 0;
  for (int r = 0; r < nr; ++r) {
    std::stable_sort(ids + k, ids + k + rows[r], [&](std::uint8_t a, std::uint8_t b) { return lat_key(a) < lat_key(b); });
    for (int j = 0; j < rows[r]; ++j) {
      out[k].idx = ids[k];
      out[k].depth = nr > 1 ? static_cast<float>(r) / static_cast<float>(nr - 1) : 0.f;
      out[k].lat = (static_cast<float>(j) + 0.5f) / static_cast<float>(rows[r]) * 2.f - 1.f;
      ++k;
    }
  }
  return n;
}

}  // namespace touchfc
