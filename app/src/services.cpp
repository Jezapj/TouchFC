#include "services.hpp"

#include "http_win.hpp"
#include "jpeg_win.hpp"
#include "log.hpp"
#include "ocr_win.hpp"
#include "pipeline.hpp"
#include "text_det.hpp"
#include "text_rec.hpp"

#include "touchfc/goal_api.hpp"
#include "touchfc/leagues.hpp"
#include "touchfc/scorebug.hpp"

#include <winrt/base.h>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>

namespace touchfc {

namespace {

std::string today() {
  const std::time_t t = std::time(nullptr);
  std::tm tm{};
  localtime_s(&tm, &t);
  char buf[16];
  std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
  return buf;
}

std::string shift_day(const std::string& yyyymmdd, int days) {
  std::tm tm{};
  tm.tm_year = std::stoi(yyyymmdd.substr(0, 4)) - 1900;
  tm.tm_mon = std::stoi(yyyymmdd.substr(4, 2)) - 1;
  tm.tm_mday = std::stoi(yyyymmdd.substr(6, 2)) + days;
  tm.tm_hour = 12;
  std::mktime(&tm);
  char buf[16];
  std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
  return buf;
}

// YYYYMMDD to YYYY-MM-DD.
std::string iso_day(const std::string& d) {
  return d.size() == 8 ? d.substr(0, 4) + "-" + d.substr(4, 2) + "-" + d.substr(6, 2) : d;
}

std::string url_enc(const std::string& s) {
  std::string out;
  char buf[4];
  for (const char c : s) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.') {
      out += c;
    } else {
      std::snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned char>(c));
      out += buf;
    }
  }
  return out;
}

std::int64_t now_s() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

Services::Services(Pipeline& pipe, DataProvider provider, std::string api_key)
    : pipe_(pipe), provider_(provider), api_key_(std::move(api_key)), date_(today()) {}

Services::~Services() { stop(); }

void Services::start() { thread_ = std::thread([this] { run(); }); }

void Services::stop() {
  if (!thread_.joinable()) return;  // also runs from the destructor
  stop_.store(true);
  pipe_.ocr_requests().wake();
  if (thread_.joinable()) thread_.join();
}

void Services::post(const ServiceCmd& cmd) {
  std::lock_guard<std::mutex> lock(mu_);
  queue_.push_back(cmd);
}

std::vector<espn::TeamEntry> Services::teams() {
  std::lock_guard<std::mutex> lock(mu_);
  return teams_;
}

std::string Services::league() {
  std::lock_guard<std::mutex> lock(mu_);
  return league_;
}

void Services::status(const std::string& s) {
  std::snprintf(m_.status, sizeof(m_.status), "%s", s.c_str());
  log_line("match: " + s);
  dirty_ = true;
}

void Services::publish() {
  ++m_.version;
  pipe_.match_t3().write_slot() = m_;
  pipe_.match_t3().publish();
  pipe_.match_ui().write_slot() = m_;
  pipe_.match_ui().publish();
  dirty_ = false;
}

void Services::load_teams() {
  if (provider_ == DataProvider::None) {
    status("highlights: no data provider, teams and score from the scorebug");
    return;
  }
  std::string body, err;
  std::string league;
  {
    std::lock_guard<std::mutex> lock(mu_);
    league = league_;
  }
  std::vector<espn::TeamEntry> list;
  if (provider_ == DataProvider::GoalApi) {
    list = fetch_teams(league);
  } else if (cached_get(espn::url_teams(league.c_str()), "espn/" + league + "_teams", 7 * 86400, body, err)) {
    try {
      list = espn::parse_teams(body);
    } catch (...) {
    }
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    teams_ = list;
  }
  if (provider_ == DataProvider::GoalApi && api_key_.empty())
    status("GOAL API: no API key (set it on the start screen)");
  else
    status(list.empty() ? "no team list for " + league + (err.empty() ? "" : ": " + err)
                        : std::to_string(list.size()) + " teams in " + league +
                              (provider_ == DataProvider::GoalApi ? " (GOAL API)" : ""));
}

// Fixture, colours and form from the scoreboard (the date, then a day either
// side for time zones), then lineups and season stats.
void Services::identify(std::uint32_t home, std::uint32_t away, MatchSource src) {
  const std::string league = this->league();
  MatchInfo m{};
  std::snprintf(m.league, sizeof(m.league), "%s", league.c_str());
  std::snprintf(m.date, sizeof(m.date), "%s", date_.c_str());
  m.source = src;
  std::memcpy(m.roi, m_.roi, sizeof(m.roi));
  gfix_.clear();
  g_stats_done_ = false;
  g_raw_card_ = g_raw_sub_ = false;
  g_events_s_ = 0;
  const bool found = fetch_fixture(league, home, away, m, true);
  if (!found) {
    // No fixture that day: names and codes from the team list, no lineup.
    for (const auto& t : teams()) {
      for (int s = 0; s < 2; ++s) {
        if (t.id != (s == 0 ? home : away)) continue;
        m.team[s].provider_id = t.id;
        std::snprintf(m.team[s].name, sizeof(m.team[s].name), "%s", t.name.c_str());
        std::snprintf(m.team[s].code, sizeof(m.team[s].code), "%s", t.code.c_str());
      }
    }
    m.teams_ok = m.team[0].provider_id && m.team[1].provider_id ? 1 : 0;
  }
  m_ = m;
  prov_ = {};
  for (GlyphBank& g : glyphs_) g.clear();
  status(found ? std::string("fixture ") + m_.team[0].code + " v " + m_.team[1].code
               : "no fixture on " + date_ + "; teams set, no lineup");
  if (found) fetch_summary(false);
  fetch_rosters();
  dirty_ = true;
}

// Season stats and availability per team (merged into the lineup once out).
void Services::fetch_rosters() {
  if (provider_ == DataProvider::None) return;
  const std::string league = this->league();
  for (int s = 0; s < 2; ++s) {
    if (!m_.team[s].provider_id) continue;
    std::string body, err;
    if (provider_ == DataProvider::GoalApi) {
      const std::string& k = goal_key(m_.team[s].provider_id);
      if (k.empty() || !goal_get("/teams/" + k + "/players?limit=100", "players_" + k + "_" + date_, 12 * 3600, body, err))
        continue;
      try {
        goalapi::parse_players(body, m_.team[s]);
      } catch (...) {
      }
      continue;
    }
    const std::string key = "espn/" + league + "_roster_" + std::to_string(m_.team[s].provider_id) + "_" + date_;
    if (!cached_get(espn::url_roster(league.c_str(), m_.team[s].provider_id), key, 12 * 3600, body, err)) continue;
    try {
      espn::parse_roster(body, m_.team[s]);
    } catch (...) {
    }
  }
  apply_bookings();
}

// ---- Provider-neutral fetches ----

const std::string& Services::goal_key(std::uint32_t id) const {
  static const std::string none;
  const auto it = gkeys_.find(id);
  return it == gkeys_.end() ? none : it->second;
}

std::vector<espn::TeamEntry> Services::fetch_teams(const std::string& league) {
  std::vector<espn::TeamEntry> list;
  if (provider_ == DataProvider::None) return list;
  std::string body, err;
  if (provider_ == DataProvider::GoalApi) {
    const std::string id = goal_league(league);
    if (id.empty() || !goal_get("/leagues/" + id + "/teams?limit=100", "teams_" + id, 7 * 86400, body, err)) return list;
    try {
      list = goalapi::parse_teams(body);
    } catch (...) {
    }
    for (const auto& t : list) gkeys_[t.id] = t.key;
    return list;
  }
  if (!cached_get(espn::url_teams(league.c_str()), "espn/" + league + "_teams", 7 * 86400, body, err)) return list;
  try {
    list = espn::parse_teams(body);
  } catch (...) {
  }
  return list;
}

