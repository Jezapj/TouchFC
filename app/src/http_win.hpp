#pragma once

#include <string>

namespace touchfc {

// Blocking HTTPS GET with WinHTTP. T7 only. bearer: an API key sent as
// "Authorization: Bearer <key>" (empty: none).
bool http_get(const std::string& url, std::string& body, std::string& error, const std::string& bearer = {});

// The X-RateLimit-Remaining of the last response that had one (-1 none yet),
// and its X-RateLimit-Limit.
int http_rate_remaining();
int http_rate_limit();

// GET through cache/<key>.json. A cached copy younger than max_age_s (or any
// age when max_age_s < 0) is used without the network; a failed fetch falls
// back to a stale copy. A replay of a past match costs no requests.
bool cached_get(const std::string& url, const std::string& key, int max_age_s, std::string& body,
                std::string& error, const std::string& bearer = {});

}  // namespace touchfc
