#pragma once

#include "touchfc/match_info.hpp"
#include "touchfc/provider_check.hpp"
#include "touchfc/win_prob.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace touchfc {

// ESPN's unofficial public JSON (site.api.espn.com/apis/site/v2/sports/soccer/
// <league>/...). Undocumented, so every field is optional: a missing field
// leaves the default. T7 only (allocates). Checked against live responses in
// October 2026: scoreboard (fixture, form, colours, score), summary (rosters
// with formation once lineups are out, boxscore team stats), teams/<id>/roster
// (season stats, injuries).
namespace espn {

inline std::string url_teams(const char* league) {
  return std::string("https://site.api.espn.com/apis/site/v2/sports/soccer/") + league + "/teams";
}
inline std::string url_scoreboard(const char* league, const char* yyyymmdd) {
  return std::string("https://site.api.espn.com/apis/site/v2/sports/soccer/") + league +
         "/scoreboard?dates=" + yyyymmdd;
}
inline std::string url_summary(const char* league, std::uint32_t event) {
  return std::string("https://site.api.espn.com/apis/site/v2/sports/soccer/") + league +
         "/summary?event=" + std::to_string(event);
}
inline std::string url_roster(const char* league, std::uint32_t team) {
  return std::string("https://site.api.espn.com/apis/site/v2/sports/soccer/") + league + "/teams/" +
         std::to_string(team) + "/roster";
}

namespace detail {
using json = nlohmann::json;

inline void copy(char* dst, std::size_t n, const json& j, const char* key) {
  const auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return;
  std::snprintf(dst, n, "%s", it->get_ref<const std::string&>().c_str());
}

inline std::uint32_t to_u32(const json& j, const char* key) {
  const auto it = j.find(key);
  if (it == j.end()) return 0;
  if (it->is_string()) return static_cast<std::uint32_t>(std::strtoul(it->get_ref<const std::string&>().c_str(), nullptr, 10));
  if (it->is_number()) return it->get<std::uint32_t>();
  return 0;
}

inline bool hex_color(const json& j, const char* key, std::uint32_t& out) {
  const auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return false;
  const std::string& s = it->get_ref<const std::string&>();
  if (s.size() != 6) return false;
  char* end = nullptr;
  out = static_cast<std::uint32_t>(std::strtoul(s.c_str(), &end, 16));
  return end && *end == 0;
}

inline json parse(const std::string& text) { return json::parse(text, nullptr, false); }
}  // namespace detail

struct TeamEntry {
  std::uint32_t id = 0;
  std::string code;
  std::string name;
  std::string key;  // the provider's own id when it is not a number (GOAL API); id is then its hash
};

// Codes broadcasters use for a team besides the provider's ("FCA" and "AUG"
// for Augsburg). An entry fits when the team's name, letters and digits
// only, lower case, contains its key.
struct CodeAlias {
  const char* key;
  const char* code;
};
inline constexpr CodeAlias kCodeAlias[] = {
    {"augsburg", "FCA"}, {"augsburg", "AUG"},
};

// The k-th code (k >= 0) other than code that kCodeAlias gives the team
// named name; nullptr past the last.
inline const char* team_alt_code(const std::string& name, const char* code, int k) {
  std::string n;
  for (const char c : name)
    if (std::isalnum(static_cast<unsigned char>(c))) n += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (const CodeAlias& a : kCodeAlias)
    if (n.find(a.key) != std::string::npos && std::strcmp(a.code, code) != 0 && k-- == 0) return a.code;
  return nullptr;
}

// The team's code is code, or kCodeAlias gives it code as well.
inline bool team_has_code(const TeamEntry& t, const char* code) {
  if (t.code == code) return true;
  for (int k = 0; const char* c = team_alt_code(t.name, t.code.c_str(), k); ++k)
    if (std::strcmp(c, code) == 0) return true;
  return false;
}

// League team list, for the manual search box and scorebug code mapping.
inline std::vector<TeamEntry> parse_teams(const std::string& text) {
  std::vector<TeamEntry> out;
  const auto j = detail::parse(text);
  if (j.is_discarded()) return out;
  const auto sports = j.find("sports");
  if (sports == j.end() || !sports->is_array() || sports->empty()) return out;
  const auto& leagues = (*sports)[0].value("leagues", detail::json::array());
  if (!leagues.is_array() || leagues.empty()) return out;
  for (const auto& t : leagues[0].value("teams", detail::json::array())) {
    const auto& team = t.value("team", detail::json::object());
    TeamEntry e;
    e.id = detail::to_u32(team, "id");
    e.code = team.value("abbreviation", "");
    e.name = team.value("displayName", "");
    if (e.id) out.push_back(std::move(e));
  }
  return out;
}

// Finds the fixture between two provider team ids in a scoreboard response and
// fills ids, names, codes, colours and form. Home/away follow the provider.
inline bool parse_scoreboard(const std::string& text, std::uint32_t team_a, std::uint32_t team_b,
                             MatchInfo& m) {
  const auto j = detail::parse(text);
  if (j.is_discarded()) return false;
  for (const auto& ev : j.value("events", detail::json::array())) {
    const auto& comps = ev.value("competitions", detail::json::array());
    if (!comps.is_array() || comps.empty()) continue;
    const auto& cs = comps[0].value("competitors", detail::json::array());
    if (!cs.is_array() || cs.size() != 2) continue;
    std::uint32_t ids[2] = {detail::to_u32(cs[0].value("team", detail::json::object()), "id"),
                            detail::to_u32(cs[1].value("team", detail::json::object()), "id")};
    const bool match = (ids[0] == team_a && ids[1] == team_b) || (ids[0] == team_b && ids[1] == team_a);
    if (!match) continue;
    m.event_id = detail::to_u32(ev, "id");
    for (const auto& c : cs) {
      const int side = c.value("homeAway", "") == "away" ? 1 : 0;
      TeamInfo& t = m.team[side];
      const auto& team = c.value("team", detail::json::object());
      t.provider_id = detail::to_u32(team, "id");
      detail::copy(t.name, sizeof(t.name), team, "displayName");
      detail::copy(t.code, sizeof(t.code), team, "abbreviation");
      detail::copy(t.form, sizeof(t.form), c, "form");
      std::uint32_t col = 0;
      if (detail::hex_color(team, "color", col)) {
        t.color = col;
        t.has_color = 1;
      }
      if (detail::hex_color(team, "alternateColor", col)) t.alt_color = col;
    }
    m.teams_ok = 1;
    return true;
  }
  return false;
}

// Summary odds[0] (checked December 2026): homeTeamOdds / awayTeamOdds /
// drawOdds .moneyLine, American. Taken once, so an in-play price never
// replaces the pre-match one the live model starts from.
inline void parse_odds(const detail::json& j, MatchInfo& m) {
  if (m.odds_ok) return;
  const auto& odds = j.value("odds", detail::json::array());
  if (!odds.is_array() || odds.empty() || !odds[0].is_object()) return;
  const auto& o = odds[0];
  auto ml = [&](const char* key) {
    const auto& side = o.value(key, detail::json::object());
    const auto it = side.find("moneyLine");
    return it != side.end() && it->is_number() ? moneyline_prob(it->get<float>()) : 0.f;
  };
  const float p[3] = {ml("homeTeamOdds"), ml("drawOdds"), ml("awayTeamOdds")};
  const float s = p[0] + p[1] + p[2];
  if (p[0] <= 0.f || p[1] <= 0.f || p[2] <= 0.f || s < 0.9f) return;
  for (int k = 0; k < 3; ++k) m.odds_p[k] = p[k] / s;
  detail::copy(m.odds_by, sizeof(m.odds_by), o.value("provider", detail::json::object()), "name");
  m.odds_ok = 1;
}

// Summary standings.groups[].standings.entries[]: team, id, stats by name.
// The group holding one of this match's teams, else the first.
inline void parse_table(const detail::json& j, MatchInfo& m) {
  const auto& st = j.value("standings", detail::json::object());
  const auto& groups = st.value("groups", detail::json::array());
  if (!groups.is_array() || groups.empty()) return;
  auto has_team = [&](const detail::json& g) {
    for (const auto& e : g.value("standings", detail::json::object()).value("entries", detail::json::array())) {
      const std::uint32_t id = detail::to_u32(e, "id");
      if (id && (id == m.team[0].provider_id || id == m.team[1].provider_id)) return true;
    }
    return false;
  };
  const detail::json* pick = &groups[0];
  for (const auto& g : groups)
    if (has_team(g)) {
      pick = &g;
      break;
    }
  if (!pick->is_object()) return;
  const auto& es = pick->value("standings", detail::json::object()).value("entries", detail::json::array());
  int n = 0;
  for (const auto& e : es) {
    if (n >= kTableMax) break;
    TableRow r;
    detail::copy(r.name, sizeof(r.name), e, "team");
    r.id = detail::to_u32(e, "id");
    for (const auto& s : e.value("stats", detail::json::array())) {
      const auto it = s.find("value");
      if (it == s.end() || !it->is_number()) continue;
      const int v = static_cast<int>(std::lround(it->get<double>()));
      const std::string name = s.value("name", "");
      auto u8 = [](int x) { return static_cast<std::uint8_t>(std::clamp(x, 0, 255)); };
      if (name == "rank") r.rank = u8(v);
      else if (name == "gamesPlayed") r.played = u8(v);
      else if (name == "wins") r.w = u8(v);
      else if (name == "ties") r.d = u8(v);
      else if (name == "losses") r.l = u8(v);
      else if (name == "pointDifferential") r.gd = static_cast<std::int16_t>(v);
      else if (name == "points") r.pts = static_cast<std::int16_t>(v);
    }
    if (!r.name[0]) continue;
    if (!r.rank) r.rank = static_cast<std::uint8_t>(n + 1);
    m.table[n++] = r;
  }
  if (n < 2) return;
  m.table_n = static_cast<std::uint8_t>(n);
  std::string title = st.value("header", "");
  if (title.empty()) title = pick->value("header", "");
  const auto cut = title.rfind(" Standings");
  if (cut != std::string::npos) title.resize(cut);
  std::snprintf(m.table_name, sizeof(m.table_name), "%s", title.c_str());
}

// Lineups (rosters with starters, once posted) and post-match team stats.
inline bool parse_summary(const std::string& text, MatchInfo& m) {
  const auto j = detail::parse(text);
  if (j.is_discarded()) return false;
  bool lineup = false;
  for (const auto& r : j.value("rosters", detail::json::array())) {
    const int side = r.value("homeAway", "") == "away" ? 1 : 0;
    TeamInfo& t = m.team[side];
    detail::copy(t.formation, sizeof(t.formation), r, "formation");
    int n = 0;
    for (const auto& p : r.value("roster", detail::json::array())) {
      if (n >= kSquadMax) break;
      PlayerInfo& pi = t.squad[n++];
      pi = {};
      detail::copy(pi.name, sizeof(pi.name), p.value("athlete", detail::json::object()), "displayName");
      detail::copy(pi.pos, sizeof(pi.pos), p.value("position", detail::json::object()), "abbreviation");
      pi.jersey = static_cast<std::uint8_t>(detail::to_u32(p, "jersey"));
      pi.starter = p.value("starter", false) ? 1 : 0;
      pi.place = static_cast<std::uint8_t>(detail::to_u32(p, "formationPlace"));
      lineup = lineup || pi.starter;
    }
    if (n > 0) t.n = static_cast<std::uint8_t>(n);
  }
  if (lineup) m.lineup_ok = 1;
  const auto& box = j.value("boxscore", detail::json::object());
  int k = 0;
  for (const auto& bt : box.value("teams", detail::json::array())) {
    if (k > 1) break;
    const std::uint32_t id = detail::to_u32(bt.value("team", detail::json::object()), "id");
    const int side = id && id == m.team[1].provider_id ? 1 : id && id == m.team[0].provider_id ? 0 : k;
    ++k;
    ProviderStats& ps = m.team[side].post;
    for (const auto& s : bt.value("statistics", detail::json::array())) {
      const std::string name = s.value("name", "");
      const std::string v = s.value("displayValue", "");
      if (v.empty()) continue;
      if (name == "possessionPct") ps.possession_pct = std::strtof(v.c_str(), nullptr);
      else if (name == "totalPasses") ps.passes = std::atoi(v.c_str());
      else if (name == "accuratePasses") ps.passes_ok = std::atoi(v.c_str());
      else if (name == "totalShots") ps.shots = std::atoi(v.c_str());
    }
  }
  parse_odds(j, m);
  parse_table(j, m);
  return true;
}

// The kind of a scoring play: the own-goal and penalty flags, then the play
// type's text ("Penalty - Scored", "Goal - Header", "Goal - Free-kick").
inline std::uint8_t goal_kind(const detail::json& d) {
  if (d.value("ownGoal", false)) return kGoalOwn;
  if (d.value("penaltyKick", false)) return kGoalPenalty;
  const auto& ty = d.value("type", detail::json::object());
  std::string t = ty.is_object() ? ty.value("text", "") : "";
  for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (t.find("own goal") != std::string::npos) return kGoalOwn;
  if (t.find("penalty") != std::string::npos) return kGoalPenalty;
  if (t.find("header") != std::string::npos) return kGoalHeader;
  if (t.find("free") != std::string::npos) return kGoalFreeKick;
  return kGoalOpen;
}

// Scoring plays of a summary (header.competitions[0].details), in match
// order. side follows m's provider ids; an own goal is listed under the team
// the provider credits, so callers match by order, not by side.
inline std::vector<GoalInfo> parse_goals(const std::string& text, const MatchInfo& m) {
  std::vector<GoalInfo> out;
  const auto j = detail::parse(text);
  if (j.is_discarded()) return out;
  const auto& comps = j.value("header", detail::json::object()).value("competitions", detail::json::array());
  if (!comps.is_array() || comps.empty()) return out;
  std::vector<std::pair<double, GoalInfo>> plays;
  for (const auto& d : comps[0].value("details", detail::json::array())) {
    if (!d.is_object() || !d.value("scoringPlay", false)) continue;
    GoalInfo g;
    const auto& clock = d.value("clock", detail::json::object());
    const double secs = clock.is_object() ? clock.value("value", 0.0) : 0.0;
    g.minute = static_cast<std::uint8_t>(std::min(250.0, secs / 60.0 + 1.0));
    g.own_goal = d.value("ownGoal", false) ? 1 : 0;
    g.sec = static_cast<std::uint16_t>(std::clamp(secs, 0.0, 65535.0));
    g.kind = goal_kind(d);
    g.source = 2;
    const std::uint32_t id = detail::to_u32(d.value("team", detail::json::object()), "id");
    g.side = id && id == m.team[1].provider_id ? 1 : 0;
    const auto& ps = d.value("participants", detail::json::array());
    if (ps.is_array() && !ps.empty() && ps[0].is_object())
      detail::copy(g.name, sizeof(g.name), ps[0].value("athlete", detail::json::object()), "displayName");
    plays.emplace_back(secs, g);
  }
  std::stable_sort(plays.begin(), plays.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (const auto& p : plays) out.push_back(p.second);
  return out;
}

// Cards and substitutions from a summary's keyEvents, in match order. Checked
// against a live response (November 2026): type.type "yellow-card",
// "red-card" (anything with "red" is a red, so a second yellow is one),
// "substitution" with participants [on, off]; clock.value in seconds.
struct Bookings {
  std::vector<CardInfo> cards;
  std::vector<SubInfo> subs;
};

inline Bookings parse_bookings(const std::string& text, const MatchInfo& m) {
  Bookings out;
  const auto j = detail::parse(text);
  if (j.is_discarded()) return out;
  std::vector<std::pair<double, CardInfo>> cards;
  std::vector<std::pair<double, SubInfo>> subs;
  for (const auto& e : j.value("keyEvents", detail::json::array())) {
    if (!e.is_object()) continue;
    const auto& ty = e.value("type", detail::json::object());
    const std::string kind = ty.is_object() ? ty.value("type", "") : "";
    const bool card = kind.find("card") != std::string::npos, sub = kind == "substitution";
    if (!card && !sub) continue;
    const auto& clock = e.value("clock", detail::json::object());
    const double secs = clock.is_object() ? clock.value("value", 0.0) : 0.0;
    const auto minute = static_cast<std::uint8_t>(std::min(250.0, secs / 60.0 + 1.0));
    const std::uint32_t team = detail::to_u32(e.value("team", detail::json::object()), "id");
    const std::uint8_t side = team && team == m.team[1].provider_id ? 1 : 0;
    const std::uint32_t id = detail::to_u32(e, "id");
    const auto& ps = e.value("participants", detail::json::array());
    auto name = [&](std::size_t k, char* dst, std::size_t n) {
      if (ps.is_array() && ps.size() > k && ps[k].is_object())
        detail::copy(dst, n, ps[k].value("athlete", detail::json::object()), "displayName");
    };
    if (card) {
      CardInfo c;
      c.id = id;
      c.side = side;
      c.color = kind.find("red") != std::string::npos ? kCardRed : kCardYellow;
      c.minute = minute;
      c.source = kSrcProvider;
      name(0, c.name, sizeof(c.name));
      cards.emplace_back(secs, c);
    } else {
      SubInfo s;
      s.id = id;
      s.side = side;
      s.minute = minute;
      s.source = kSrcProvider;
      name(0, s.on, sizeof(s.on));
      name(1, s.off, sizeof(s.off));
      subs.emplace_back(secs, s);
    }
  }
  auto by_time = [](const auto& a, const auto& b) { return a.first < b.first; };
  std::stable_sort(cards.begin(), cards.end(), by_time);
  std::stable_sort(subs.begin(), subs.end(), by_time);
  for (const auto& c : cards) out.cards.push_back(c.second);
  for (const auto& s : subs) out.subs.push_back(s.second);
  return out;
}

// The provider's score from a summary (header.competitions[0]): its state,
// the score and the scoring plays. Sides follow m's provider ids.
inline bool parse_provider(const std::string& text, const MatchInfo& m, ProviderScore& out) {
  const auto j = detail::parse(text);
  if (j.is_discarded()) return false;
  const auto& comps = j.value("header", detail::json::object()).value("competitions", detail::json::array());
  if (!comps.is_array() || comps.empty() || !comps[0].is_object()) return false;
  ProviderScore p;
  const auto& st = comps[0].value("status", detail::json::object()).value("type", detail::json::object());
  const std::string state = st.is_object() ? st.value("state", "") : "";
  p.state = state == "pre" ? 1 : state == "in" ? 2 : state == "post" ? 3 : 0;
  for (const auto& c : comps[0].value("competitors", detail::json::array())) {
    if (!c.is_object()) continue;
    const std::uint32_t id = detail::to_u32(c.value("team", detail::json::object()), "id");
    const int side = id && id == m.team[1].provider_id ? 1
                     : id && id == m.team[0].provider_id ? 0
                     : c.value("homeAway", "") == "away" ? 1 : 0;
    const auto& sc = c.value("score", detail::json());
    if (sc.is_string() && !sc.get<std::string>().empty()) p.score[side] = std::atoi(sc.get<std::string>().c_str());
    else if (sc.is_number_integer()) p.score[side] = sc.get<int>();
  }
  for (const GoalInfo& g : parse_goals(text, m)) {
    if (p.n >= ProviderScore::kPlays) break;
    p.play[p.n++] = g;
  }
  out = p;
  return true;
}

// Season stats and availability from a team roster. Fills the squad when the
// lineup is not out yet; otherwise adds stats to the lineup players by name.
inline bool parse_roster(const std::string& text, TeamInfo& t) {
  const auto j = detail::parse(text);
  if (j.is_discarded()) return false;
  const bool have_lineup = t.n > 0;
  for (const auto& a : j.value("athletes", detail::json::array())) {
    PlayerInfo tmp{};
    detail::copy(tmp.name, sizeof(tmp.name), a, "displayName");
    detail::copy(tmp.pos, sizeof(tmp.pos), a.value("position", detail::json::object()), "abbreviation");
    tmp.jersey = static_cast<std::uint8_t>(detail::to_u32(a, "jersey"));
    const auto& inj = a.value("injuries", detail::json::array());
    const auto& st = a.value("status", detail::json::object());
    tmp.out = (inj.is_array() && !inj.empty()) || (st.is_object() && st.value("type", "active") != "active") ? 1 : 0;
    const auto& splits = a.value("statistics", detail::json::object()).value("splits", detail::json::object());
    for (const auto& cat : splits.value("categories", detail::json::array())) {
      for (const auto& s : cat.value("stats", detail::json::array())) {
        const std::string ab = s.value("abbreviation", "");
        const auto v = static_cast<std::uint16_t>(s.value("value", 0.0));
        if (ab == "APP") tmp.apps = v;
        else if (ab == "G") tmp.goals = v;
        else if (ab == "A") tmp.assists = v;
        else if (ab == "SHOT") tmp.shots = v;
      }
    }
    PlayerInfo* dst = nullptr;
    if (have_lineup) {
      for (int i = 0; i < t.n; ++i)
        if (std::strcmp(t.squad[i].name, tmp.name) == 0) dst = &t.squad[i];
      if (dst) {
        tmp.starter = dst->starter;
        tmp.subbed = dst->subbed;
        tmp.card = dst->card;
        tmp.place = dst->place;
        if (!tmp.pos[0]) std::memcpy(tmp.pos, dst->pos, sizeof(tmp.pos));
      }
    } else if (t.n < kSquadMax) {
      dst = &t.squad[t.n++];
    }
    if (dst) *dst = tmp;
  }
  return true;
}

}  // namespace espn
}  // namespace touchfc
