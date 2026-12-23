#pragma once

#include "touchfc/espn.hpp"
#include "touchfc/glyph_bank.hpp"
#include "touchfc/match_clock.hpp"
#include "touchfc/match_info.hpp"
#include "touchfc/mini_replay.hpp"
#include "touchfc/provider_check.hpp"
#include "touchfc/scorebug.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace touchfc {

class Pipeline;
struct OcrCrop;

// Where fixtures, lineups, the provider's score and bookings come from. Fixed
// for a session (picked on the start screen). ESPN goes once GOAL API is proven.
// None: highlight mode, no network; teams and score from the scorebug only.
enum class DataProvider : std::uint8_t { Espn = 0, GoalApi = 1, None = 2 };

struct ServiceCmd {
  enum class Kind : std::uint8_t { SetLeague, SetTeams, ClearTeams, Refresh, Sub, PlayLog, Card, UndoBooking };
  std::uint32_t log_id = 0;  // PlayLog
  Kind kind = Kind::Refresh;
  char league[24]{};
  char date[10]{};          // YYYYMMDD
  std::uint32_t home = 0;   // provider team ids
  std::uint32_t away = 0;
  std::uint8_t side = 0;    // Sub: team index, squad index off and on
  std::uint8_t off = 0;     // Card: squad index, 255 player not known
  std::uint8_t on = 0;      // Card: CardColor
};

// M18: one saved key moment, as the Replays tab lists it.
struct LogEntry {
  std::uint32_t id = 0;
  std::uint8_t kind = 0;    // ClipReq kind: 0 key pass, 1 shot, 2 manual test
  std::uint8_t team = 0;    // 1 A, 2 B
  std::uint8_t minute = 0;  // scorebug clock, 0 unknown
  std::uint8_t goal = 0;    // the score went up just after this shot
  float seconds = 0.f;
  std::uint32_t kbytes = 0;
};

class Jpeg;

// T7: slow work off the hot path. Scorebug OCR, the stats provider (HTTP,
// JSON, disk cache) and manual match setup. Publishes MatchInfo to T3 and the
// UI through the pipeline's triple buffers; never waits on T1 to T3.
class Services {
 public:
  explicit Services(Pipeline& pipe, DataProvider provider = DataProvider::Espn, std::string api_key = {});
  ~Services();
  Services(const Services&) = delete;
  Services& operator=(const Services&) = delete;

  void start();
  void stop();

  // UI thread.
  void post(const ServiceCmd& cmd);
  std::vector<espn::TeamEntry> teams();
  std::string league();
  std::vector<LogEntry> replay_log();  // oldest first

 private:
  void add_goal(int side);
  void drop_goal(int side);
  void resolve_goals();
  void merge_bookings(const espn::Bookings& b);
  void apply_bookings();
  void caption_card(const char* text);
  std::int64_t caption_s_[2][kSquadMax]{};  // when each player's card caption was last taken
  std::int64_t caption_log_s_ = 0;
  std::uint8_t minute_now() const;
  std::uint32_t manual_id_ = 0xffffffffu;  // manual cards and subs count down from here
  void save_clip(const ClipBuffer& clip, int keep);
  void play_log(std::uint32_t id);
  struct LogClip {
    LogEntry e{};
    ClipReq req{};
    std::int64_t wall_s = 0;
    std::vector<ThumbMeta> meta;
    std::vector<std::vector<std::uint8_t>> jpg;
  };
  std::vector<LogClip> log_;  // T7 owns it; mu_ guards changes and the UI's copy
  std::uint32_t log_id_ = 0;
  std::unique_ptr<Jpeg> jpeg_;
  // Goal scorers: the last squad name OCR saw, and per goal when it was scored.
  int seen_side_ = -1, seen_idx_ = 0;
  std::int64_t seen_s_ = 0;
  std::int64_t goal_s_[kGoalsMax]{};
  int goal_tries_[kGoalsMax]{};
  std::int64_t goal_try_s_ = 0;
  void run();
  void handle(const ServiceCmd& c);
  void load_teams();
  void identify(std::uint32_t home, std::uint32_t away, MatchSource src);
  void fetch_summary(bool fresh);
  // crop: the pixels read (video time, origin in the frame).
  bool on_read(const char* text, const std::vector<BugWord>& words, const OcrCrop& crop);
  void tick_clock();
  void provider_sync();
  bool resolve_codes(const std::string& league, const std::vector<espn::TeamEntry>& list, const char* const codes[2],
                     std::uint32_t ids[2], bool log);
  int code_candidates(const std::string& league, const std::vector<espn::TeamEntry>& list, const char* code,
                      std::uint32_t known, std::uint32_t out[4]);
  bool has_fixture(const std::string& league, std::uint32_t home, std::uint32_t away);
  // Provider-neutral fetches (ESPN or GOAL API, by provider_).
  std::vector<espn::TeamEntry> fetch_teams(const std::string& league);
  bool fetch_fixture(const std::string& league, std::uint32_t home, std::uint32_t away, MatchInfo& m, bool keep);
  void fetch_rosters();
  std::vector<GoalInfo> fetch_plays();
  std::uint32_t override_id(const std::string& league, const char* code);
  // GOAL API.
  bool goal_get(const std::string& path, const std::string& key, int max_age_s, std::string& body, std::string& err);
  std::string goal_league(const std::string& slug);
  void goal_summary(bool fresh);
  void goal_rate_log();
  const std::string& goal_key(std::uint32_t id) const;
  void publish();
  void serve_clips();
  void status(const std::string& s);

  Pipeline& pipe_;
  DataProvider provider_ = DataProvider::Espn;
  std::string api_key_;
  std::unordered_map<std::uint32_t, std::string> gkeys_;   // team id hash -> GOAL API team id
  std::unordered_map<std::string, std::string> gleague_;   // our slug -> GOAL API league id
  std::string gfix_;                 // GOAL API fixture id of m_
  std::int64_t g_events_s_ = 0;      // last events fetch
  bool g_stats_done_ = false;        // final team stats read
  bool g_raw_card_ = false, g_raw_sub_ = false;  // first raw rows logged
  int g_rate_logged_ = -1;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::vector<ServiceCmd> queue_;
  std::vector<espn::TeamEntry> teams_;
  std::string league_ = "eng.1";
  std::string user_league_ = "eng.1";  // last picked by hand; league_ can move to where the teams were found
  std::string date_;
  MatchInfo m_{};
  bool dirty_ = true;
  std::int64_t last_poll_s_ = 0;
  nlohmann::json overrides_;
  ScorebugVote vote_;
  ScoreVote score_vote_;
  MatchClock clock_;
  int px_agree_n_ = 0;  // reads of the score on show while its pixels say changed
  bool score_held_ = false;  // the scorebug shows a score the provider does not back yet
  GlyphBank glyphs_[2];  // per side: this broadcast's score glyphs
  ProviderScore prov_;   // the provider's live or final score for the fixture
  std::int64_t prov_ahead_s_ = -1;  // since when the provider has been ahead of the score on show
  std::string last_unparsed_;
  ClipReq clip_wait_[4]{};  // requests waiting for t + 1.5 s to reach the ring
  int clip_wait_n_ = 0;
  std::uint64_t clip_seq_ = 0;
};

}  // namespace touchfc
