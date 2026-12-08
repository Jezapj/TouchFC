#pragma once

#include <cstdint>
#include <type_traits>

namespace touchfc {

// Pre-match context and the live scoreboard. Written by T7 (services), read by
// T3 and present through a triple buffer, so it is a fixed-size POD.
struct PlayerInfo {
  char name[28]{};
  char pos[6]{};        // provider position, e.g. "CD-L"
  std::uint8_t jersey = 0;
  std::uint8_t starter = 0;
  std::uint8_t out = 0;  // injured or suspended
  std::uint8_t subbed = 0;  // 1 off, 2 on (manual substitutions)
  std::uint8_t place = 0;   // provider's formation order, 1 the keeper; 0 unknown
  std::uint8_t card = 0;    // CardColor: worst card shown this match
  std::uint16_t apps = 0;  // season, before the match
  std::uint16_t goals = 0;
  std::uint16_t assists = 0;
  std::uint16_t shots = 0;
};

inline constexpr int kSquadMax = 30;

// Provider's post-match team stats, for the M13 validation CSV.
struct ProviderStats {
  float possession_pct = -1.f;
  std::int32_t passes = -1;
  std::int32_t passes_ok = -1;
  std::int32_t shots = -1;
};

struct TeamInfo {
  char name[32]{};
  char code[6]{};       // provider abbreviation, matches most scorebugs
  char form[6]{};       // last five, most recent last, e.g. "WWDLW"
  char formation[10]{};
  std::uint32_t provider_id = 0;
  std::uint32_t color = 0;      // 0xRRGGBB
  std::uint32_t alt_color = 0;
  std::uint8_t has_color = 0;
  std::uint8_t n = 0;           // squad entries used
  std::int16_t score = -1;      // from the scorebug, -1 unknown
  ProviderStats post{};
  PlayerInfo squad[kSquadMax]{};
};

enum class MatchSource : std::uint8_t { None = 0, Scorebug = 1, Manual = 2, File = 3 };

// How a goal was scored, from the provider's play type.
enum GoalKind : std::uint8_t { kGoalUnknown = 0, kGoalOpen = 1, kGoalPenalty = 2, kGoalHeader = 3, kGoalFreeKick = 4,
                               kGoalOwn = 5 };

// A goal seen on the scorebug. The name comes later: from the caption beside
// the scorebug (OCR), else from the provider.
struct GoalInfo {
  char name[28]{};          // empty until known
  std::uint8_t side = 0;    // 0 home, 1 away: the team whose score went up
  std::uint8_t jersey = 0;
  std::uint8_t minute = 0;  // scorebug clock, 0 unknown
  std::uint8_t source = 0;  // 0 none yet, 1 OCR, 2 provider
  std::uint8_t own_goal = 0;
  std::uint8_t kind = kGoalUnknown;  // GoalKind, from the provider
  std::uint16_t sec = 0;     // provider's match clock, seconds
  std::uint16_t lag_s = 0;   // taken from the provider this long after it was scored (0: seen on the scorebug)
  std::uint8_t pad[2]{};
};

inline constexpr int kGoalsMax = 12;

enum CardColor : std::uint8_t { kCardNone = 0, kCardYellow = 1, kCardRed = 2 };
// Where a booking or substitution came from.
enum EventSource : std::uint8_t { kSrcNone = 0, kSrcScorebug = 1, kSrcProvider = 2, kSrcManual = 3 };

// A card. A second yellow is a red. name empty: player not known.
struct CardInfo {
  char name[28]{};
  std::uint32_t id = 0;     // provider play id; manual ones count down from 0xffffffff
  std::uint8_t side = 0;    // 0 home, 1 away
  std::uint8_t color = kCardYellow;
  std::uint8_t minute = 0;  // 0 unknown
  std::uint8_t source = kSrcNone;
};

struct SubInfo {
  char on[28]{};
  char off[28]{};
  std::uint32_t id = 0;
  std::uint8_t side = 0;
  std::uint8_t minute = 0;
  std::uint8_t source = kSrcNone;
  std::uint8_t pad = 0;
};

inline constexpr int kCardsMax = 24;
inline constexpr int kSubsMax = 24;

// One row of the provider's league table (the group with this match's teams).
struct TableRow {
  char name[24]{};
  std::uint32_t id = 0;     // provider team id
  std::int16_t gd = 0;
  std::int16_t pts = 0;
  std::uint8_t rank = 0;
  std::uint8_t played = 0;
  std::uint8_t w = 0, d = 0, l = 0;
  std::uint8_t pad[3]{};
};

inline constexpr int kTableMax = 36;

struct MatchInfo {
  std::uint32_t version = 0;
  std::uint32_t event_id = 0;   // provider fixture id, 0 until found
  char league[24]{};            // provider slug, e.g. "eng.1", "concacaf.nations.league"
  char date[10]{};              // YYYYMMDD
  MatchSource source = MatchSource::None;
  std::uint8_t teams_ok = 0;    // both sides identified
  std::uint8_t lineup_ok = 0;   // starting XIs known
  std::uint8_t prov_state = 0;  // the provider's view of the fixture: 0 none, 1 not started, 2 in play, 3 final
  std::int32_t clock_ms = -1;   // scorebug clock
  std::int32_t roi[4]{};        // scorebug x, y, w, h in frame pixels; w = 0 until found
  TeamInfo team[2]{};           // 0 home (left on the scorebug), 1 away
  char status[96]{};            // last T7 message for the control window
  std::uint32_t goal_seq = 0;   // bumps when a goal is added or its scorer is named
  std::uint32_t goal_n = 0;
  GoalInfo goals[kGoalsMax]{};
  std::int16_t score_box[2][4]{};  // where each score sits on the bug, frame pixels (x, y, w, h); w 0 unknown
  std::uint32_t score_ref_seq = 0;  // bumps when T3 should take a new reference of those pixels (ScoreWatch)
  // Cards and substitutions in match order: the provider's, the menu's, and
  // cards from a caption the scorebug OCR read ("RED CARD  Saka").
  std::uint32_t card_n = 0;
  std::uint32_t sub_n = 0;
  CardInfo cards[kCardsMax]{};
  SubInfo subs[kSubsMax]{};
  // Pre-match bookmaker odds as probabilities (home, draw, away; margin taken
  // out), kept from the first summary that has them.
  float odds_p[3]{};
  std::uint8_t odds_ok = 0;
  std::uint8_t table_n = 0;
  std::uint8_t pad2[2]{};
  char odds_by[16]{};       // bookmaker
  char table_name[40]{};    // e.g. "English Premier League"
  TableRow table[kTableMax]{};

  int cards_of(int side, std::uint8_t color) const noexcept {
    int n = 0;
    for (std::uint32_t i = 0; i < card_n && i < static_cast<std::uint32_t>(kCardsMax); ++i)
      n += cards[i].side == side && cards[i].color == color;
    return n;
  }
};

static_assert(std::is_trivially_copyable_v<MatchInfo>);

}  // namespace touchfc