// The fixture between two teams on the date or a day either side: ids,
// names, codes (and for ESPN colours and form). keep: it becomes m_'s fixture
// (GOAL API: its id string, and form from each team's results).
bool Services::fetch_fixture(const std::string& league, std::uint32_t home, std::uint32_t away, MatchInfo& m,
                             bool keep) {
  if (provider_ == DataProvider::None) return false;
  if (provider_ == DataProvider::GoalApi) {
    const std::string hk = goal_key(home), ak = goal_key(away);
    if (hk.empty() || ak.empty()) return false;
    std::string body, err, fix;
    const std::string from = iso_day(shift_day(date_, -1)), to = iso_day(shift_day(date_, 1));
    if (!goal_get("/fixtures?teamId=" + hk + "&from=" + from + "&to=" + to + "&limit=50", "fx_" + hk + "_" + date_, 600,
                  body, err))
      return false;
    bool found = false;
    try {
      found = goalapi::find_fixture(body, hk, ak, m, fix);
    } catch (...) {
    }
    if (!found) {
      // The documented filter may differ: the team's own fixtures list.
      if (!goal_get("/teams/" + hk + "/fixtures?from=" + from + "&to=" + to + "&limit=50", "tfx_" + hk + "_" + date_, 600,
                    body, err))
        return false;
      try {
        found = goalapi::find_fixture(body, hk, ak, m, fix);
      } catch (...) {
      }
    }
    if (!found) return false;
    if (keep) {
      gfix_ = fix;
      for (TeamInfo& t : m.team) {
        const std::string& k = goal_key(t.provider_id);
        if (k.empty() || !goal_get("/teams/" + k + "/results?limit=10", "res_" + k + "_" + date_, 12 * 3600, body, err))
          continue;
        try {
          const std::string form = goalapi::parse_form(body, k);
          std::snprintf(t.form, sizeof(t.form), "%s", form.c_str());
        } catch (...) {
        }
      }
    }
    return true;
  }
  for (const int d : {0, -1, 1}) {
    const std::string day = shift_day(date_, d);
    std::string body, err;
    if (!cached_get(espn::url_scoreboard(league.c_str(), day.c_str()), "espn/" + league + "_sb_" + day, 600, body,
                    err))
      continue;
    try {
      if (espn::parse_scoreboard(body, home, away, m)) return true;
    } catch (...) {
    }
  }
  return false;
}

// The provider's scoring plays now, in match order (fresh).
std::vector<GoalInfo> Services::fetch_plays() {
  std::vector<GoalInfo> plays;
  if (provider_ == DataProvider::None) return plays;
  std::string body, err;
  if (provider_ == DataProvider::GoalApi) {
    if (gfix_.empty() || !goal_get("/fixtures/" + gfix_ + "/events", "ev_" + gfix_, 0, body, err)) return plays;
    try {
      plays = goalapi::parse_events(body, m_).goals;
    } catch (...) {
    }
    return plays;
  }
  const std::string key = std::string("espn/") + m_.league + "_sum_" + std::to_string(m_.event_id);
  if (!cached_get(espn::url_summary(m_.league, m_.event_id), key, 0, body, err)) return plays;
  try {
    plays = espn::parse_goals(body, m_);
  } catch (...) {
  }
  return plays;
}

// data/team_codes.json: {league: {code: provider team id}}. GOAL API ids are
// strings (hashed here).
std::uint32_t Services::override_id(const std::string& league, const char* code) {
  const auto lg = overrides_.find(league);
  if (lg == overrides_.end() || !lg->is_object()) return 0;
  const auto it = lg->find(code);
  if (it == lg->end() || !it->is_string()) return 0;
  const std::string v = it->get<std::string>();
  if (provider_ == DataProvider::GoalApi) {
    const std::uint32_t id = goalapi::hash_id(v);
    gkeys_[id] = v;
    return id;
  }
  return static_cast<std::uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
}

// ---- GOAL API ----

bool Services::goal_get(const std::string& path, const std::string& key, int max_age_s, std::string& body,
                        std::string& err) {
  if (api_key_.empty()) {
    err = "no GOAL API key";
    return false;
  }
  const bool ok = cached_get(goalapi::kBase + path, "goalapi/" + key, max_age_s, body, err, api_key_);
  if (!ok) log_line("GOAL API " + path + ": " + err);
  goal_rate_log();
  return ok;
}

void Services::goal_rate_log() {
  const int left = http_rate_remaining();
  if (left < 0) return;
  if (g_rate_logged_ < 0 || left > g_rate_logged_ || g_rate_logged_ - left >= 50 || (left < 50 && left != g_rate_logged_)) {
    g_rate_logged_ = left;
    const int lim = http_rate_limit();
    log_line("GOAL API: " + std::to_string(left) + " requests left" + (lim > 0 ? " of " + std::to_string(lim) : ""));
  }
}

// Our league slug to a GOAL API league id: searched by name (cached a month),
// the accepted name and country deciding.
std::string Services::goal_league(const std::string& slug) {
  const auto it = gleague_.find(slug);
  if (it != gleague_.end()) return it->second;
  const goalapi::LeagueHint* h = goalapi::league_hint(slug);
  std::string id;
  if (h) {
    for (const char* term : h->search) {
      if (!term) break;
      std::string body, err;
      if (!goal_get("/leagues?search=" + url_enc(term) + "&limit=100", "leagues_" + goalapi::detail::norm(term),
                    30 * 86400, body, err))
        continue;
      std::vector<goalapi::LeagueEntry> list;
      try {
        list = goalapi::parse_leagues(body);
      } catch (...) {
      }
      id = goalapi::pick_league(list, *h);
      if (!id.empty()) break;
      std::string seen;
      for (std::size_t k = 0; k < list.size() && k < 6; ++k) seen += (k ? ", " : "") + list[k].name + " (" + list[k].country + ")";
      log_line("GOAL API: no league fits " + slug + " in a search for \"" + term + "\"" + (seen.empty() ? "" : ": " + seen));
    }
  }
  if (!id.empty()) log_line("GOAL API: " + slug + " is league " + id);
  gleague_[slug] = id;
  return id;
}

// The fixture, lineups, events and (when final) team stats. Each call is one
// request against the plan's allowance, so: lineups until out, the fixture
// each poll, events when the score or state moved or a minute passed.
void Services::goal_summary(bool fresh) {
  if (gfix_.empty()) return;
  last_poll_s_ = now_s();
  std::string body, err;
  const bool had = m_.lineup_ok;
  if (!m_.lineup_ok && goal_get("/fixtures/" + gfix_ + "/lineups", "lu_" + gfix_, fresh ? 0 : 120, body, err)) {
    try {
      goalapi::parse_lineups(body, m_);
    } catch (...) {
      status("lineups: unexpected JSON");
    }
    if (m_.lineup_ok && !had) {
      status("lineups loaded");
      fetch_rosters();  // season stats onto the lineup players (cached)
    }
  }
  ProviderScore p;
  const int fix_age = fresh ? 0 : prov_.state == 3 ? -1 : 120;
  if (!goal_get("/fixtures/" + gfix_, "fix_" + gfix_, fix_age, body, err)) {
    status("fixture: " + err);
    return;
  }
  try {
    if (!goalapi::parse_fixture(body, m_, p)) return;
  } catch (...) {
    status("fixture: unexpected JSON");
    return;
  }
  if (p.state >= 2) {
    const bool moved = p.state != prov_.state || p.score[0] != prov_.score[0] || p.score[1] != prov_.score[1];
    // Events every 90 s on a free-size plan, every 30 s on a big one. Polls
    // land on the score ticks (60 s / 20 s), so a slot is due half a tick
    // early and the next one is booked from the slot: 60, 120, 60... = 90.
    const bool big = http_rate_limit() >= 5000;
    const std::int64_t ev_every = big ? 30 : 90, slack = big ? 12 : 35;  // slack: a bit over half a tick
    const std::int64_t since = now_s() - g_events_s_;
    const bool need = moved || since >= ev_every - slack;
    if (goal_get("/fixtures/" + gfix_ + "/events", "ev_" + gfix_, need ? 0 : -1, body, err)) {
      if (need) g_events_s_ = moved || since >= 2 * ev_every ? now_s() : g_events_s_ + ev_every;
      try {
        const goalapi::Events ev = goalapi::parse_events(body, m_);
        goalapi::add_plays(ev, p);
        if (!ev.raw_card.empty() && !g_raw_card_) {
          g_raw_card_ = true;
          log_line("GOAL API first card row: " + ev.raw_card.substr(0, 400));
        }
        if (!ev.raw_sub.empty() && !g_raw_sub_) {
          g_raw_sub_ = true;
          log_line("GOAL API first substitution row: " + ev.raw_sub.substr(0, 400));
        }
        merge_bookings(ev.bookings);
      } catch (...) {
      }
    }
  }
  if (p.state == 3 && !g_stats_done_ &&
      goal_get("/fixtures/" + gfix_ + "/statistics", "st_" + gfix_, -1, body, err)) {
    g_stats_done_ = true;
    try {
      goalapi::parse_statistics(body, m_);
    } catch (...) {
    }
  }
  if (p.state != prov_.state || p.score[0] != prov_.score[0] || p.score[1] != prov_.score[1])
    log_line("provider: " + std::string(p.state == 2 ? "in play " : p.state == 3 ? "final " : "not started ") +
             std::to_string(p.score[0]) + "-" + std::to_string(p.score[1]) + ", " + std::to_string(p.n) +
             " scoring plays (GOAL API)");
  prov_ = p;
  m_.prov_state = p.state;
  apply_bookings();
}

