#pragma once

#include "touchfc/espn.hpp"
#include "touchfc/match_info.hpp"
#include "touchfc/provider_check.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace touchfc {

// GOAL API (api.goal-api.com/v1, Bearer key): the same MatchInfo as ESPN.
// Written from the published OpenAPI spec (December 2026), which leaves the
// card and substitution rows, event types and statistic labels open: those
// parsers take every likely spelling, and Services logs the first raw row of
// each kind so a real response can settle them. Ids are strings (cuids); the
// app keeps a 32-bit hash of each (hash_id) and the string beside it. T7 only.
namespace goalapi {

using json = nlohmann::json;

inline constexpr const char* kBase = "https://api.goal-api.com/v1";

inline std::uint32_t hash_id(std::string_view s) noexcept {
  std::uint32_t h = 2166136261u;
  for (const char c : s) {
    h ^= static_cast<unsigned char>(c);
    h *= 16777619u;
  }
  return h ? h : 1u;
}

namespace detail {

inline const json& empty_obj() {
  static const json j = json::object();
  return j;
}
inline const json& empty_arr() {
  static const json j = json::array();
  return j;
}
inline const json& obj(const json& j, const char* key) {
  if (!j.is_object()) return empty_obj();
  const auto it = j.find(key);
  return it != j.end() && it->is_object() ? *it : empty_obj();
}
inline const json& arr(const json& j, const char* key) {
  if (!j.is_object()) return empty_arr();
  const auto it = j.find(key);
  return it != j.end() && it->is_array() ? *it : empty_arr();
}
// A string or number field as text; "" when missing or null.
inline std::string str(const json& j, const char* key) {
  if (!j.is_object()) return {};
  const auto it = j.find(key);
  if (it == j.end()) return {};
  if (it->is_string()) return it->get<std::string>();
  if (it->is_number_integer()) return std::to_string(it->get<long long>());
  if (it->is_number()) return std::to_string(it->get<double>());
  return {};
}
inline std::string first_str(const json& j, std::initializer_list<const char*> keys) {
  for (const char* k : keys) {
    std::string s = str(j, k);
    if (!s.empty()) return s;
  }
  return {};
}
inline int to_int(const json& j, const char* key, int def = 0) {
  const std::string s = str(j, key);
  if (s.empty()) return def;
  char* end = nullptr;
  const long v = std::strtol(s.c_str(), &end, 10);
  return end == s.c_str() ? def : static_cast<int>(v);
}
inline std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
// Letters and digits only, lower case: "La Liga" and "LaLiga" are one name.
inline std::string norm(std::string_view s) {
  std::string out;
  for (const char c : s)
    if (std::isalnum(static_cast<unsigned char>(c))) out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}
inline json parse(const std::string& text) { return json::parse(text, nullptr, false); }
// The envelope's data, or the document itself.
inline const json& data(const json& j) {
  if (j.is_object()) {
    const auto it = j.find("data");
    if (it != j.end()) return *it;
  }
  return j;
}
// A team id from "homeTeamId" or "homeTeam": {"id"}.
inline std::string team_key(const json& f, bool away) {
  std::string k = str(f, away ? "awayTeamId" : "homeTeamId");
  if (k.empty()) k = str(obj(f, away ? "awayTeam" : "homeTeam"), "id");
  return k;
}
inline std::string team_name(const json& f, bool away) {
  std::string n = str(f, away ? "awayTeamName" : "homeTeamName");
  if (n.empty()) n = str(obj(f, away ? "awayTeam" : "homeTeam"), "name");
  return n;
}
inline void put(char* dst, std::size_t n, const std::string& s) { std::snprintf(dst, n, "%s", s.c_str()); }

}  // namespace detail

// "67", "45+2", "90+3'", "Half Time": the minute shown (base plus stoppage), 0 unknown.
inline int minute_of(const std::string& t) {
  int base = 0, extra = 0, *cur = &base;
  bool any = false;
  for (const char c : t) {
    if (c >= '0' && c <= '9') {
      *cur = *cur * 10 + (c - '0');
      any = true;
    } else if (c == '+') {
      cur = &extra;
    } else if (c != '\'' && c != ' ') {
      if (any) break;
    }
  }
  return any ? std::min(250, base + extra) : 0;
}

// Match clock seconds for an event shown at minute m (the middle of it).
inline std::uint16_t sec_of(int minute) {
  return static_cast<std::uint16_t>(minute > 0 ? (minute - 1) * 60 + 30 : 0);
}

// ---- Leagues: our slugs (the ESPN ones the menu lists) to GOAL API league ids. ----

struct LeagueHint {
  const char* slug;
  const char* search[3];  // ?search= terms, tried in turn
  const char* names[4];   // accepted names, compared by norm()
  const char* country;    // preferred country (norm contains), "" any
};

inline constexpr LeagueHint kLeagueHints[] = {
    {"eng.1", {"Premier League"}, {"premierleague", "englishpremierleague"}, "england"},
    {"esp.1", {"Liga", "Primera"}, {"laliga", "primeradivision", "laligaea", "laligaeasports"}, "spain"},
    {"uefa.champions", {"Champions League"}, {"uefachampionsleague", "championsleague"}, ""},
    {"ger.1", {"Bundesliga"}, {"bundesliga", "1bundesliga"}, "germany"},
    {"ita.1", {"Serie A"}, {"seriea"}, "italy"},
    {"fra.1", {"Ligue 1"}, {"ligue1"}, "france"},
    {"usa.1", {"MLS", "Major League"}, {"mls", "majorleaguesoccer"}, "usa"},
    {"uefa.europa", {"Europa League"}, {"uefaeuropaleague", "europaleague"}, ""},
    {"uefa.europa.conf", {"Conference League"}, {"uefaconferenceleague", "conferenceleague", "uefaeuropaconferenceleague"}, ""},
    {"por.1", {"Primeira", "Liga Portugal"}, {"primeiraliga", "ligaportugal", "ligaportugalbetclic"}, "portugal"},
    {"ned.1", {"Eredivisie"}, {"eredivisie"}, "netherlands"},
    {"sco.1", {"Premiership"}, {"premiership", "scottishpremiership"}, "scotland"},
    {"fifa.world", {"World Cup"}, {"worldcup", "fifaworldcup"}, ""},
    {"fifa.friendly", {"Friendl"}, {"friendlies", "internationalfriendlies", "friendlyinternational", "friendlies1"}, ""},
    {"uefa.nations", {"Nations League"}, {"uefanationsleague", "nationsleague"}, ""},
    {"uefa.euro", {"Euro"}, {"euro", "uefaeuro", "europeanchampionship", "uefaeuropeanchampionship"}, ""},
    {"uefa.euroq", {"Euro"}, {"euroqualification", "uefaeuroqualification", "europeanchampionshipqualification", "euroqualifiers"}, ""},
    {"fifa.worldq.uefa", {"World Cup"}, {"wcqualificationeurope", "worldcupqualificationeurope", "worldcupqualificationuefa", "worldcupqualifyinguefa"}, ""},
    {"conmebol.america", {"Copa America", "Copa Am"}, {"copaamerica", "conmebolcopaamerica"}, ""},
    {"fifa.worldq.conmebol", {"World Cup"}, {"wcqualificationsouthamerica", "worldcupqualificationsouthamerica", "worldcupqualificationconmebol"}, ""},
    {"concacaf.gold", {"Gold Cup"}, {"goldcup", "concacafgoldcup"}, ""},
    {"concacaf.nations.league", {"Nations League"}, {"concacafnationsleague"}, ""},
    {"caf.nations", {"Africa", "Nations Cup"}, {"africacupofnations", "africannationscup", "cafafricacupofnations"}, ""},
    {"afc.asian.cup", {"Asian Cup"}, {"asiancup", "afcasiancup"}, ""},
};

inline const LeagueHint* league_hint(std::string_view slug) {
  for (const LeagueHint& h : kLeagueHints)
    if (slug == h.slug) return &h;
  return nullptr;
}

struct LeagueEntry {
  std::string id;
  std::string name;
  std::string country;
  std::string season;
  int popularity = 0;
  bool active = true;
};

inline std::vector<LeagueEntry> parse_leagues(const std::string& text) {
  std::vector<LeagueEntry> out;
  const json j = detail::parse(text);
  if (j.is_discarded()) return out;
  const json& d = detail::data(j);
  if (!d.is_array()) return out;
  for (const json& l : d) {
    LeagueEntry e;
    e.id = detail::str(l, "id");
    e.name = detail::str(l, "name");
    e.country = detail::str(l, "countryName");
    if (e.country.empty()) e.country = detail::str(detail::obj(l, "country"), "name");
    e.season = detail::str(l, "season");
    e.popularity = detail::to_int(l, "popularity");
    const auto it = l.find("isActive");
    e.active = it == l.end() || !it->is_boolean() || it->get<bool>();
    if (!e.id.empty() && !e.name.empty()) out.push_back(std::move(e));
  }
  return out;
}

// The league that fits a hint: an accepted name, the country when one is
// asked, active, then the newest season and the most popular. "" none.
inline std::string pick_league(const std::vector<LeagueEntry>& list, const LeagueHint& h) {
  const LeagueEntry* best = nullptr;
  int best_score = 0;
  for (const LeagueEntry& e : list) {
    const std::string n = detail::norm(e.name);
    bool named = false;
    for (const char* a : h.names)
      if (a && n == a) named = true;
    if (!named) continue;
    const std::string c = detail::norm(e.country);
    int score = 10;
    if (h.country[0]) score += c.find(h.country) != std::string::npos ? 20 : -5;
    if (e.active) score += 5;
    const auto better = [&] {
      if (!best || score != best_score) return !best || score > best_score;
      if (e.season != best->season) return e.season > best->season;
      return e.popularity > best->popularity;
    };
    if (score > 0 && better()) {
      best = &e;
      best_score = score;
    }
  }
  return best ? best->id : std::string();
}

// ---- Teams ----

// GOAL API has no team abbreviation: the usual broadcast codes for clubs and
// nations whose code is not their first three letters, else the first three
// letters of the first word that is not a prefix ("FC", "AFC", "Real"...),
// or the initials of three words or more. The scorebug's own codes replace
// these once it names the teams.
inline std::string team_code(const std::string& name) {
  struct Known {
    const char* name;
    const char* code;
  };
  static constexpr Known kKnown[] = {
      {"manchesterunited", "MUN"}, {"manchestercity", "MCI"}, {"astonvilla", "AVL"},
      {"westhamunited", "WHU"}, {"westham", "WHU"}, {"brightonhovealbion", "BHA"}, {"brighton", "BHA"},
      {"nottinghamforest", "NFO"}, {"wolverhamptonwanderers", "WOL"}, {"wolves", "WOL"},
      {"afcbournemouth", "BOU"}, {"bournemouth", "BOU"}, {"tottenhamhotspur", "TOT"}, {"tottenham", "TOT"},
      {"newcastleunited", "NEW"}, {"newcastle", "NEW"}, {"crystalpalace", "CRY"}, {"leedsunited", "LEE"},
      {"leicestercity", "LEI"}, {"ipswichtown", "IPS"}, {"sheffieldunited", "SHU"}, {"sheffieldwednesday", "SHW"},
      {"westbromwichalbion", "WBA"}, {"westbrom", "WBA"}, {"queensparkrangers", "QPR"}, {"lutontown", "LUT"},
      {"coventrycity", "COV"}, {"norwichcity", "NOR"}, {"stokecity", "STK"}, {"swanseacity", "SWA"},
      {"cardiffcity", "CAR"}, {"hullcity", "HUL"}, {"bristolcity", "BRC"}, {"bristolrovers", "BRR"},
      {"prestonnorthend", "PNE"}, {"blackburnrovers", "BLB"}, {"birminghamcity", "BIR"}, {"plymouthargyle", "PLY"},
      {"derbycounty", "DER"}, {"oxfordunited", "OXF"}, {"portsmouth", "POR"}, {"middlesbrough", "MID"},
      {"realmadrid", "RMA"}, {"atleticomadrid", "ATM"}, {"atlticomadrid", "ATM"}, {"realsociedad", "RSO"},
      {"realbetis", "BET"}, {"athleticclub", "ATH"}, {"athleticbilbao", "ATH"}, {"rayovallecano", "RAY"},
      {"celtavigo", "CEL"}, {"deportivoalaves", "ALA"}, {"alaves", "ALA"}, {"laspalmas", "LPA"},
      {"bayernmunchen", "BAY"}, {"bayernmunich", "BAY"}, {"borussiadortmund", "BVB"}, {"bayerleverkusen", "LEV"},
      {"rbleipzig", "RBL"}, {"borussiamonchengladbach", "BMG"}, {"eintrachtfrankfurt", "SGE"}, {"vfbstuttgart", "VFB"},
      {"intermilan", "INT"}, {"inter", "INT"}, {"acmilan", "MIL"}, {"milan", "MIL"}, {"asroma", "ROM"},
      {"parissaintgermain", "PSG"}, {"psg", "PSG"}, {"olympiquemarseille", "OM"}, {"olympiquelyonnais", "OL"},
      {"newyorkcityfc", "NYC"}, {"newyorkredbulls", "NYRB"}, {"losangelesfc", "LAFC"}, {"lagalaxy", "LA"},
      {"intermiami", "MIA"}, {"intermiamicf", "MIA"}, {"psveindhoven", "PSV"}, {"psv", "PSV"}, {"ajax", "AJA"},
      {"sportingcp", "SCP"}, {"benfica", "BEN"}, {"fcporto", "POR"}, {"celtic", "CEL"}, {"rangers", "RAN"},
      {"unitedstates", "USA"}, {"usa", "USA"}, {"southkorea", "KOR"}, {"korearepublic", "KOR"}, {"netherlands", "NED"},
      {"germany", "GER"}, {"portugal", "POR"}, {"switzerland", "SUI"}, {"croatia", "CRO"}, {"denmark", "DEN"},
      {"england", "ENG"}, {"spain", "ESP"}, {"saudiarabia", "KSA"}, {"costarica", "CRC"}, {"southafrica", "RSA"},
      {"newzealand", "NZL"}, {"ivorycoast", "CIV"}, {"cotedivoire", "CIV"}, {"uruguay", "URU"}, {"paraguay", "PAR"},
      {"chile", "CHI"}, {"japan", "JPN"}, {"iran", "IRN"}, {"algeria", "ALG"}, {"greece", "GRE"}, {"austria", "AUT"},
  };
  std::string n = detail::norm(name);
  for (const char* drop : {"afc", "fc", "cf"}) {
    const std::size_t k = std::strlen(drop);
    if (n.size() > k + 3 && n.compare(n.size() - k, k, drop) == 0) n.resize(n.size() - k);
  }
  for (const Known& k : kKnown)
    if (n == k.name) return k.code;
  // Words, without club prefixes.
  std::vector<std::string> words;
  std::string w;
  for (std::size_t i = 0; i <= name.size(); ++i) {
    const char c = i < name.size() ? name[i] : ' ';
    if (std::isalnum(static_cast<unsigned char>(c))) {
      w += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    } else if (!w.empty()) {
      static constexpr const char* kSkip[] = {"FC", "AFC", "CF", "SC", "AC", "AS", "SV", "VFL", "VFB", "TSG", "RC", "CD", "UD", "SD", "CA", "SS", "US", "OGC", "1"};
      bool skip = false;
      for (const char* s : kSkip) skip = skip || w == s;
      if (!skip) words.push_back(w);
      w.clear();
    }
  }
  if (words.empty()) return detail::norm(name).substr(0, 3);
  if (words.size() >= 3) {
    std::string c;
    for (std::size_t i = 0; i < 3; ++i) c += words[i][0];
    return c;
  }
  return words[0].substr(0, 3);
}

// GET /leagues/{id}/teams.
inline std::vector<espn::TeamEntry> parse_teams(const std::string& text) {
  std::vector<espn::TeamEntry> out;
  const json j = detail::parse(text);
  if (j.is_discarded()) return out;
  const json& d = detail::data(j);
  if (!d.is_array()) return out;
  for (const json& t : d) {
    espn::TeamEntry e;
    e.key = detail::str(t, "id");
    e.name = detail::str(t, "name");
    if (e.key.empty() || e.name.empty()) continue;
    e.id = hash_id(e.key);
    e.code = team_code(e.name);
    out.push_back(std::move(e));
  }
  return out;
}

// ---- Fixtures ----

// 0 unknown or off (postponed, cancelled), 1 not started, 2 in play, 3 final.
inline std::uint8_t fixture_state(const json& f) {
  const std::string s = detail::lower(detail::str(f, "matchStatus"));
  if (s == "scheduled" || s == "not_started" || s == "ns") return 1;
  if (s == "live" || s == "half_time" || s == "in_play" || s == "paused") return 2;
  if (s == "finished" || s == "after_et" || s == "after_pen" || s == "awarded" || s == "ft") return 3;
  return 0;
}

// The fixture between two teams in a fixtures list (GET /fixtures?teamId=...).
// Fills ids (hashes), names, codes and formations; key: the fixture's id.
inline bool find_fixture(const std::string& text, const std::string& home_key, const std::string& away_key,
                         MatchInfo& m, std::string& key) {
  const json j = detail::parse(text);
  if (j.is_discarded()) return false;
  const json& d = detail::data(j);
  if (!d.is_array()) return false;
  for (const json& f : d) {
    const std::string hk = detail::team_key(f, false), ak = detail::team_key(f, true);
    const bool match = (hk == home_key && ak == away_key) || (hk == away_key && ak == home_key);
    if (!match || hk.empty()) continue;
    key = detail::str(f, "id");
    if (key.empty()) continue;
    m.event_id = hash_id(key);
    for (int s = 0; s < 2; ++s) {
      TeamInfo& t = m.team[s];
      const std::string k = detail::team_key(f, s == 1), n = detail::team_name(f, s == 1);
      t.provider_id = hash_id(k);
      detail::put(t.name, sizeof(t.name), n);
      detail::put(t.code, sizeof(t.code), team_code(n));
      const std::string sys = detail::str(f, s == 0 ? "homeTeamSystem" : "awayTeamSystem");
      if (!sys.empty()) detail::put(t.formation, sizeof(t.formation), sys);
    }
    m.teams_ok = 1;
    return true;
  }
  return false;
}

// GET /fixtures/{id}: the provider's state and score (scoring plays come from
// the events), and the formations once known.
inline bool parse_fixture(const std::string& text, MatchInfo& m, ProviderScore& out) {
  const json j = detail::parse(text);
  if (j.is_discarded()) return false;
  const json& f = detail::data(j);
  if (!f.is_object()) return false;
  ProviderScore p;
  p.state = fixture_state(f);
  for (int s = 0; s < 2; ++s) {
    const std::string sc = detail::str(f, s == 0 ? "homeTeamScore" : "awayTeamScore");
    if (!sc.empty() && p.state >= 2) p.score[s] = std::atoi(sc.c_str());
    const std::string sys = detail::str(f, s == 0 ? "homeTeamSystem" : "awayTeamSystem");
    if (!sys.empty()) detail::put(m.team[s].formation, sizeof(m.team[s].formation), sys);
  }
  out = p;
  return true;
}

// Last five results, most recent last, from a team's results list.
inline std::string parse_form(const std::string& text, const std::string& team) {
  const json j = detail::parse(text);
  if (j.is_discarded()) return {};
  const json& d = detail::data(j);
  if (!d.is_array()) return {};
  std::vector<std::pair<std::string, char>> games;
  for (const json& f : d) {
    const std::string hs = detail::str(f, "homeTeamScore"), as = detail::str(f, "awayTeamScore");
    if (hs.empty() || as.empty()) continue;
    const std::string hk = detail::team_key(f, false), ak = detail::team_key(f, true);
    if (hk != team && ak != team) continue;
    const int mine = std::atoi((hk == team ? hs : as).c_str()), theirs = std::atoi((hk == team ? as : hs).c_str());
    std::string when = detail::str(f, "kickoffUtc");
    if (when.empty()) when = detail::str(f, "matchDate") + " " + detail::str(f, "matchTime");
    games.emplace_back(when, mine > theirs ? 'W' : mine < theirs ? 'L' : 'D');
  }
  std::stable_sort(games.begin(), games.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::string out;
  for (std::size_t i = games.size() > 5 ? games.size() - 5 : 0; i < games.size(); ++i) out += games[i].second;
  return out;
}

// ---- Players ----

// PlayerPosition ("Goalkeepers", "Defenders", ...) to a short label. Only the
// keeper's is a code layout_xi ranks, so a lineup is laid out by its
// lineupPosition order, which runs back to front.
inline const char* coarse_pos(const std::string& type) {
  const std::string t = detail::lower(type);
  if (t.rfind("goal", 0) == 0) return "GK";
  if (t.rfind("def", 0) == 0) return "DEF";
  if (t.rfind("mid", 0) == 0) return "MID";
  if (t.rfind("for", 0) == 0 || t.rfind("att", 0) == 0) return "FWD";
  return "";
}

// GET /fixtures/{id}/lineups: starters (with their order) then the bench.
inline bool parse_lineups(const std::string& text, MatchInfo& m) {
  const json j = detail::parse(text);
  if (j.is_discarded()) return false;
  const json& d = detail::data(j);
  if (!d.is_object()) return false;
  const auto has = d.find("hasLineups");
  const bool posted = has == d.end() || !has->is_boolean() || has->get<bool>();
  bool lineup = false;
  for (int s = 0; s < 2; ++s) {
    const json& side = detail::obj(d, s == 0 ? "home" : "away");
    const std::string form = detail::str(d, s == 0 ? "homeFormation" : "awayFormation");
    TeamInfo& t = m.team[s];
    if (!form.empty()) detail::put(t.formation, sizeof(t.formation), form);
    const json& xi = detail::arr(side, "startingLineups");
    if (!posted || xi.empty()) continue;
    int n = 0;
    for (const bool starter : {true, false})
      for (const json& p : detail::arr(side, starter ? "startingLineups" : "substitutes")) {
        if (n >= kSquadMax) break;
        PlayerInfo pi{};
        detail::put(pi.name, sizeof(pi.name), detail::first_str(p, {"lineupPlayer", "name", "player"}));
        if (!pi.name[0]) continue;
        detail::put(pi.pos, sizeof(pi.pos), coarse_pos(detail::first_str(p, {"playerPosition", "type"})));
        pi.jersey = static_cast<std::uint8_t>(std::clamp(detail::to_int(p, "lineupNumber"), 0, 255));
        pi.starter = starter ? 1 : 0;
        if (starter) pi.place = static_cast<std::uint8_t>(std::clamp(detail::to_int(p, "lineupPosition"), 0, 255));
        t.squad[n++] = pi;
        lineup = lineup || starter;
      }
    if (n > 0) t.n = static_cast<std::uint8_t>(n);
  }
  if (lineup) m.lineup_ok = 1;
  return true;
}

// GET /teams/{id}/players: season stats and availability. Fills the squad
// when the lineup is not out; otherwise adds the stats to the lineup players
// by shirt number, then by name.
inline bool parse_players(const std::string& text, TeamInfo& t) {
  const json j = detail::parse(text);
  if (j.is_discarded()) return false;
  const json* d = &detail::data(j);
  if (d->is_object()) d = &detail::arr(*d, "players");
  if (!d->is_array()) return false;
  const bool have_lineup = t.n > 0;
  for (const json& a : *d) {
    PlayerInfo tmp{};
    detail::put(tmp.name, sizeof(tmp.name), detail::str(a, "name"));
    if (!tmp.name[0]) continue;
    detail::put(tmp.pos, sizeof(tmp.pos), coarse_pos(detail::first_str(a, {"type", "position"})));
    tmp.jersey = static_cast<std::uint8_t>(std::clamp(detail::to_int(a, "number"), 0, 255));
    const std::string inj = detail::lower(detail::str(a, "injured"));
    const auto ib = a.find("injured");
    tmp.out = (ib != a.end() && ib->is_boolean() && ib->get<bool>()) || inj == "yes" || inj == "true" || inj == "1" ? 1 : 0;
    tmp.apps = static_cast<std::uint16_t>(std::clamp(detail::to_int(a, "matchPlayed"), 0, 65535));
    tmp.goals = static_cast<std::uint16_t>(std::clamp(detail::to_int(a, "goals"), 0, 65535));
    tmp.assists = static_cast<std::uint16_t>(std::clamp(detail::to_int(a, "assists"), 0, 65535));
    tmp.shots = static_cast<std::uint16_t>(std::clamp(detail::to_int(a, "shotsTotal"), 0, 65535));
    PlayerInfo* dst = nullptr;
    if (have_lineup) {
      for (int i = 0; i < t.n && !dst; ++i)
        if (tmp.jersey && t.squad[i].jersey == tmp.jersey) dst = &t.squad[i];
      for (int i = 0; i < t.n && !dst; ++i)
        if (std::strcmp(t.squad[i].name, tmp.name) == 0) dst = &t.squad[i];
      if (dst) {
        // The lineup's name and place stay: cards, subs and OCR match on them.
        std::memcpy(tmp.name, dst->name, sizeof(tmp.name));
        tmp.starter = dst->starter;
        tmp.subbed = dst->subbed;
        tmp.card = dst->card;
        tmp.place = dst->place;
        if (dst->pos[0]) std::memcpy(tmp.pos, dst->pos, sizeof(tmp.pos));
        if (dst->jersey) tmp.jersey = dst->jersey;
      }
    } else if (t.n < kSquadMax) {
      dst = &t.squad[t.n++];
    }
    if (dst) *dst = tmp;
  }
  return true;
}

// ---- Statistics ----

// GET /fixtures/{id}/statistics: full-time team stats, by label.
inline bool parse_statistics(const std::string& text, MatchInfo& m) {
  const json j = detail::parse(text);
  if (j.is_discarded()) return false;
  const json& d = detail::data(j);
  const json* rows = &detail::empty_arr();
  if (d.is_object()) rows = &detail::arr(detail::obj(d, "match"), "fullTime");
  else if (d.is_array()) rows = &d;
  for (const json& r : *rows) {
    const std::string ty = detail::norm(detail::str(r, "type"));
    for (int s = 0; s < 2; ++s) {
      const std::string v = detail::str(r, s == 0 ? "home" : "away");
      if (v.empty()) continue;
      ProviderStats& ps = m.team[s].post;
      if (ty.find("possession") != std::string::npos) ps.possession_pct = std::strtof(v.c_str(), nullptr);
      else if (ty == "passestotal" || ty == "totalpasses" || ty == "passes") ps.passes = std::atoi(v.c_str());
      else if (ty == "passesaccurate" || ty == "accuratepasses" || ty == "successfulpasses") ps.passes_ok = std::atoi(v.c_str());
      else if (ty == "shotstotal" || ty == "totalshots" || ty == "shots") ps.shots = std::atoi(v.c_str());
    }
  }
  return true;
}

// ---- Events: goals, cards, substitutions ----

struct Events {
  std::vector<GoalInfo> goals;  // match order
  espn::Bookings bookings;
  std::string raw_card, raw_sub;  // the first row of each, for the log
};

namespace detail {

// A row's home or away player: the scorer fields, or a fault or player field.
inline std::string side_player(const json& e, bool away, bool second = false) {
  if (second) return first_str(e, {away ? "awayAssist" : "homeAssist", away ? "away_assist" : "home_assist"});
  return first_str(e, {away ? "awayScorer" : "homeScorer", away ? "awayFault" : "homeFault",
                       away ? "away_scorer" : "home_scorer", away ? "away_fault" : "home_fault",
                       away ? "awayPlayer" : "homePlayer"});
}

inline int squad_index(const TeamInfo& t, const std::string& name) {
  for (int i = 0; i < t.n && i < kSquadMax; ++i)
    if (name == t.squad[i].name) return i;
  return -1;
}

}  // namespace detail

// GET /fixtures/{id}/events. The response groups its rows (grouped.goals,
// .cards, .substitutions); without that, a row's type and info decide. The
// side is the field the player is in (homeScorer or awayScorer); a goal's
// "score" ("1 - 0") decides it when present, as an own goal's scorer may sit
// under either team. A substitution's players come as two fields (scorer:
// on, assist: off) or one "A | B"; the squad decides which went off when it
// can (a starter or a player who came on earlier goes off).
inline Events parse_events(const std::string& text, const MatchInfo& m) {
  Events out;
  const json j = detail::parse(text);
  if (j.is_discarded()) return out;
  const json& d = detail::data(j);
  const json* grouped = &detail::obj(j, "grouped");
  if (grouped->empty() && d.is_object()) grouped = &detail::obj(d, "grouped");
  const json* rows = &detail::empty_arr();
  if (d.is_array()) rows = &d;
  else if (d.is_object()) rows = &detail::arr(d, "events");

  std::vector<const json*> goals, cards, subs;
  if (!grouped->empty()) {
    for (const json& e : detail::arr(*grouped, "goals")) goals.push_back(&e);
    for (const json& e : detail::arr(*grouped, "cards")) cards.push_back(&e);
    for (const json& e : detail::arr(*grouped, "substitutions")) subs.push_back(&e);
  } else {
    for (const json& e : *rows) {
      const std::string ty = detail::lower(detail::str(e, "type") + " " + detail::str(e, "info") + " " +
                                           detail::str(e, "card"));
      if (ty.find("card") != std::string::npos || ty.find("booking") != std::string::npos) cards.push_back(&e);
      else if (ty.find("subst") != std::string::npos) subs.push_back(&e);
      else if (!detail::side_player(e, false).empty() || !detail::side_player(e, true).empty()) goals.push_back(&e);
    }
  }

  // Goals.
  int prev[2] = {0, 0};
  std::vector<std::pair<int, GoalInfo>> gl;
  for (const json* e : goals) {
    GoalInfo g;
    const std::string time = detail::str(*e, "time");
    g.minute = static_cast<std::uint8_t>(minute_of(time));
    g.sec = sec_of(g.minute);
    const std::string hp = detail::side_player(*e, false), ap = detail::side_player(*e, true);
    g.side = hp.empty() && !ap.empty() ? 1 : 0;
    const std::string sc = detail::str(*e, "score");
    // "1 - 0" or "1-0".
    int h = -1, a = -1;
    {
      char* end = nullptr;
      const long hv = std::strtol(sc.c_str(), &end, 10);
      if (end != sc.c_str()) {
        while (*end == ' ' || *end == '-') ++end;
        char* end2 = nullptr;
        const long av = std::strtol(end, &end2, 10);
        if (end2 != end) h = static_cast<int>(hv), a = static_cast<int>(av);
      }
    }
    if (h >= 0 && a >= 0) {
      if (h == prev[0] + 1 && a == prev[1]) g.side = 0;
      else if (a == prev[1] + 1 && h == prev[0]) g.side = 1;
      prev[0] = h;
      prev[1] = a;
    }
    // The kind from the type and info only (a name can hold "own" or "pen").
    const std::string ty = detail::lower(detail::str(*e, "type") + " " + detail::str(*e, "info"));
    const std::string who = detail::lower(hp + " " + ap);
    if (ty.find("own") != std::string::npos || who.find("o.g.") != std::string::npos ||
        who.find("(og)") != std::string::npos)
      g.kind = kGoalOwn;
    else if (ty.find("pen") != std::string::npos) g.kind = kGoalPenalty;
    else if (ty.find("head") != std::string::npos) g.kind = kGoalHeader;
    else if (ty.find("free") != std::string::npos) g.kind = kGoalFreeKick;
    else g.kind = kGoalOpen;
    g.own_goal = g.kind == kGoalOwn ? 1 : 0;
    g.source = 2;
    detail::put(g.name, sizeof(g.name), hp.empty() ? ap : hp);
    gl.emplace_back(g.minute, g);
  }
  std::stable_sort(gl.begin(), gl.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
  for (const auto& g : gl) out.goals.push_back(g.second);

  // Cards.
  for (const json* e : cards) {
    if (out.raw_card.empty()) out.raw_card = e->dump();
    const std::string ty = detail::lower(detail::str(*e, "type") + " " + detail::str(*e, "info") + " " +
                                         detail::str(*e, "card"));
    CardInfo c;
    if (ty.find("red") != std::string::npos || ty.find("second yellow") != std::string::npos) c.color = kCardRed;
    else if (ty.find("yellow") != std::string::npos) c.color = kCardYellow;
    else continue;
    const std::string hp = detail::side_player(*e, false), ap = detail::side_player(*e, true);
    c.side = hp.empty() && !ap.empty() ? 1 : 0;
    detail::put(c.name, sizeof(c.name), c.side ? ap : hp);
    const std::string time = detail::str(*e, "time");
    c.minute = static_cast<std::uint8_t>(minute_of(time));
    c.source = kSrcProvider;
    c.id = hash_id(time + "|" + c.name + "|" + std::to_string(c.color) + "|" + std::to_string(c.side));
    out.bookings.cards.push_back(c);
  }

  // Substitutions.
  for (const json* e : subs) {
    if (out.raw_sub.empty()) out.raw_sub = e->dump();
    SubInfo s;
    const std::string hp = detail::side_player(*e, false), ap = detail::side_player(*e, true);
    std::string sub = detail::str(*e, "substitution");
    s.side = hp.empty() && !ap.empty() ? 1 : 0;
    if (hp.empty() && ap.empty() && sub.empty()) {
      // Only the grouped side lists may say whose it was.
      continue;
    }
    std::string on = s.side ? ap : hp, off = detail::side_player(*e, s.side == 1, true);
    if (!sub.empty() || off.empty()) {
      // One field: "A | B" (or "A -> B"): taken as off, on.
      const std::string one = sub.empty() ? on : sub;
      std::size_t k = one.find('|');
      std::size_t skip = 1;
      if (k == std::string::npos) {
        k = one.find("->");
        skip = 2;
      }
      if (k != std::string::npos) {
        auto trim = [](std::string x) {
          while (!x.empty() && x.front() == ' ') x.erase(x.begin());
          while (!x.empty() && x.back() == ' ') x.pop_back();
          return x;
        };
        off = trim(one.substr(0, k));
        on = trim(one.substr(k + skip));
      }
    }
    // The squad: the one on the pitch already goes off.
    const TeamInfo& t = m.team[s.side];
    const int ion = detail::squad_index(t, on), ioff = detail::squad_index(t, off);
    if (ion >= 0 && ioff >= 0 && t.squad[ion].starter && !t.squad[ioff].starter) std::swap(on, off);
    detail::put(s.on, sizeof(s.on), on);
    detail::put(s.off, sizeof(s.off), off);
    const std::string time = detail::str(*e, "time");
    s.minute = static_cast<std::uint8_t>(minute_of(time));
    s.source = kSrcProvider;
    s.id = hash_id(time + "|" + on + "|" + off);
    out.bookings.subs.push_back(s);
  }
  auto by_min = [](const auto& x, const auto& y) { return x.minute < y.minute; };
  std::stable_sort(out.bookings.cards.begin(), out.bookings.cards.end(), by_min);
  std::stable_sort(out.bookings.subs.begin(), out.bookings.subs.end(), by_min);
  return out;
}

// The events' scoring plays into the provider's score.
inline void add_plays(const Events& ev, ProviderScore& p) {
  p.n = 0;
  for (const GoalInfo& g : ev.goals) {
    if (p.n >= ProviderScore::kPlays) break;
    p.play[p.n++] = g;
  }
}

}  // namespace goalapi
}  // namespace touchfc
