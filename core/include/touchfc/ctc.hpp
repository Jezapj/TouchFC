#pragma once

#include <string>
#include <vector>

namespace touchfc {

// Greedy CTC decode of a text recogniser's output (T steps of C class
// probabilities, PaddleOCR layout): class 0 is the blank, class i the dict's
// (i - 1)th entry, and one class past the dict a space. Repeats collapse
// unless a blank splits them. conf: mean probability of the characters kept
// (0 when none). T7 only (allocates).
inline void ctc_greedy(const float* probs, int T, int C, const std::vector<std::string>& dict, std::string& out,
                       float& conf) {
  out.clear();
  conf = 0.f;
  int prev = -1, n = 0;
  for (int t = 0; t < T; ++t) {
    const float* p = probs + static_cast<std::size_t>(t) * static_cast<std::size_t>(C);
    int best = 0;
    for (int c = 1; c < C; ++c)
      if (p[c] > p[best]) best = c;
    if (best != 0 && best != prev) {
      const int i = best - 1;
      if (i < static_cast<int>(dict.size())) out += dict[static_cast<std::size_t>(i)];
      else out += ' ';
      conf += p[best];
      ++n;
    }
    prev = best;
  }
  if (n) conf /= static_cast<float>(n);
}

}  // namespace touchfc