// Lineups are posted 20 to 40 minutes before kick-off: polled until they
// appear, then cached for good.
void Services::fetch_summary(bool fresh) {
  if (!m_.event_id || provider_ == DataProvider::None) return;
  if (provider_ == DataProvider::GoalApi) {
    goal_summary(fresh);
    return;
  }
  std::string body, err;
  const std::string key = std::string("espn/") + m_.league + "_sum_" + std::to_string(m_.event_id);
  // Kept for good once the lineups are out and the match is not in play.
  const int max_age = fresh ? 0 : m_.lineup_ok && prov_.state != 1 && prov_.state != 2 ? -1 : 120;
  last_poll_s_ = now_s();
  if (!cached_get(espn::url_summary(m_.league, m_.event_id), key, max_age, body, err)) {
    status("summary: " + err);
    return;
  }
  const bool had = m_.lineup_ok;
  try {
    espn::parse_summary(body, m_);
  } catch (...) {
    status("summary: unexpected JSON");
    return;
  }
  if (m_.lineup_ok && !had) status("lineups loaded");
  ProviderScore p;
  try {
    if (espn::parse_provider(body, m_, p)) {
      if (p.state != prov_.state || p.score[0] != prov_.score[0] || p.score[1] != prov_.score[1])
        log_line("provider: " + std::string(p.state == 2 ? "in play " : p.state == 3 ? "final " : "not started ") +
                 std::to_string(p.score[0]) + "-" + std::to_string(p.score[1]) + ", " + std::to_string(p.n) +
                 " scoring plays");
      prov_ = p;
      m_.prov_state = p.state;
    }
  } catch (...) {
  }
  try {
    merge_bookings(espn::parse_bookings(body, m_));
  } catch (...) {
  }
  apply_bookings();  // the squad was read again: its flags come from the lists
}

std::uint8_t Services::minute_now() const {
  return m_.clock_ms >= 0 ? static_cast<std::uint8_t>(std::min(250, m_.clock_ms / 60000 + 1)) : 0;
}

// The provider's cards and subs replace its earlier list. A manual entry the
// provider now has too (same side and colour, or the same players) gives way
// to it; the rest stay. Match order by minute.
void Services::merge_bookings(const espn::Bookings& b) {
  CardInfo cards[kCardsMax];
  SubInfo subs[kSubsMax];
  int nc = 0, ns = 0;
  bool used[kCardsMax + kSubsMax]{};
  auto same = [](const char* a, const char* b) { return !a[0] || !b[0] || std::strcmp(a, b) == 0; };
  for (std::uint32_t i = 0; i < m_.card_n; ++i) {
    const CardInfo& c = m_.cards[i];
    if (c.source != kSrcManual && c.source != kSrcScorebug) continue;
    bool dup = false;
    for (std::size_t k = 0; k < b.cards.size() && k < kCardsMax && !dup; ++k)
      if (!used[k] && b.cards[k].side == c.side && b.cards[k].color == c.color && same(b.cards[k].name, c.name))
        dup = used[k] = true;
    if (!dup && nc < kCardsMax) cards[nc++] = c;
  }
  for (const CardInfo& c : b.cards)
    if (nc < kCardsMax) cards[nc++] = c;
  for (std::uint32_t i = 0; i < m_.sub_n; ++i) {
    const SubInfo& s = m_.subs[i];
    if (s.source != kSrcManual) continue;
    bool dup = false;
    for (std::size_t k = 0; k < b.subs.size() && k < kSubsMax && !dup; ++k)
      if (!used[kCardsMax + k] && b.subs[k].side == s.side && same(b.subs[k].on, s.on) && same(b.subs[k].off, s.off))
        dup = used[kCardsMax + k] = true;
    if (!dup && ns < kSubsMax) subs[ns++] = s;
  }
  for (const SubInfo& s : b.subs)
    if (ns < kSubsMax) subs[ns++] = s;
  auto by_min = [](const auto& x, const auto& y) { return (x.minute ? x.minute : 255) < (y.minute ? y.minute : 255); };
  std::stable_sort(cards, cards + nc, by_min);
  std::stable_sort(subs, subs + ns, by_min);
  const bool changed = static_cast<int>(m_.card_n) != nc || static_cast<int>(m_.sub_n) != ns ||
                       std::memcmp(cards, m_.cards, sizeof(CardInfo) * nc) != 0 ||
                       std::memcmp(subs, m_.subs, sizeof(SubInfo) * ns) != 0;
  if (!changed) return;
  if (nc > static_cast<int>(m_.card_n) || ns > static_cast<int>(m_.sub_n))
    log_line("provider: " + std::to_string(nc) + " cards, " + std::to_string(ns) + " substitutions");
  std::copy(cards, cards + nc, m_.cards);
  std::copy(subs, subs + ns, m_.subs);
  m_.card_n = static_cast<std::uint32_t>(nc);
  m_.sub_n = static_cast<std::uint32_t>(ns);
  apply_bookings();
}

// A card caption the scorebug OCR read ("RED CARD  B. Saka"): the card goes to
// the squad player it names, and only then. The caption stays up over several
// reads, so a player's caption counts once in 2 minutes; a card the player
// already has from about now (the provider's or the menu's) is the same one.
// A yellow caption for a player booked earlier is his second: a red.
void Services::caption_card(const char* text) {
  std::uint8_t color = card_caption(text);
  if (!color || !m_.teams_ok) return;
  const std::int64_t now = now_s();
  int side = 0, idx = 0;
  if (!find_player(text, m_, side, idx)) {
    if (now - caption_log_s_ > 30) log_line(std::string("card caption with no squad name: ") + text);
    caption_log_s_ = now;
    return;
  }
  if (caption_s_[side][idx] && now - caption_s_[side][idx] < 120) return;
  caption_s_[side][idx] = now;
  const PlayerInfo& p = m_.team[side].squad[idx];
  const int min = minute_now();
  bool booked = false;
  for (std::uint32_t i = 0; i < m_.card_n; ++i) {
    const CardInfo& c = m_.cards[i];
    if (c.side != side || std::strcmp(c.name, p.name) != 0) continue;
    if (c.color == kCardRed) return;  // already sent off
    const bool same_time = !c.minute || !min || std::abs(static_cast<int>(c.minute) - min) <= 3;
    if (c.color == color && same_time) return;  // this card, listed already
    booked = booked || c.color == kCardYellow;
  }
  if (color == kCardYellow && booked) color = kCardRed;
  if (m_.card_n >= static_cast<std::uint32_t>(kCardsMax)) return;
  CardInfo& k = m_.cards[m_.card_n++];
  k = {};
  std::memcpy(k.name, p.name, sizeof(k.name));
  k.id = manual_id_--;
  k.side = static_cast<std::uint8_t>(side);
  k.color = color;
  k.minute = static_cast<std::uint8_t>(min);
  k.source = kSrcScorebug;
  apply_bookings();
  log_line(std::string("card from the scorebug caption: ") + (color == kCardRed ? "red " : "yellow ") + p.name);
}

// Squad flags from the lists: the worst card each player has, who went off
// and who came on.
void Services::apply_bookings() {
  for (TeamInfo& t : m_.team)
    for (int i = 0; i < t.n && i < kSquadMax; ++i) {
      t.squad[i].card = kCardNone;
      t.squad[i].subbed = 0;
    }
  auto find = [&](int side, const char* name) -> PlayerInfo* {
    TeamInfo& t = m_.team[side & 1];
    if (!name[0]) return nullptr;
    for (int i = 0; i < t.n && i < kSquadMax; ++i)
      if (std::strcmp(t.squad[i].name, name) == 0) return &t.squad[i];
    return nullptr;
  };
  for (std::uint32_t i = 0; i < m_.card_n; ++i)
    if (PlayerInfo* p = find(m_.cards[i].side, m_.cards[i].name)) p->card = std::max(p->card, m_.cards[i].color);
  for (std::uint32_t i = 0; i < m_.sub_n; ++i) {
    if (PlayerInfo* p = find(m_.subs[i].side, m_.subs[i].off)) p->subbed = 1;
    if (PlayerInfo* p = find(m_.subs[i].side, m_.subs[i].on)) p->subbed = 2;
  }
  dirty_ = true;
}

