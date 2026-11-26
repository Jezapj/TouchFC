#pragma once

#include <cstdint>

namespace touchfc {

// The match clock kept locally and checked by the scorebug reads, not copied
// from each one. Times are video time (pts in a replay, the capture clock
// live), so a paused stream or a seek is followed.
//
// A read is taken when it fits the clock on show (within kTol). One that does
// not is a candidate, never shown on its own: it becomes the clock only when a
// later read fits it as a clock would have moved on, either running (the
// candidate plus the time since) or stopped (the same value 3 s or more
// later, e.g. 45:00 at half time). A misread rarely fits its own future, so
// one-off misreads are dropped by the timing alone.
class MatchClock {
 public:
  static constexpr std::int64_t kTol = 1500;      // ms, a read against the model
  static constexpr std::int64_t kStopGap = 3000;  // ms between two equal reads for a stopped clock

  void reset() noexcept { *this = MatchClock{}; }
  bool locked() const noexcept { return locked_; }
  bool running() const noexcept { return run_; }
  // A candidate waits for a second read (read again soon), for up to 10 s.
  bool pending(std::int64_t t_ns) const noexcept { return cand_ && t_ns - cand_t_ < 10000000000LL; }

  // Clock in ms at video time t; -1 before the first lock.
  int at(std::int64_t t_ns) const noexcept {
    if (!locked_) return -1;
    if (!run_ || t_ns <= base_t_) return base_ms_;
    const std::int64_t v = base_ms_ + (t_ns - base_t_) / 1000000;
    return v > 200 * 60000 ? 200 * 60000 : static_cast<int>(v);
  }

  // A read of the clock (ms, whole seconds as shown) at video time t.
  void read(int ms, std::int64_t t_ns) noexcept {
    if (ms < 0) return;
    // Video went back (a seek in a replay): start again.
    if (last_t_ >= 0 && t_ns < last_t_ - 1000000000LL) reset();
    last_t_ = t_ns;
    if (locked_) {
      const std::int64_t p = at(t_ns), d = static_cast<std::int64_t>(ms) - p;
      if (d >= -kTol && d <= kTol) {
        cand_ = false;
        if (!run_) {
          // Stopped: a later second means it runs again.
          if (ms > base_ms_) run_ = true, base_ms_ = ms, base_t_ = t_ns;
          return;
        }
        // Running: the shown second floors the true clock, so it is in [ms, ms + 999].
        std::int64_t c = p < ms ? ms : p > ms + 999 ? ms + 999 : p;
        base_ms_ = static_cast<int>(c);
        base_t_ = t_ns;
        return;
      }
    }
    if (cand_) {
      const std::int64_t dt = (t_ns - cand_t_) / 1000000;
      const std::int64_t run_d = static_cast<std::int64_t>(ms) - (cand_ms_ + dt);
      if (dt >= 0 && run_d >= -kTol && run_d <= kTol && ms != cand_ms_) {
        lock(ms, t_ns, true);
        return;
      }
      if (dt >= kStopGap && ms == cand_ms_) {
        lock(ms, t_ns, false);
        return;
      }
      // Same value too soon to tell running from stopped: keep the first.
      if (ms == cand_ms_ && dt < kStopGap) {
        // Running fits too when the gap is under a second.
        if (dt <= 1000 && !locked_) lock(ms, t_ns, true);
        return;
      }
    }
    cand_ = true;
    cand_ms_ = ms;
    cand_t_ = t_ns;
  }

 private:
  void lock(int ms, std::int64_t t_ns, bool run) noexcept {
    locked_ = true;
    run_ = run;
    base_ms_ = ms;
    base_t_ = t_ns;
    cand_ = false;
  }
  bool locked_ = false, run_ = false;
  int base_ms_ = 0;
  std::int64_t base_t_ = 0;
  bool cand_ = false;
  int cand_ms_ = 0;
  std::int64_t cand_t_ = 0;
  std::int64_t last_t_ = -1;
};

}  // namespace touchfc
