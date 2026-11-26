#pragma once

namespace touchfc {

// Provider slug and the name shown. Clubs, then national teams. Also the
// order a scorebug's codes are looked for when they are not in the league set.
inline constexpr const char* kLeagues[] = {"eng.1", "esp.1", "uefa.champions", "ger.1", "ita.1", "fra.1", "usa.1",
                                           "uefa.europa", "uefa.europa.conf", "por.1", "ned.1", "sco.1",
                                           "fifa.world", "fifa.friendly", "uefa.nations", "uefa.euro", "uefa.euroq",
                                           "fifa.worldq.uefa", "conmebol.america", "fifa.worldq.conmebol",
                                           "concacaf.gold", "concacaf.nations.league", "caf.nations", "afc.asian.cup"};
inline constexpr const char* kLeagueName[] = {"Premier League", "La Liga", "Champions League", "Bundesliga", "Serie A",
                                              "Ligue 1", "MLS", "Europa League", "Conference League", "Primeira Liga", "Eredivisie", "Scottish Premiership",
                                              "World Cup", "International friendly", "UEFA Nations League", "Euros",
                                              "Euro qualifying", "World Cup qualifying (UEFA)", "Copa America",
                                              "World Cup qualifying (CONMEBOL)", "Gold Cup", "CONCACAF Nations League",
                                              "Africa Cup of Nations", "Asian Cup"};
inline constexpr int kLeagueN = static_cast<int>(sizeof(kLeagues) / sizeof(kLeagues[0]));
static_assert(sizeof(kLeagues) == sizeof(kLeagueName));

}  // namespace touchfc