// M18: the score went up. The banner shows at once; the name follows.
void Services::add_goal(int side) {
  if (m_.goal_n >= static_cast<std::uint32_t>(kGoalsMax)) return;
  const std::uint32_t i = m_.goal_n++;
  GoalInfo& g = m_.goals[i];
  g = {};
  g.side = static_cast<std::uint8_t>(side);
  g.minute = m_.clock_ms >= 0 ? static_cast<std::uint8_t>(std::min(250, m_.clock_ms / 60000 + 1)) : 0;
  goal_s_[i] = now_s();
  goal_tries_[i] = 0;
  ++m_.goal_seq;
  dirty_ = true;
  log_line(std::string("goal: ") + m_.team[side].code);
  // The shot that went in is the scoring team's newest clip.
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = log_.rbegin(); it != log_.rend(); ++it) {
    if (goal_s_[i] - it->wall_s > 45) break;
    if (it->e.kind == 1 && it->e.team == side + 1) {
      it->e.goal = 1;
      break;
    }
  }
}

// The score went back down: the read that added the goal was wrong.
void Services::drop_goal(int side) {
  for (int i = static_cast<int>(m_.goal_n) - 1; i >= 0; --i) {
    if (m_.goals[i].side != side) continue;
    for (int k = i; k + 1 < static_cast<int>(m_.goal_n); ++k) {
      m_.goals[k] = m_.goals[k + 1];
      goal_s_[k] = goal_s_[k + 1];
      goal_tries_[k] = goal_tries_[k + 1];
    }
    --m_.goal_n;
    ++m_.goal_seq;
    dirty_ = true;
    return;
  }
}

// Name each new goal: a squad name of the scoring team that OCR saw from 25 s
// before the score changed; failing that for 30 s, the provider's scoring
// plays, asked at most five times, 30 s apart (the provider lags the match).
void Services::resolve_goals() {
  const std::int64_t now = now_s();
  for (std::uint32_t i = 0; i < m_.goal_n; ++i) {
    GoalInfo& g = m_.goals[i];
    const std::int64_t age = now - goal_s_[i];
    if (g.name[0] || age > 240) continue;
    if (seen_side_ == g.side && seen_s_ >= goal_s_[i] - 25) {
      const PlayerInfo& p = m_.team[g.side].squad[seen_idx_];
      std::snprintf(g.name, sizeof(g.name), "%s", p.name);
      g.jersey = p.jersey;
      g.source = 1;
      seen_side_ = -1;
      ++m_.goal_seq;
      dirty_ = true;
      log_line(std::string("scorer from the caption: ") + g.name);
      continue;
    }
    // A finished match: the provider has every goal already.
    if ((age < 30 && prov_.state != 3) || !m_.event_id || goal_tries_[i] >= 5 || now - goal_try_s_ < 30) continue;
    ++goal_tries_[i];
    goal_try_s_ = now;
    const std::vector<GoalInfo> plays = fetch_plays();
    // Our list starts when the app did; the provider's at kick-off.
    const int total = std::max<int>(0, m_.team[0].score) + std::max<int>(0, m_.team[1].score);
    const int k = total - static_cast<int>(m_.goal_n) + static_cast<int>(i);
    if (k < 0 || k >= static_cast<int>(plays.size())) continue;
    const GoalInfo& src = plays[static_cast<std::size_t>(k)];
    if (!src.name[0] || (!src.own_goal && src.side != g.side)) continue;
    std::memcpy(g.name, src.name, sizeof(g.name));
    g.own_goal = src.own_goal;
    if (!g.minute) g.minute = src.minute;
    g.source = 2;
    for (const TeamInfo& t : m_.team)
      for (int q = 0; q < t.n; ++q)
        if (std::strcmp(t.squad[q].name, g.name) == 0) g.jersey = t.squad[q].jersey;
    ++m_.goal_seq;
    dirty_ = true;
    log_line(std::string("scorer from the provider: ") + g.name);
  }
}

// The clock on show from the model at the latest frame's video time; a
// publish only when the shown second changes.
void Services::tick_clock() {
  if (!clock_.locked() || !pipe_.config().load().bug_clock_model) return;
  const int c = clock_.at(pipe_.video_ns());
  if (c >= 0 && (m_.clock_ms < 0 || c / 1000 != m_.clock_ms / 1000)) {
    m_.clock_ms = c;
    dirty_ = true;
  }
}

// The provider has a goal the scorebug has not shown. With the match clock
// and the plays known, it is taken once the clock is past the goal's time
// by the wait (the scorebug and the shot detector get that long to find it;
// a stream behind live is behind on the clock too). Without them (live
// only), once the provider has been ahead that long. Each goal comes with
// the provider's scorer, minute and kind (the xG of the shot T3 adds), and
// how late it is (how far back T3 looks for the shot).
void Services::provider_sync() {
  const Config cfg = pipe_.config().load();
  if (!cfg.bug_provider || !m_.teams_ok || m_.source == MatchSource::Manual || prov_.state < 2) {
    prov_ahead_s_ = -1;
    return;
  }
  const int wait_s = cfg.bug_provider_wait_s;
  int want[2] = {-1, -1};
  bool ahead = false, timed = false;
  for (int s = 0; s < 2; ++s) {
    int due = provider_due(prov_, s, m_.clock_ms, wait_s * 1000);
    if (due < 0 && prov_.state == 2) {
      due = prov_.score[s];
      timed = true;
    }
    want[s] = due;
    ahead = ahead || (due >= 0 && due > m_.team[s].score);
  }
  if (!ahead) {
    prov_ahead_s_ = -1;
    return;
  }
  if (timed) {
    const std::int64_t now = now_s();
    if (prov_ahead_s_ < 0) {
      prov_ahead_s_ = now;
      pipe_.ocr_again();
      return;
    }
    if (now - prov_ahead_s_ < wait_s) return;
  }
  prov_ahead_s_ = -1;
  for (int s = 0; s < 2; ++s) {
    if (want[s] < 0 || want[s] <= m_.team[s].score) continue;
    // From an unknown score: no banners, the score only.
    if (m_.team[s].score >= 0)
      for (int k = m_.team[s].score; k < want[s]; ++k) {
        const std::uint32_t before = m_.goal_n;
        add_goal(s);
        if (m_.goal_n == before) continue;
        GoalInfo& g = m_.goals[m_.goal_n - 1];
        g.lag_s = static_cast<std::uint16_t>(wait_s);
        if (const GoalInfo* pl = provider_play(prov_, s, k)) {
          std::memcpy(g.name, pl->name, sizeof(g.name));
          g.minute = pl->minute;
          g.sec = pl->sec;
          g.kind = pl->kind;
          g.own_goal = pl->own_goal;
          g.source = g.name[0] ? 2 : 0;
          if (m_.clock_ms >= 0) {
            const int late = m_.clock_ms / 1000 - pl->sec;
            g.lag_s = static_cast<std::uint16_t>(std::clamp(late, 0, 600));
          }
          for (const TeamInfo& t : m_.team)
            for (int q = 0; q < t.n; ++q)
              if (g.name[0] && std::strcmp(t.squad[q].name, g.name) == 0) g.jersey = t.squad[q].jersey;
          log_line(std::string("goal from the provider: ") + m_.team[s].code + " " + std::to_string(g.minute) +
                   "' " + g.name + (g.kind == kGoalPenalty ? " (penalty)" : g.kind == kGoalOwn ? " (own goal)" : ""));
        }
      }
    m_.team[s].score = static_cast<std::int16_t>(want[s]);
  }
  status(std::string("score from the provider: ") + m_.team[0].code + " " + std::to_string(m_.team[0].score) + "-" +
         std::to_string(m_.team[1].score) + " " + m_.team[1].code + " (not seen on the scorebug)");
  ++m_.score_ref_seq;  // the pixels on show are the new score's
  dirty_ = true;
}

// False when the text holds no score pattern.
bool Services::on_read(const char* text, const std::vector<BugWord>& words, const OcrCrop& crop) {
  const std::int64_t t_ns = crop.t_ns;
  const int ox = crop.x0, oy = crop.y0;
  if (pipe_.config().load().bug_card_text) caption_card(text);
  {
    int side = 0, idx = 0;
    if (find_player(text, m_, side, idx)) {
      seen_side_ = side;
      seen_idx_ = idx;
      seen_s_ = now_s();
    }
  }
  const char* hh = m_.teams_ok ? m_.team[0].code : nullptr;  // reassigned below if a code alias reads
  const char* ha = m_.teams_ok ? m_.team[1].code : nullptr;
  // Word boxes first (each score tied to the code beside it); the flat text
  // read as a fallback, which with the teams known must name both.
  // The score on show steers past a crest or logo read as a digit.
  const int ch = m_.teams_ok ? m_.team[0].score : -1, ca = m_.teams_ok ? m_.team[1].score : -1;
  ScorebugRead r;
  auto parse_flat = [&](const char* s, ScorebugRead& dst) {
    if (!parse_scorebug(s, dst, hh, ha, ch, ca)) return false;
    if (m_.teams_ok) {
      const bool same = std::strcmp(dst.home, hh) == 0 && std::strcmp(dst.away, ha) == 0;
      const bool swapped = std::strcmp(dst.home, ha) == 0 && std::strcmp(dst.away, hh) == 0;
      if (!same && !swapped) return false;
      if (swapped) {
        std::swap(dst.home, dst.away);
        std::swap(dst.home_score, dst.away_score);
      }
    }
    return true;
  };
  auto parse_any = [&] {
    return parse_scorebug_words(words.data(), static_cast<int>(words.size()), r, hh, ha, ch, ca) || parse_flat(text, r);
  };
  // Sides a read found: 0 none (or no read), 2 both scores.
  auto sides = [](bool ok, const ScorebugRead& x) {
    return ok ? (x.home_score >= 0 ? 1 : 0) + (x.away_score >= 0 ? 1 : 0) : 0;
  };
  bool read = parse_any();
  // The bug may show another code for a team ("FCA" for Augsburg, picked as
  // "AUG", or back again). Every read that does not find both teams tries
  // the other codes the team has; the one finding more sides is kept, and
  // its codes become the teams' when it finds both.
  if (m_.teams_ok && sides(read, r) < 2) {
    const char* base[2] = {m_.team[0].code, m_.team[1].code};
    const char* alt[2][3] = {{base[0]}, {base[1]}};
    int na[2] = {1, 1};
    for (int s = 0; s < 2; ++s)
      while (na[s] < 3)
        if (const char* c = espn::team_alt_code(m_.team[s].name, base[s], na[s] - 1)) alt[s][na[s]++] = c;
        else break;
    ScorebugRead best = r;
    bool best_ok = read;
    int best_a = 0, best_b = 0;
    for (int a = 0; a < na[0]; ++a)
      for (int b = 0; b < na[1]; ++b) {
        if ((a == 0 && b == 0) || sides(best_ok, best) == 2) continue;
        hh = alt[0][a];
        ha = alt[1][b];
        const bool ok = parse_any();
        if (sides(ok, r) > sides(best_ok, best)) {
          best = r;
          best_ok = ok;
          best_a = a;
          best_b = b;
        }
      }
    r = best;
    read = best_ok;
    hh = alt[0][best_a];
    ha = alt[1][best_b];
    if ((best_a || best_b) && sides(read, r) == 2) {
      log_line(std::string("scorebug shows ") + hh + " v " + ha + " for " + base[0] + " v " + base[1]);
      char keep[2][sizeof(m_.team[0].code)];
      std::snprintf(keep[0], sizeof(keep[0]), "%s", hh);
      std::snprintf(keep[1], sizeof(keep[1]), "%s", ha);
      for (int s = 0; s < 2; ++s) std::snprintf(m_.team[s].code, sizeof(m_.team[s].code), "%s", keep[s]);
      hh = m_.team[0].code;
      ha = m_.team[1].code;
      dirty_ = true;
    }
  }
  if (!read) {
    return false;
  } else if (r.home_score < 0 || r.away_score < 0) {
    ScorebugRead alt;
    if (parse_flat(text, alt)) {
      if (r.home_score < 0) r.home_score = alt.home_score;
      if (r.away_score < 0) r.away_score = alt.away_score;
      if (r.clock_ms < 0) r.clock_ms = alt.clock_ms;
    }
  }
  const Config cfg = pipe_.config().load();
  if (cfg.bug_clock_model) {
    // The clock model takes the read; tick_clock shows it.
    clock_.read(r.clock_ms, t_ns);
    if (clock_.pending(t_ns)) pipe_.ocr_again();
    tick_clock();
  } else if (r.clock_ms >= 0 && r.clock_ms != m_.clock_ms) {
    m_.clock_ms = r.clock_ms;
    dirty_ = true;
  }
  // r is in team order now. A side not read keeps its score.
  const int hs = 0, as = 1;
  const bool both = r.home_score >= 0 && r.away_score >= 0;
  if (r.home_score < 0) r.home_score = m_.team[hs].score;
  if (r.away_score < 0) r.away_score = m_.team[as].score;
  // Where the scores sit, in frame pixels, for the pixel watch on T3. A box
  // that moved (a new layout) gives it a new reference.
  bool new_ref = false;
  if (m_.teams_ok)
    for (int s = 0; s < 2; ++s) {
      if (r.box[s][2] <= 0.f) continue;
      const std::int16_t b[4] = {static_cast<std::int16_t>(std::lround(r.box[s][0]) + ox),
                                 static_cast<std::int16_t>(std::lround(r.box[s][1]) + oy),
                                 static_cast<std::int16_t>(std::lround(r.box[s][2])),
                                 static_cast<std::int16_t>(std::lround(r.box[s][3]))};
      const std::int16_t* o = m_.score_box[s];
      bool moved = o[2] <= 0;
      for (int k = 0; k < 4; ++k) moved = moved || std::abs(b[k] - o[k]) > 3;
      // A new layout (moved by half a digit, or another size): new glyphs.
      if (o[2] > 0 && (std::abs((b[0] + b[2] / 2) - (o[0] + o[2] / 2)) > o[3] / 2 ||
                       std::abs((b[1] + b[3] / 2) - (o[1] + o[3] / 2)) > o[3] / 2 || std::abs(b[3] - o[3]) * 4 > o[3]))
        glyphs_[s].clear();
      if (moved) {
        std::memcpy(m_.score_box[s], b, sizeof(b));
        new_ref = true;
      }
    }
  // Pixel evidence for the vote: a side whose score was read changed must
  // show changed pixels, unless it is not watched.
  const int cur[2] = {m_.team[hs].score, m_.team[as].score};
  const int said[2] = {r.home_score, r.away_score};  // what the OCR read
  // Glyphs: the score pixels against how this broadcast's scores looked when
  // confirmed. A known glyph corrects the OCR (not back to the score on show
  // while the pixels say changed); an unknown one with the OCR still reading
  // the score on show asks for a read.
  float pat[2][GlyphBank::kN];
  bool has_pat[2] = {false, false};
  int rd[2] = {said[0], said[1]};
  if (cfg.bug_glyphs && m_.teams_ok)
    for (int s = 0; s < 2; ++s) {
      const std::int16_t* sb = m_.score_box[s];
      if (sb[2] <= 0) continue;
      const float b[4] = {static_cast<float>(sb[0] - ox), static_cast<float>(sb[1] - oy), static_cast<float>(sb[2]),
                          static_cast<float>(sb[3])};
      has_pat[s] = GlyphBank::patch(crop.px.get(), crop.w, crop.h, crop.w * 4, b, pat[s]);
      if (!has_pat[s]) continue;
      const GlyphView g = glyph_view(glyphs_[s], pat[s], cur[s], cfg.bug_glyph_match);
      if (g.value >= 0 && g.value != rd[s] && !(g.value == cur[s] && pipe_.score_px(s) == 2)) {
        log_line(std::string("glyph: ") + m_.team[s].code + " read " + std::to_string(rd[s]) + ", pixels say " +
                 std::to_string(g.value));
        rd[s] = g.value;
      }
      if (g.novel && rd[s] == cur[s]) pipe_.ocr_again();
    }
  r.home_score = rd[0];
  r.away_score = rd[1];
  bool seen = true;
  for (int s = 0; s < 2; ++s)
    if (rd[s] != cur[s] && pipe_.score_px(s) == 1) seen = false;
  // A changed score is read again at once and counts when the reads agree.
  // The provider: a change it agrees with counts at once, one it rules out
  // needs more reads.
  const int prior = cfg.bug_provider ? provider_prior(prov_, cur[0], cur[1], rd[0], rd[1], m_.clock_ms) : 0;
  bool changed = score_vote_.add(cur[0], cur[1], rd[0], rd[1], cfg.bug_jump_reads, seen, prior);
  // With a provider for the fixture, a score change only counts once the
  // provider backs it: held until then (the provider is polled every 10 s
  // meanwhile, and the changed pixels keep asking for reads).
  if (changed && cfg.bug_provider && m_.teams_ok && (prov_.state == 2 || prov_.state == 3)) {
    bool backed = true;
    for (int s = 0; s < 2; ++s)
      if (provider_backs(prov_, s, cur[s], rd[s], m_.clock_ms) < 0) backed = false;
    if (!backed) {
      changed = false;
      if (!score_held_)
        log_line("score held: the scorebug shows " + std::to_string(rd[0]) + "-" + std::to_string(rd[1]) +
                 ", the provider has " + std::to_string(prov_.score[0]) + "-" + std::to_string(prov_.score[1]));
      status("score held until the provider agrees: " + std::string(m_.team[0].code) + " " + std::to_string(rd[0]) +
             "-" + std::to_string(rd[1]) + " " + m_.team[1].code);
      score_held_ = true;
    }
  }
  if (changed) {
    if (score_held_) log_line("score: the provider agrees now");
    score_held_ = false;
  } else if (rd[0] == cur[0] && rd[1] == cur[1]) {
    score_held_ = false;  // the scorebug is back to the score on show
  }
  if (score_vote_.pending()) pipe_.ocr_again();
  if (changed && prior) log_line(prior > 0 ? "score: the provider agrees" : "score: changed against the provider");
  // The score on show read again while its pixels say changed: after three
  // such reads it was not a score change (a restyle or animation), so a new
  // reference. Not at once: the OCR may be missing a real update.
  if (rd[0] == cur[0] && rd[1] == cur[1] && (pipe_.score_px(0) == 2 || pipe_.score_px(1) == 2)) {
    if (++px_agree_n_ >= 3) new_ref = true;
  } else {
    px_agree_n_ = 0;
  }
  if (changed) new_ref = true;
  if (new_ref) {
    px_agree_n_ = 0;
    ++m_.score_ref_seq;
    dirty_ = true;
  }
  if (changed) {
    const int was[2] = {m_.team[hs].score, m_.team[as].score}, is[2] = {r.home_score, r.away_score};
    const int sides[2] = {hs, as};
    for (int k = 0; k < 2; ++k) {
      if (was[k] >= 0 && is[k] == was[k] + 1) add_goal(sides[k]);
      else if (was[k] >= 0 && is[k] >= 0 && is[k] < was[k]) drop_goal(sides[k]);
    }
    m_.team[hs].score = static_cast<std::int16_t>(r.home_score);
    m_.team[as].score = static_cast<std::int16_t>(r.away_score);
    dirty_ = true;
  }
  // Learn the glyph of a confirmed score: the OCR read it, nothing is waiting
  // on a re-read and the pixels are as when it was confirmed.
  if (cfg.bug_glyphs && !changed && !score_vote_.pending())
    for (int s = 0; s < 2; ++s)
      if (has_pat[s] && m_.team[s].score >= 0 && said[s] == m_.team[s].score && rd[s] == said[s] &&
          pipe_.score_px(s) != 2)
        glyphs_[s].learn(m_.team[s].score, pat[s]);
  if (!both) return true;
  if (!vote_.add(r) || m_.source == MatchSource::Manual || m_.source == MatchSource::Scorebug) return true;
  if (provider_ == DataProvider::None) {
    // Highlights: the scorebug's codes are the teams; no ids, lineup or colours.
    const char* codes[2] = {vote_.home(), vote_.away()};
    for (int s = 0; s < 2; ++s) {
      std::snprintf(m_.team[s].code, sizeof(m_.team[s].code), "%s", codes[s]);
      std::snprintf(m_.team[s].name, sizeof(m_.team[s].name), "%s", codes[s]);
    }
    m_.teams_ok = 1;
    m_.source = MatchSource::Scorebug;
    status(std::string("highlights: ") + codes[0] + " v " + codes[1] + " from the scorebug");
    return true;
  }
  // Codes to provider ids in the league set; failing that, the other
  // leagues (a cup tie shows on a league scorebug as often as not).
  const char* codes[2] = {vote_.home(), vote_.away()};
  std::uint32_t ids[2] = {0, 0};
  const std::string league = this->league();
  if (!resolve_codes(league, teams(), codes, ids, true)) {
    // A side the league set knows keeps that team (provider ids are the same
    // in every league): a domestic side in a cup tie.
    const std::uint32_t known[2] = {ids[0], ids[1]};
    status(std::string("scorebug ") + codes[0] + " v " + codes[1] + ": not in " + league + ", searching other leagues");
    publish();
    std::string found;
    std::vector<espn::TeamEntry> found_list;
    std::uint32_t found_ids[2] = {0, 0};
    for (int i = 0; i < kLeagueN; ++i) {
      const std::string lg = kLeagues[i];
      if (lg == league) continue;
      const std::vector<espn::TeamEntry> list = fetch_teams(lg);
      if (list.empty()) continue;
      // Each side's candidates, best first; the first pair with a fixture on
      // the date wins, else the first pair of the first league that has one.
      std::uint32_t cand[2][4];
      int nc[2];
      for (int s = 0; s < 2; ++s) nc[s] = code_candidates(lg, list, codes[s], known[s], cand[s]);
      bool fixture = false;
      for (int a = 0; a < nc[0] && !fixture; ++a)
        for (int b = 0; b < nc[1] && !fixture; ++b) {
          if (cand[0][a] == cand[1][b]) continue;
          fixture = has_fixture(lg, cand[0][a], cand[1][b]);
          if (found.empty() || fixture) {
            if (found != lg) found_list = list;
            found = lg;
            found_ids[0] = cand[0][a];
            found_ids[1] = cand[1][b];
          }
        }
      if (fixture) break;
    }
    if (found.empty()) {
      status(std::string("scorebug ") + codes[0] + " v " + codes[1] +
             ": not in any league (add to data/team_codes.json or pick teams)");
      m_.source = MatchSource::Scorebug;  // do not retry every read; manual still wins
      return true;
    }
    log_line("scorebug " + std::string(codes[0]) + " v " + codes[1] + " found in " + found);
    {
      std::lock_guard<std::mutex> lock(mu_);
      league_ = found;
      teams_ = std::move(found_list);
    }
    ids[0] = found_ids[0];
    ids[1] = found_ids[1];
  }
  identify(ids[0], ids[1], MatchSource::Scorebug);
  // GOAL API has no team codes: the scorebug's are the ones it shows.
  if (provider_ == DataProvider::GoalApi)
    for (TeamInfo& t : m_.team)
      for (int k = 0; k < 2; ++k)
        if (t.provider_id == ids[k]) std::snprintf(t.code, sizeof(t.code), "%s", codes[k]);
  return true;
}

// Scorebug codes to provider ids in one league: data/team_codes.json
// overrides, then abbreviations, then the one team whose name fits best.
bool Services::resolve_codes(const std::string& league, const std::vector<espn::TeamEntry>& list,
                             const char* const codes[2], std::uint32_t ids[2], bool log) {
  for (int s = 0; s < 2; ++s) {
    ids[s] = override_id(league, codes[s]);
    if (!ids[s])
      for (const auto& t : list)
        if (espn::team_has_code(t, codes[s])) ids[s] = t.id;
    if (!ids[s]) {
      int best = 0, ties = 0;
      for (const auto& t : list) {
        const int v = code_name_score(codes[s], t.name.c_str());
        if (v > best) best = v, ties = 0, ids[s] = t.id;
        else if (v == best) ++ties;
      }
      if (best < 2 || ties > 0) ids[s] = 0;
      else if (log) log_line(std::string("scorebug code ") + codes[s] + " matched by team name");
    }
  }
  if (ids[0] && ids[0] == ids[1]) ids[0] = ids[1] = 0;
  return ids[0] && ids[1];
}

// One code's candidates in a league, best first, up to 4: the team the
// league set matched (if this league has it), the data/team_codes.json
// override, the abbreviation, then the one team whose name fits best.
int Services::code_candidates(const std::string& league, const std::vector<espn::TeamEntry>& list, const char* code,
                              std::uint32_t known, std::uint32_t out[4]) {
  int n = 0;
  auto add = [&](std::uint32_t id) {
    if (!id || n >= 4) return;
    for (int k = 0; k < n; ++k)
      if (out[k] == id) return;
    out[n++] = id;
  };
  for (const auto& t : list)
    if (t.id == known) add(known);
  add(override_id(league, code));
  for (const auto& t : list)
    if (espn::team_has_code(t, code)) add(t.id);
  int best = 0, ties = 0;
  std::uint32_t fit = 0;
  for (const auto& t : list) {
    const int v = code_name_score(code, t.name.c_str());
    if (v > best) best = v, ties = 0, fit = t.id;
    else if (v == best) ++ties;
  }
  if (best >= 2 && !ties) add(fit);
  return n;
}

// A fixture between the two in the league on the date or a day either side.
bool Services::has_fixture(const std::string& league, std::uint32_t home, std::uint32_t away) {
  MatchInfo m{};
  return fetch_fixture(league, home, away, m, false);
}

void Services::handle(const ServiceCmd& c) {
  switch (c.kind) {
    case ServiceCmd::Kind::SetLeague: {
      {
        std::lock_guard<std::mutex> lock(mu_);
        league_ = user_league_ = c.league;
      }
      if (c.date[0]) date_ = c.date;
      load_teams();
      break;
    }
    case ServiceCmd::Kind::SetTeams:
      if (c.date[0]) date_ = c.date;
      identify(c.home, c.away, MatchSource::Manual);
      break;
    case ServiceCmd::Kind::ClearTeams: {
      MatchInfo m{};
      std::memcpy(m.roi, m_.roi, sizeof(m.roi));
      m_ = m;
      prov_ = {};
      gfix_.clear();
      prov_ahead_s_ = -1;
      for (GlyphBank& g : glyphs_) g.clear();
      vote_ = {};
      score_vote_ = {};
      score_held_ = false;
      last_unparsed_.clear();
      // The search may have moved to another league: back to the user's.
      if (league() != user_league_) {
        {
          std::lock_guard<std::mutex> lock(mu_);
          league_ = user_league_;
        }
        load_teams();
      }
      status("names cleared, reading the scorebug for the teams again");
      break;
    }
    case ServiceCmd::Kind::Refresh:
      fetch_summary(true);
      break;
    case ServiceCmd::Kind::Sub: {
      const TeamInfo& t = m_.team[c.side & 1];
      if (c.off < t.n && c.on < t.n && m_.sub_n < static_cast<std::uint32_t>(kSubsMax)) {
        SubInfo& s = m_.subs[m_.sub_n++];
        s = {};
        std::memcpy(s.off, t.squad[c.off].name, sizeof(s.off));
        std::memcpy(s.on, t.squad[c.on].name, sizeof(s.on));
        s.id = manual_id_--;
        s.side = c.side & 1;
        s.minute = minute_now();
        s.source = kSrcManual;
        apply_bookings();
      }
      break;
    }
    case ServiceCmd::Kind::Card: {
      if (m_.card_n >= static_cast<std::uint32_t>(kCardsMax) || (c.on != kCardYellow && c.on != kCardRed)) break;
      const TeamInfo& t = m_.team[c.side & 1];
      CardInfo& k = m_.cards[m_.card_n++];
      k = {};
      if (c.off < t.n) std::memcpy(k.name, t.squad[c.off].name, sizeof(k.name));
      k.id = manual_id_--;
      k.side = c.side & 1;
      // A second yellow for a named player is a red.
      k.color = c.on == kCardYellow && c.off < t.n && t.squad[c.off].card == kCardYellow ? kCardRed : c.on;
      k.minute = minute_now();
      k.source = kSrcManual;
      apply_bookings();
      log_line(std::string("card from the menu: ") + (k.color == kCardRed ? "red " : "yellow ") + t.code);
      break;
    }
    case ServiceCmd::Kind::UndoBooking: {
      // The newest manual card or sub (manual ids count down).
      std::uint32_t best = 0;
      int bi = -1;
      bool is_card = false;
      for (std::uint32_t i = 0; i < m_.card_n; ++i)
        if (m_.cards[i].source == kSrcManual && (bi < 0 || m_.cards[i].id < best)) {
          best = m_.cards[i].id;
          bi = static_cast<int>(i);
          is_card = true;
        }
      for (std::uint32_t i = 0; i < m_.sub_n; ++i)
        if (m_.subs[i].source == kSrcManual && (bi < 0 || m_.subs[i].id < best)) {
          best = m_.subs[i].id;
          bi = static_cast<int>(i);
          is_card = false;
        }
      if (bi < 0) break;
      if (is_card) {
        std::copy(m_.cards + bi + 1, m_.cards + m_.card_n, m_.cards + bi);
        --m_.card_n;
      } else {
        std::copy(m_.subs + bi + 1, m_.subs + m_.sub_n, m_.subs + bi);
        --m_.sub_n;
      }
      apply_bookings();
      break;
    }
    case ServiceCmd::Kind::PlayLog:
      play_log(c.log_id);
      break;
  }
}

std::vector<LogEntry> Services::replay_log() {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<LogEntry> out;
  out.reserve(log_.size());
  for (const auto& c : log_) out.push_back(c.e);
  return out;
}

// M18: keep the clip as JPEGs (about 8 MB at 50 fps, against 145 MB raw), newest last.
void Services::save_clip(const ClipBuffer& clip, int keep) {
  if (!jpeg_ || !jpeg_->ready() || clip.n < 4) return;
  LogClip lc;
  lc.req = clip.req;
  lc.wall_s = now_s();
  lc.meta.reserve(static_cast<std::size_t>(clip.n));
  lc.jpg.reserve(static_cast<std::size_t>(clip.n));
  std::size_t bytes = 0;
  for (int k = 0; k < clip.n; ++k) {
    std::vector<std::uint8_t> j;
    if (!jpeg_->encode(clip.frame(k), kThumbW, kThumbH, 0.8f, j)) continue;
    bytes += j.size();
    lc.meta.push_back(clip.meta[k]);
    lc.jpg.push_back(std::move(j));
  }
  if (lc.jpg.size() < 4) return;
  lc.e.id = ++log_id_;
  lc.e.kind = clip.req.kind;
  lc.e.team = clip.req.team;
  lc.e.minute = m_.clock_ms >= 0 ? static_cast<std::uint8_t>(std::min(250, m_.clock_ms / 60000 + 1)) : 0;
  lc.e.seconds = lc.meta.back().t_s - lc.meta.front().t_s;
  lc.e.kbytes = static_cast<std::uint32_t>(bytes / 1024);
  log_line("replay log: saved clip " + std::to_string(lc.e.id) + ", " + std::to_string(lc.e.kbytes) + " KB");
  std::lock_guard<std::mutex> lock(mu_);
  log_.push_back(std::move(lc));
  while (static_cast<int>(log_.size()) > keep) log_.erase(log_.begin());
}

// Decode a logged clip into the pipeline's log clip; present plays it.
void Services::play_log(std::uint32_t id) {
  const LogClip* src = nullptr;
  for (const auto& c : log_)
    if (c.e.id == id) src = &c;
  if (!src || !jpeg_) return;
  ClipBuffer& dst = pipe_.log_clip();
  // One on screen: present frees it within a frame of the click.
  bool mine = false;
  for (int tries = 0; tries < 30 && !mine; ++tries) {
    for (const ClipState from : {ClipState::Free, ClipState::Ready}) {
      ClipState s = from;
      if (!mine && dst.state.compare_exchange_strong(s, ClipState::Filling)) mine = true;
    }
    if (!mine) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!mine) return;
  if (!dst.allocate()) {
    dst.state.store(ClipState::Free, std::memory_order_release);
    log_line("replay log: not enough free memory to load the clip");
    return;
  }
  dst.req = src->req;
  dst.n = 0;
  for (std::size_t k = 0; k < src->jpg.size() && dst.n < kClipFrames; ++k) {
    if (!jpeg_->decode(src->jpg[k].data(), src->jpg[k].size(), kThumbW, kThumbH, dst.frame(dst.n))) continue;
    dst.meta[dst.n++] = src->meta[k];
  }
  dst.seq = ++clip_seq_;
  dst.state.store(dst.n >= 4 ? ClipState::Ready : ClipState::Free, std::memory_order_release);
}

// M15: wait until the ring holds t + 1.5 s, then copy the window into a free
// clip (or over one that has not started playing). Present plays it.
void Services::serve_clips() {
  ClipReq r;
  while (clip_wait_n_ < 4 && pipe_.clip_requests().try_pop(r)) {
    clip_wait_[clip_wait_n_++] = r;
    log_line("mini replay requested at " + std::to_string(r.t_s) + " s");
  }
  const ThumbRing& ring = pipe_.thumb_ring();
  while (clip_wait_n_ > 0 && ring.last_t() >= clip_wait_[0].t_s + kClipAfterS) {
    r = clip_wait_[0];
    for (int k = 1; k < clip_wait_n_; ++k) clip_wait_[k - 1] = clip_wait_[k];
    --clip_wait_n_;
    ClipBuffer* dst = nullptr;
    for (const ClipState from : {ClipState::Free, ClipState::Ready})
      for (int i = 0; i < 2 && !dst; ++i) {
        ClipState s = from;
        if (pipe_.clip(i).state.compare_exchange_strong(s, ClipState::Filling)) dst = &pipe_.clip(i);
      }
    if (!dst) {
      log_line("mini replay skipped: both clips busy");
      continue;
    }
    bool dead_before = false;
    const int n = copy_clip(ring, pipe_.key_ring(), r, *dst, dead_before);
    // Playback is by timestamp, so a low capture rate is fine; only a window
    // the ring barely covers (gap, pause, startup) is skipped.
    const float span = n > 1 ? dst->meta[n - 1].t_s - dst->meta[0].t_s : 0.f;
    if ((dead_before && r.kind != 2) || n < 4 || span < 2.5f) {
      log_line(dead_before ? "mini replay skipped: a cut or replay inside the window"
                           : "mini replay skipped: the ring does not cover the window");
      dst->state.store(ClipState::Free, std::memory_order_release);
      continue;
    }
    log_line("mini replay ready: " + std::to_string(n) + " frames, " + std::to_string(span) + " s");
    dst->seq = ++clip_seq_;
    dst->state.store(ClipState::Ready, std::memory_order_release);
    // Only this thread writes clips, so reading it here is safe while present
    // plays it, and after present frees it.
    if (const int keep = pipe_.config().load().replay_log_n) save_clip(*dst, keep);
  }
}

void Services::run() {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  {
    std::ifstream in("data/team_codes.json");
    if (in) overrides_ = nlohmann::json::parse(in, nullptr, false);
    if (overrides_.is_discarded()) overrides_ = nlohmann::json::object();
  }
  Ocr ocr;
  TextDet det;
  TextRec rec;
  jpeg_ = std::make_unique<Jpeg>();
  {
    // Round trip a small gradient once, so a broken codec turns the log off
    // here and not on the first shot.
    constexpr int kN = 64;
    std::vector<std::uint8_t> px(kN * kN * 4), back(kN * kN * 4), j;
    for (int y = 0; y < kN; ++y)
      for (int x = 0; x < kN; ++x) {
        std::uint8_t* p = &px[static_cast<std::size_t>(y * kN + x) * 4];
        p[0] = static_cast<std::uint8_t>(x * 4);
        p[1] = static_cast<std::uint8_t>(y * 4);
        p[2] = static_cast<std::uint8_t>(2 * (x + y));
        p[3] = 255;
      }
    int worst = 255;
    if (jpeg_->encode(px.data(), kN, kN, 0.8f, j) && jpeg_->decode(j.data(), j.size(), kN, kN, back.data())) {
      worst = 0;
      for (std::size_t i = 0; i < px.size(); ++i)
        if (i % 4 != 3) worst = std::max(worst, std::abs(static_cast<int>(px[i]) - static_cast<int>(back[i])));
    }
    if (worst > 48) {
      jpeg_.reset();
      log_line("replay log off: JPEG self-check failed");
    } else {
      log_line("replay log: JPEG codec ok (" + std::to_string(j.size()) + " bytes, max error " + std::to_string(worst) + ")");
    }
  }
  status(ocr.ready() ? "scorebug OCR ready" : "no OCR engine for the user's languages");
  load_teams();
  publish();
  std::string text, first, rec_text, row_text;
  std::vector<BugWord> words, rec_words;
  const std::vector<BugWord> no_words;
  while (!stop_.load()) {
    std::vector<ServiceCmd> cmds;
    {
      std::lock_guard<std::mutex> lock(mu_);
      cmds.swap(queue_);
    }
    for (const auto& c : cmds) handle(c);

    std::uint32_t idx = 0;
    if (pipe_.ocr_requests().try_pop(idx)) {
      OcrCrop& crop = pipe_.ocr_crop(idx);
      if (std::memcmp(m_.roi, crop.roi, sizeof(m_.roi)) != 0) {
        std::memcpy(m_.roi, crop.roi, sizeof(m_.roi));
        dirty_ = true;
      }
      const bool paddle = pipe_.config().load().bug_paddle != 0;
      bool parsed = false;
      first.clear();
      // 1) Neural text detector + PaddleOCR recognition when ppocr_det.onnx is present.
      if (paddle && det.ready() && rec.ready() &&
          det.detect(crop.px.get(), crop.w, crop.h, crop.w * 4, words)) {
        rec.reread(crop.px.get(), crop.w, crop.h, crop.w * 4, words, text, 0.55f);
        first = text;
        parsed = on_read(text.c_str(), words, crop);
      }
      // 2) Windows OCR across colour, luma, min(RGB) (white on coloured pills),
      //    and inverted max(RGB) (dark on bright pills), with PaddleOCR re-read
      //    and anchor-guided row/gap score recovery.
      for (int mode = 0; mode < 4 && !parsed; ++mode) {
        if (!ocr.read(crop.px.get(), crop.w, crop.h, crop.w * 4, text, mode, &words)) {
          if (mode == 0 && !ocr.ready()) break;
          continue;
        }
        if (paddle) rec.reread(crop.px.get(), crop.w, crop.h, crop.w * 4, words, text);
        if (first.empty() && !text.empty()) first = text;
        parsed = on_read(text.c_str(), words, crop);
        if (!parsed && paddle && rec.ready() && !words.empty() &&
            rec.recover_words(crop.px.get(), crop.w, crop.h, crop.w * 4, words, rec_words, rec_text, row_text)) {
          parsed = on_read(rec_text.c_str(), rec_words, crop);
          if (!parsed && !row_text.empty()) {
            if (mode == 0) first = row_text;
            parsed = on_read(row_text.c_str(), no_words, crop);
          }
        }
      }
      // 3) Tight ROI horizontal band slicing via PaddleOCR directly when anchors missed.
      if (!parsed && paddle && rec.ready() && crop.bug_roi[2] > 0 && crop.bug_roi[3] > 0) {
        const int local_roi[4] = {crop.bug_roi[0] - crop.x0, crop.bug_roi[1] - crop.y0, crop.bug_roi[2],
                                  crop.bug_roi[3]};
        if (rec.read_roi_bands(crop.px.get(), crop.w, crop.h, crop.w * 4, local_roi, rec_words, rec_text, row_text)) {
          parsed = on_read(rec_text.c_str(), rec_words, crop);
          if (!parsed && !row_text.empty()) parsed = on_read(row_text.c_str(), no_words, crop);
          if (!parsed && first.empty()) first = !row_text.empty() ? row_text : rec_text;
        }
      }
      if (!parsed && !first.empty() && last_unparsed_ != first) {
        last_unparsed_ = first;
        status("scorebug text not understood: " + first);
      }
      crop.busy.store(false, std::memory_order_release);
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    tick_clock();
    provider_sync();
    serve_clips();
    resolve_goals();
    // The summary: until the lineups are out, and while the match is on (the
    // provider's live score, every 30 s in play).
    if (m_.event_id && (provider_ != DataProvider::GoalApi || !gfix_.empty())) {
      const bool live = prov_.state == 1 || prov_.state == 2;
      const bool hold = score_held_;
      const bool want = !m_.lineup_ok || (live && pipe_.config().load().bug_provider) || hold;
      // GOAL API by the plan's daily allowance (its X-RateLimit-Limit): score
      // every 60 s, about 200 requests a match at 1,000 a day (free); every
      // 20 s, about 500 at 10,000 (pro).
      const bool goal = provider_ == DataProvider::GoalApi;
      const bool big = http_rate_limit() >= 5000;
      int every = hold ? (goal ? (big ? 10 : 15) : 10) : prov_.state == 2 ? (goal ? (big ? 20 : 60) : 30) : 120;
      // Nearly out for the day: every 2 minutes, so the match still ends with a score.
      const int left = http_rate_remaining();
      if (goal && left >= 0 && left < 50) every = std::max(every, 120);
      if (want && now_s() - last_poll_s_ >= every) {
        fetch_summary(live || hold);  // held: fresh, not the 2-minute cache
        if (score_held_) pipe_.ocr_again();
        // The provider is ahead of the score on show: read now.
        if (prov_.state == 2 && m_.teams_ok)
          for (int s = 0; s < 2; ++s)
            if (prov_.score[s] > m_.team[s].score) pipe_.ocr_again();
      }
    }
    if (dirty_) publish();
  }
}

}  // namespace touchfc
