#include "touchfc/mini_replay.hpp"
#include "touchfc/panel_flip.hpp"
#include "touchfc/arena.hpp"
#include "touchfc/ball_pick.hpp"
#include "touchfc/blocking_spsc.hpp"
#include "touchfc/config_json.hpp"
#include "touchfc/cpu.hpp"
#include "touchfc/detection.hpp"
#include "touchfc/detector_presets.hpp"
#include "touchfc/detr.hpp"
#include "touchfc/espn.hpp"
#include "touchfc/goal_api.hpp"
#include "touchfc/events.hpp"
#include "touchfc/frame_check.hpp"
#include "touchfc/ctc.hpp"
#include "touchfc/glyph_bank.hpp"
#include "touchfc/provider_check.hpp"
#include "touchfc/gmc.hpp"
#include "touchfc/hdr_sink.hpp"
#include "touchfc/homography.hpp"
#include "touchfc/camera_prior.hpp"
#include "touchfc/image_gmc.hpp"
#include "touchfc/pitch_calib.hpp"
#include "touchfc/kalman.hpp"
#include "touchfc/line_fit.hpp"
#include "touchfc/mailbox.hpp"
#include "touchfc/match_clock.hpp"
#include "touchfc/match_flow.hpp"
#include "touchfc/nms.hpp"
#include "touchfc/pitch.hpp"
#include "touchfc/pitch_control.hpp"
#include "touchfc/possession.hpp"
#include "touchfc/pitch_landmarks.hpp"
#include "touchfc/pitch_pose.hpp"
#include "touchfc/play_state.hpp"
#include "touchfc/preprocess.hpp"
#include "touchfc/scorebug.hpp"
#include "touchfc/seqlock.hpp"
#include "touchfc/scene.hpp"
#include "touchfc/slot_pool.hpp"
#include "touchfc/spsc_ring.hpp"
#include "touchfc/team.hpp"
#include "touchfc/telemetry.hpp"
#include "touchfc/time.hpp"
#include "touchfc/tracker.hpp"
#include "touchfc/triple_buffer.hpp"
#include "touchfc/types.hpp"
#include "touchfc/wake.hpp"
#include "touchfc/win_prob.hpp"
#include "touchfc/yolo.hpp"

#include <catch2/catch_test_macros.hpp>
#include <algorithm>

#include <chrono>
#include <cmath>
#include <cstring>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <cstring>
#include <thread>
#include <string>
#include <vector>

using namespace touchfc;

TEST_CASE("steady clock is monotonic") {
  const TimeNs a = now_ns();
  const TimeNs b = now_ns();
  REQUIRE(b >= a);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  const TimeNs c = now_ns();
  REQUIRE(c - a >= 1'000'000);
}

TEST_CASE("spsc ring rejects overflow and preserves order") {
  SpscRing<std::uint32_t, 8> ring;
  for (std::uint32_t i = 0; i < 8; ++i) REQUIRE(ring.try_push(i));
  REQUIRE_FALSE(ring.try_push(99));
  std::uint32_t v = 0;
  REQUIRE(ring.try_pop(v));
  REQUIRE(v == 0);
  REQUIRE(ring.try_push(8));
  for (std::uint32_t expect = 1; expect <= 8; ++expect) {
    REQUIRE(ring.try_pop(v));
    REQUIRE(v == expect);
  }
  REQUIRE_FALSE(ring.try_pop(v));
}

TEST_CASE("spsc try_push_with writes in place") {
  SpscRing<std::uint64_t, 4> ring;
  REQUIRE(ring.try_push_with([](std::uint64_t& slot) noexcept { slot = 42; }));
  std::uint64_t v = 0;
  REQUIRE(ring.try_pop(v));
  REQUIRE(v == 42);
}

TEST_CASE("spsc concurrent order") {
  constexpr std::uint32_t kN = 200000;
  auto ring = std::make_unique<SpscRing<std::uint32_t, 1024>>();
  std::atomic<int> bad{0};
  std::thread producer([&] {
    for (std::uint32_t i = 0; i < kN; ++i) {
      while (!ring->try_push(i)) cpu_pause();
    }
  });
  std::uint32_t expect = 0;
  while (expect < kN) {
    std::uint32_t v = 0;
    if (!ring->try_pop(v)) {
      cpu_pause();
      continue;
    }
    if (v != expect) bad.fetch_add(1);
    ++expect;
  }
  producer.join();
  REQUIRE(bad.load() == 0);
}

TEST_CASE("mailbox drops the displaced index") {
  Mailbox box;
  REQUIRE(box.publish(1) == Mailbox::kEmpty);
  REQUIRE(box.publish(2) == 1);
  REQUIRE(box.take() == 2);
  REQUIRE(box.take() == Mailbox::kEmpty);
}

TEST_CASE("mailbox concurrent tokens are unique") {
  constexpr std::uint32_t kN = 100000;
  Mailbox box;
  std::vector<std::uint8_t> got(kN);
  std::atomic<int> dups{0};
  auto claim = [&](std::uint32_t token) {
    if (token == Mailbox::kEmpty) return;
    if (token >= kN) {
      dups.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    const std::uint8_t prev = std::atomic_ref<std::uint8_t>(got[token]).exchange(1);
    if (prev != 0) dups.fetch_add(1, std::memory_order_relaxed);
  };
  std::atomic<bool> producer_done{false};
  std::thread producer([&] {
    for (std::uint32_t i = 0; i < kN; ++i) claim(box.publish(i));
    producer_done.store(true, std::memory_order_release);
  });
  std::thread consumer([&] {
    for (;;) {
      std::uint32_t v = box.take();
      if (v == Mailbox::kEmpty) {
        if (!producer_done.load(std::memory_order_acquire)) {
          cpu_pause();
          continue;
        }
        v = box.take();
        if (v == Mailbox::kEmpty) break;
      }
      claim(v);
    }
  });
  producer.join();
  consumer.join();
  REQUIRE(dups.load() == 0);
  std::uint32_t missing = 0;
  for (std::uint32_t i = 0; i < kN; ++i) {
    if (std::atomic_ref<std::uint8_t>(got[i]).load() == 0) ++missing;
  }
  REQUIRE(missing == 0);
}

TEST_CASE("triple buffer does not tear and keeps three owners apart") {
  struct Rec {
    std::uint64_t a, b, c, d;
  };
  TripleBuffer<Rec> buf;
  std::atomic<bool> start{false};
  std::atomic<bool> writer_done{false};
  std::atomic<int> bad{0};
  std::atomic<int> reads{0};
  std::thread writer([&] {
    while (!start.load()) cpu_pause();
    for (std::uint64_t i = 1; i <= 150000; ++i) {
      Rec& slot = buf.write_slot();
      slot.a = slot.b = slot.c = slot.d = i;
      buf.publish();
    }
    writer_done.store(true);
  });
  std::thread reader([&] {
    while (!start.load()) cpu_pause();
    while (!writer_done.load()) {
      Rec* p = buf.try_read();
      if (!p) {
        cpu_pause();
        continue;
      }
      if (!(p->a == p->b && p->b == p->c && p->c == p->d)) bad.fetch_add(1);
      reads.fetch_add(1);
    }
    if (Rec* p = buf.try_read()) {
      if (!(p->a == p->b && p->b == p->c && p->c == p->d)) bad.fetch_add(1);
      reads.fetch_add(1);
    }
  });
  start.store(true);
  writer.join();
  reader.join();
  REQUIRE(bad.load() == 0);
  REQUIRE(reads.load() > 0);
}

TEST_CASE("seqlock snapshot is consistent under a writer") {
  struct Rec {
    std::uint64_t w[8];
  };
  static_assert(sizeof(Rec) % 8 == 0);
  SeqLock<Rec> seq;
  std::atomic<bool> start{false};
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::thread writer([&] {
    while (!start.load()) cpu_pause();
    Rec rec{};
    for (std::uint64_t i = 1; i <= 100000; ++i) {
      for (auto& word : rec.w) word = i;
      seq.store(rec);
    }
    stop.store(true, std::memory_order_release);
  });
  std::thread reader([&] {
    while (!start.load()) cpu_pause();
    while (!stop.load(std::memory_order_acquire)) {
      const Rec rec = seq.load();
      const std::uint64_t v = rec.w[0];
      for (int i = 1; i < 8; ++i) {
        if (rec.w[i] != v) bad.fetch_add(1);
      }
    }
  });
  start.store(true);
  writer.join();
  reader.join();
  REQUIRE(bad.load() == 0);
  Rec last{};
  for (auto& word : last.w) word = 7;
  seq.store(last);
  REQUIRE(seq.load().w[3] == 7);
}

TEST_CASE("slot pool hands out each index once") {
  constexpr int kSlots = 32;
  SlotPool pool(kSlots);
  std::atomic<int> owner[kSlots];
  for (auto& o : owner) o.store(0);
  std::atomic<int> bad{0};
  std::atomic<int> ops{0};
  auto worker = [&] {
    for (int n = 0; n < 20000; ++n) {
      const int slot = pool.try_acquire();
      if (slot < 0) {
        cpu_pause();
        continue;
      }
      int expected = 0;
      if (!owner[slot].compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        bad.fetch_add(1);
      }
      owner[slot].store(0, std::memory_order_release);
      pool.release(static_cast<std::uint32_t>(slot));
      ops.fetch_add(1);
    }
  };
  std::thread threads[4];
  for (auto& t : threads) t = std::thread(worker);
  for (auto& t : threads) t.join();
  REQUIRE(bad.load() == 0);
  REQUIRE(ops.load() > 0);
  REQUIRE(pool.free_approx() == kSlots);

  int got = 0;
  int slots[kSlots];
  for (;;) {
    const int s = pool.try_acquire();
    if (s < 0) break;
    slots[got++] = s;
  }
  REQUIRE(got == kSlots);
  REQUIRE(pool.try_acquire() < 0);
  for (int i = 0; i < got; ++i) pool.release(static_cast<std::uint32_t>(slots[i]));
}

TEST_CASE("wake is not lost if notify happens first") {
  WakeSeq wake;
  const std::uint32_t seen = wake.load();
  wake.notify();
  const std::uint32_t now = wake.wait_from(seen, 0);
  REQUIRE(now != seen);
}

TEST_CASE("wake unblocks a sleeper") {
  WakeSeq wake;
  std::atomic<bool> entered{false};
  std::atomic<bool> done{false};
  const std::uint32_t seen = wake.load();
  std::thread waiter([&] {
    entered.store(true);
    wake.wait_from(seen, 0);
    done.store(true);
  });
  while (!entered.load()) cpu_pause();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  REQUIRE_FALSE(done.load());
  wake.notify();
  waiter.join();
  REQUIRE(done.load());
}

TEST_CASE("blocking spsc waits for space and for data") {
  BlockingSpsc<int, 2> q;
  REQUIRE(q.try_push(1));
  REQUIRE(q.try_push(2));
  std::atomic<bool> stop{false};
  std::atomic<bool> pushed{false};
  std::thread producer([&] {
    REQUIRE(q.push_wait(3, stop));
    pushed.store(true);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  REQUIRE_FALSE(pushed.load());
  int v = 0;
  REQUIRE(q.try_pop(v));
  REQUIRE(v == 1);
  producer.join();
  REQUIRE(pushed.load());
  while (q.try_pop(v)) {
  }

  std::atomic<int> popped_value{-1};
  std::thread consumer([&] {
    int out = -1;
    if (q.pop_wait(out, stop)) popped_value.store(out);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  REQUIRE(popped_value.load() == -1);
  REQUIRE(q.try_push(9));
  consumer.join();
  REQUIRE(popped_value.load() == 9);

  std::atomic<bool> blocked_done{false};
  std::thread blocked([&] {
    int out = 0;
    blocked_done.store(!q.pop_wait(out, stop));
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  stop.store(true);
  q.wake();
  blocked.join();
  REQUIRE(blocked_done.load());
}

TEST_CASE("arena aligns, resets and refuses overflow") {
  Arena arena(256);
  void* a = arena.allocate(16, 64);
  void* b = arena.allocate(32, 64);
  REQUIRE(a != nullptr);
  REQUIRE(b != nullptr);
  REQUIRE(reinterpret_cast<std::uintptr_t>(a) % 64 == 0);
  REQUIRE(reinterpret_cast<std::uintptr_t>(b) % 64 == 0);
  REQUIRE(b > a);
  REQUIRE(arena.allocate(10'000, 64) == nullptr);
  arena.reset();
  void* c = arena.allocate(16, 64);
  REQUIRE(c == a);
}

TEST_CASE("spadl conversion round-trips and flips attack direction") {
  const PitchPoint centre{0.f, 0.f};
  const PitchPoint spadl = internal_to_spadl(centre, +1);
  REQUIRE(spadl.x == 52.5f);
  REQUIRE(spadl.y == 34.f);
  const PitchPoint back = spadl_to_internal(spadl, +1);
  REQUIRE(back.x == 0.f);
  REQUIRE(back.y == 0.f);

  const PitchPoint attacking_goal = internal_to_spadl(PitchPoint{52.5f, 0.f}, +1);
  REQUIRE(attacking_goal.x == 105.f);
  const PitchPoint other = internal_to_spadl(PitchPoint{-52.5f, 0.f}, -1);
  REQUIRE(other.x == 105.f);

  const PitchPoint sample{10.f, -4.f};
  const PitchPoint via = spadl_to_internal(internal_to_spadl(sample, -1), -1);
  REQUIRE(via.x == sample.x);
  REQUIRE(via.y == sample.y);
}

TEST_CASE("black-frame and stride hash") {
  std::vector<std::uint8_t> black(64 * 32 * 4, 0);
  REQUIRE(looks_black_bgra(black.data(), 64, 32, 64 * 4));
  // step_x is width/8 == 8, so x = 8 is on the sample grid.
  black[8 * 4 + 0] = 200;
  black[8 * 4 + 1] = 200;
  black[8 * 4 + 2] = 200;
  REQUIRE_FALSE(looks_black_bgra(black.data(), 64, 32, 64 * 4));

  std::vector<std::uint8_t> a(128, 1);
  std::vector<std::uint8_t> b = a;
  REQUIRE(hash_bytes_stride(a.data(), a.size(), 16) == hash_bytes_stride(b.data(), b.size(), 16));
  b[0] = 2;
  REQUIRE(hash_bytes_stride(a.data(), a.size(), 16) != hash_bytes_stride(b.data(), b.size(), 16));
}

TEST_CASE("telemetry hub and hdr percentiles") {
  TelemetryHub hub;
  TelemetrySample sample;
  sample.frame = 3;
  sample.stage = static_cast<std::uint8_t>(Stage::Track);
  sample.t_begin = 0;
  sample.t_end = 1000;
  REQUIRE(hub.push(2, sample));
  int got = 0;
  hub.drain([&](const TelemetrySample& s) {
    ++got;
    REQUIRE(s.frame == 3);
    REQUIRE(s.t_end - s.t_begin == 1000);
  });
  REQUIRE(got == 1);

  HdrSink sink;
  for (int i = 0; i < 1000; ++i) {
    TelemetrySample s;
    s.stage = static_cast<std::uint8_t>(Stage::Present);
    s.t_begin = 0;
    s.t_end = 1'000'000 + static_cast<std::int64_t>(i) * 1000;
    sink.record(s);
  }
  const LatencySnapshot snap = sink.snapshot();
  const int present = static_cast<int>(Stage::Present);
  REQUIRE(snap.count[present] == 1000);
  REQUIRE(snap.p50_ns[present] > 500'000);
  REQUIRE(snap.p50_ns[present] < 2'000'000);
  REQUIRE(sink.write_csv("telemetry_test.csv"));
  std::remove("telemetry_test.csv");
}

TEST_CASE("config fits the seqlock") {
  SeqLock<Config> cfg(Config{});
  Config next = cfg.load();
  next.version = 2;
  next.conf_player = 0.5f;
  next.show_boxes = 0;
  cfg.store(next);
  const Config got = cfg.load();
  REQUIRE(got.version == 2);
  REQUIRE(got.conf_player == 0.5f);
  REQUIRE(got.show_boxes == 0);
}

TEST_CASE("letterbox parameters round-trip a box") {
  const LetterboxParams p = make_letterbox(1920, 1080, 640);
  REQUIRE(p.scale > 0.33f);
  REQUIRE(p.scale < 0.34f);
  REQUIRE(p.pad_x == 0.f);          // 1920x scales to 640x
  REQUIRE(p.pad_y > 0);              // 1080y scales to 360y, 140y padding total
  float x = 320.f, y = 180.f, w = 64.f, h = 128.f;
  unletterbox_box(p, x, y, w, h);
  // 320 letterboxed <-> 960 src; 180 lb y-pad is 140, so (180 - 140) / scale = 120
  REQUIRE(std::abs(x - 960.f) < 1.f);
  REQUIRE(std::abs(y - 120.f) < 1.f);
}

TEST_CASE("preprocess scalar and avx2 agree where defined") {
  constexpr std::uint32_t sw = 320, sh = 180, D = 128;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(sw) * sh * 4);
  for (std::size_t i = 0; i < src.size(); i += 4) {
    src[i + 0] = static_cast<std::uint8_t>((i / 4) & 0xff);        // B
    src[i + 1] = static_cast<std::uint8_t>(((i / 4) >> 8) & 0xff); // G
    src[i + 2] = static_cast<std::uint8_t>(((i / 4) >> 1) & 0xff); // R
    src[i + 3] = 255;
  }
  const LetterboxParams p = make_letterbox(sw, sh, D);
  std::vector<float> a(3 * D * D), b(3 * D * D);
  bgra_letterbox_to_chw_scalar(src.data(), sw, sh, sw * 4, a.data(), p);
#if defined(TOUCHFC_HAS_AVX2)
  bgra_letterbox_to_chw_avx2(src.data(), sw, sh, sw * 4, b.data(), p);
  // Nearest + fixed-point can disagree by one source pixel at a few lanes.
  // Count mismatches instead of requiring bitwise equality.
  int bad = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::abs(a[i] - b[i]) > 1.5f / 255.f) ++bad;
  }
  REQUIRE(bad * 1000 < static_cast<int>(a.size()));  // < 0.1 % of pixels disagree
#else
  REQUIRE(a == a);  // AVX2 not compiled; scalar path is the only one.
#endif
}

TEST_CASE("preprocess paints the letterbox borders") {
  constexpr std::uint32_t sw = 160, sh = 90, D = 64;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(sw) * sh * 4, 50);
  const LetterboxParams p = make_letterbox(sw, sh, D);
  std::vector<float> dst(3 * D * D);
  bgra_letterbox_to_chw(src.data(), sw, sh, sw * 4, dst.data(), p);
  // Top row is pure padding for 160x90 -> 64x36 inside 64x64 (14 px pad).
  const float pad = 114.f / 255.f;
  REQUIRE(std::abs(dst[0] - pad) < 1e-3f);
  REQUIRE(std::abs(dst[D * D] - pad) < 1e-3f);         // G plane
  REQUIRE(std::abs(dst[2 * D * D] - pad) < 1e-3f);     // B plane
}

TEST_CASE("greedy nms keeps the top box per class and drops overlaps") {
  Detection d[6]{};
  d[0] = {100, 100, 50, 100, 0.95f, 0, 0};
  d[1] = {110, 100, 50, 100, 0.80f, 0, 0};  // overlaps d[0], same class -> drop
  d[2] = {400, 100, 50, 100, 0.70f, 0, 0};  // alone, same class -> keep
  d[3] = {100, 100, 50, 100, 0.60f, 1, 0};  // overlaps d[0] but different class -> keep
  d[4] = {800, 800,  8,   8, 0.90f, 3, 0};  // ball, alone -> keep
  d[5] = {802, 801,  8,   8, 0.50f, 3, 0};  // overlaps ball -> drop
  const std::uint32_t kept = greedy_nms(d, 6, 0.45f);
  REQUIRE(kept == 4);
  // The strongest four should be: 0.95 (cls 0), 0.90 (cls 3), 0.70 (cls 0), 0.60 (cls 1).
  float scores[4] = {d[0].score, d[1].score, d[2].score, d[3].score};
  for (float s : scores) REQUIRE(s >= 0.6f);
}

TEST_CASE("yolo decode drops below-threshold anchors") {
  constexpr std::uint32_t nc = 4;
  constexpr std::uint32_t na = 32;
  std::vector<float> output(static_cast<std::size_t>(4 + nc) * na, 0.f);
  auto set = [&](std::uint32_t ch, std::uint32_t a, float v) {
    output[static_cast<std::size_t>(ch) * na + a] = v;
  };
  // Anchor 0: a confident player at (100,100,64,128) in a 640x640 letterbox.
  set(0, 0, 100 + 32);  // cx
  set(1, 0, 100 + 64);  // cy
  set(2, 0, 64);
  set(3, 0, 128);
  set(4, 0, 0.9f);  // class 0 score
  // Anchor 1: a weak ball below threshold.
  set(0, 1, 300);
  set(1, 1, 300);
  set(2, 1, 8);
  set(3, 1, 8);
  set(7, 1, 0.2f);
  // Anchor 2: another high-score ball.
  set(0, 2, 500);
  set(1, 2, 500);
  set(2, 2, 10);
  set(3, 2, 10);
  set(7, 2, 0.95f);
  const LetterboxParams p = make_letterbox(1280, 720, 640);
  Detection out[16]{};
  std::uint32_t count = 0;
  bool trunc = false;
  decode_yolov8(output.data(), nc, na, 0.25f, p, out, 16, count, trunc);
  REQUIRE_FALSE(trunc);
  REQUIRE(count == 2);
  REQUIRE(out[0].score >= 0.9f);              // sorted by score, 0.95 first
  REQUIRE(out[0].class_id == 3);
  REQUIRE(out[1].class_id == 0);
}

TEST_CASE("stretch maps a box back with separate x and y scales") {
  const LetterboxParams p = make_stretch(1280, 720, 640);
  REQUIRE(p.pad_x == 0.f);
  REQUIRE(p.pad_y == 0.f);
  float x = 320, y = 320, w = 64, h = 64;
  unletterbox_box(p, x, y, w, h);
  REQUIRE(std::abs(x - 640.f) < 1e-3f);
  REQUIRE(std::abs(y - 360.f) < 1e-3f);
  REQUIRE(std::abs(w - 128.f) < 1e-3f);
  REQUIRE(std::abs(h - 72.f) < 1e-3f);
  // Preprocess samples the stretched source: dst row 320 is src row 360.
  std::vector<std::uint8_t> src(1280u * 720u * 4u, 0);
  for (std::uint32_t y = 358; y < 363; ++y)  // red patch at the centre
    for (std::uint32_t x = 636; x < 646; ++x) src[(y * 1280u + x) * 4u + 2] = 255;
  std::vector<float> dst(3u * 640u * 640u);
  bgra_letterbox_to_chw(src.data(), 1280, 720, 1280 * 4, dst.data(), p);
  REQUIRE(dst[320u * 640u + 320u] == 1.f);
  const LetterboxParams lb = make_letterbox(1280, 720, 640);
  REQUIRE(lb.scale_y == lb.scale);
}

TEST_CASE("detr dense: logits, class map, background never wins") {
  // RF-DETR style: boxes [Q,4] cxcywh in [0,1], scores [Q,C] logits, slot 0 a
  // superclass the map drops.
  constexpr std::uint32_t Q = 3, C = 5;
  const float boxes[Q * 4] = {0.5f, 0.5f, 0.1f, 0.2f,  0.25f, 0.25f, 0.01f, 0.01f,  0.9f, 0.9f, 0.1f, 0.1f};
  const float scores[Q * C] = {
      9.f, -1.f, -5.f, 3.f, -5.f,   // background highest, then player: a player
      -9.f, 2.f, -9.f, -9.f, -9.f,  // ball
      -9.f, -9.f, -9.f, -3.f, -9.f, // weak: sigmoid(-3) = 0.047
  };
  DetectorPreset preset;
  preset.classes = {"", "ball", "goalkeeper", "player", "referee"};
  std::int8_t map[kMaxModelClasses];
  const std::uint32_t mn = build_class_map(preset, C, map);
  REQUIRE(mn == C);
  const LetterboxParams lb = make_stretch(1280, 720, 640);
  Detection out[8];
  bool trunc = true;
  const std::uint32_t n = decode_detr_dense(boxes, 4, scores, C, Q, C, DetrBox::CxcywhNorm, 0.25f,
                                            lb, map, mn, out, 8, trunc);
  REQUIRE_FALSE(trunc);
  REQUIRE(n == 2);
  REQUIRE(out[0].class_id == 0);  // player, sigmoid(3) = 0.95
  REQUIRE(out[0].score > 0.9f);
  REQUIRE(std::abs(out[0].x - (640.f - 64.f)) < 1e-2f);
  REQUIRE(std::abs(out[0].h - 144.f) < 1e-2f);
  REQUIRE(out[1].class_id == 3);  // ball
  // Probabilities are read as they are.
  const float probs[Q * C] = {0, 0, 0, 0.8f, 0, 0, 0.3f, 0, 0, 0, 0, 0, 0, 0, 0.1f};
  REQUIRE(decode_detr_dense(boxes, 4, probs, C, Q, C, DetrBox::CxcywhNorm, 0.25f, lb, map, mn,
                            out, 8, trunc) == 2);
  REQUIRE(std::abs(out[1].score - 0.3f) < 1e-6f);
}

TEST_CASE("detr sparse: deploy export labels, pixel boxes, capacity keeps the best") {
  constexpr std::uint32_t Q = 4;
  const std::int64_t labels[Q] = {2, 0, 7, 2};  // player, ball, unknown, player
  const float boxes[Q * 4] = {10, 20, 30, 60,  100, 100, 104, 104,  0, 0, 5, 5,  200, 200, 220, 260};
  const float scores[Q] = {0.6f, 0.9f, 0.99f, 0.7f};
  DetectorPreset preset;
  preset.classes = {"ball", "goalkeeper", "player", "referee"};
  std::int8_t map[kMaxModelClasses];
  const std::uint32_t mn = build_class_map(preset, 4, map);
  const LetterboxParams lb = make_letterbox(640, 640, 640);
  Detection out[2];
  bool trunc = false;
  const std::uint32_t n =
      decode_detr_sparse(labels, boxes, scores, Q, DetrBox::XyxyPx, 0.5f, lb, map, mn, out, 2, trunc);
  REQUIRE(trunc);
  REQUIRE(n == 2);
  REQUIRE(out[0].class_id == 3);  // ball 0.9
  REQUIRE(out[1].class_id == 0);  // player 0.7 replaced 0.6
  REQUIRE(out[1].score == 0.7f);
  REQUIRE(out[1].w == 20.f);
  REQUIRE(out[1].h == 60.f);
}

TEST_CASE("class names map by keyword") {
  REQUIRE(touchfc_class_of("soccer-ball") == 3);
  REQUIRE(touchfc_class_of("soccer-player") == 0);
  REQUIRE(touchfc_class_of("soccer-referee") == 2);
  REQUIRE(touchfc_class_of("Goalkeeper") == 1);
  REQUIRE(touchfc_class_of("football-player") == 0);
  REQUIRE(touchfc_class_of("sports ball") == 3);
  REQUIRE(touchfc_class_of("person") == 0);
  REQUIRE(touchfc_class_of("") == -1);
  REQUIRE(touchfc_class_of("car") == -1);
}

TEST_CASE("detector presets: parse, skip bad entries, COCO map by default") {
  const std::string text = R"({"detectors": [
    {"name": "a", "file": "m/a.onnx", "resize": "stretch", "norm": "imagenet", "classes": ["ball", "player"]},
    {"name": "bad", "file": 3},
    {"name": "b", "file": "m/b.onnx", "note": 7},
    {"name": "c", "file": "m/c.onnx"}]})";
  const auto p = parse_detector_presets(text);
  REQUIRE(p.size() == 2);
  REQUIRE(p[0].stretch);
  REQUIRE(p[0].imagenet);
  REQUIRE(p[0].classes.size() == 2);
  REQUIRE_FALSE(p[1].stretch);
  REQUIRE(parse_detector_presets("not json").empty());
  std::int8_t map[kMaxModelClasses];
  REQUIRE(build_class_map(p[1], 80, map) == 80);
  REQUIRE(map[0] == 0);
  REQUIRE(map[32] == 3);
  REQUIRE(map[2] == -1);
  REQUIRE(build_class_map(p[1], 4, map) == 0);  // a 4-class head without a list: ids as they are
  Detection d[3]{};
  d[0].class_id = 32;
  d[1].class_id = 5;
  d[2].class_id = 0;
  build_class_map(p[1], 80, map);
  REQUIRE(apply_class_map(d, 3, map, 80) == 2);
  REQUIRE(d[0].class_id == 3);
  REQUIRE(d[1].class_id == 0);
}

TEST_CASE("1D kalman learns velocity") {
  Kalman1D k;
  k.Pxx = 100.f;
  k.Pvv = 100.f;
  const float dt = 1.f / 30.f;
  for (int i = 0; i < 90; ++i) {
    k.predict(dt, 0.5f, 0.5f);
    k.update(50.f * (i + 1) * dt, 2.f);
  }
  REQUIRE(std::abs(k.v - 50.f) < 5.f);
}

TEST_CASE("gmc ignores one bad pair") {
  float px[] = {100, 200, 300, 400, 500, 50};
  float py[] = {100, 100, 100, 100, 100, 100};
  float cx[] = {110, 210, 310, 410, 510, 400};
  float cy[] = {105, 105, 105, 105, 105, 300};
  const auto g = estimate_translation(px, py, cx, cy, 6);
  REQUIRE(std::abs(g.dx - 10.f) < 1.f);
  REQUIRE(std::abs(g.dy - 5.f) < 1.f);
}

TEST_CASE("tracker keeps ids across a pan") {
  Tracker tr;
  TrackerParams params;
  params.conf_new_track = 0.5f;
  Detection dets[2]{};
  dets[0] = {100, 300, 40, 80, 0.9f, 0, 0};
  dets[1] = {500, 300, 40, 80, 0.9f, 0, 0};
  tr.update(dets, 2, 0.02f, {}, params);
  const auto a = dets[0].track_id;
  const auto b = dets[1].track_id;
  REQUIRE(a != 0);
  REQUIRE(b != 0);
  REQUIRE(a != b);
  for (int i = 0; i < 40; ++i) {
    dets[0] = {100.f + 5.f * (i + 1), 300, 40, 80, 0.9f, 0, 0};
    dets[1] = {500.f + 5.f * (i + 1), 300, 40, 80, 0.9f, 0, 0};
    tr.update(dets, 2, 0.02f, {}, params);
    REQUIRE(dets[0].track_id == a);
    REQUIRE(dets[1].track_id == b);
  }
}

TEST_CASE("homography recovers a scale and shift") {
  const float sx[] = {10, 40, 10, 40, 25};
  const float sy[] = {10, 10, 40, 40, 25};
  float dx[5], dy[5];
  for (int i = 0; i < 5; ++i) {
    dx[i] = 2.f * sx[i] + 1.f;
    dy[i] = 3.f * sy[i] - 4.f;
  }
  Homography H;
  REQUIRE(fit_homography(sx, sy, dx, dy, 5, H));
  float X = 0, Y = 0;
  apply_homography(H, 15.f, 15.f, X, Y);
  REQUIRE(std::abs(X - 31.f) < 0.05f);
  REQUIRE(std::abs(Y - 41.f) < 0.05f);
  REQUIRE(H.rms_m < 0.05f);
}

TEST_CASE("green frame is a wide scene") {
  std::vector<std::uint8_t> px(64 * 64 * 4, 0);
  for (std::size_t i = 0; i < px.size(); i += 4) {
    px[i] = 30;
    px[i + 1] = 170;
    px[i + 2] = 30;
  }
  REQUIRE(classify_scene_bgra(px.data(), 64, 64, 64 * 4) == Scene::Wide);
  std::fill(px.begin(), px.end(), 0);
  REQUIRE(classify_scene_bgra(px.data(), 64, 64, 64 * 4) == Scene::Other);
}

TEST_CASE("pitch landmarks sit on the 105 by 68 frame") {
  float x = 0, y = 0;
  pitch_landmark_m(0, x, y);
  REQUIRE(std::abs(x - -52.5f) < 0.05f);
  REQUIRE(std::abs(y - 34.f) < 0.05f);
  pitch_landmark_m(13, x, y);
  REQUIRE(std::abs(x) < 0.05f);
  REQUIRE(std::abs(y - 34.f) < 0.05f);
}

TEST_CASE("ransac homography ignores one bad point") {
  const float sx[] = {10, 40, 10, 40, 25, 70, 70, 25};
  const float sy[] = {10, 10, 40, 40, 25, 15, 50, 55};
  float dx[8], dy[8];
  for (int i = 0; i < 8; ++i) {
    dx[i] = 2.f * sx[i] + 1.f;
    dy[i] = 3.f * sy[i] - 4.f;
  }
  dx[7] += 30.f;
  Homography H;
  REQUIRE(fit_homography_ransac(sx, sy, dx, dy, 8, 1.f, H));
  float X = 0, Y = 0;
  apply_homography(H, 15.f, 15.f, X, Y);
  REQUIRE(std::abs(X - 31.f) < 0.05f);
  REQUIRE(std::abs(Y - 41.f) < 0.05f);
}

TEST_CASE("pitch pose decode keeps the visible keypoints") {
  constexpr std::uint32_t anchors = 2;
  constexpr std::uint32_t kpts = 2;
  constexpr std::uint32_t channels = 5 + 3 * kpts;
  float out[channels * anchors]{};
  out[4 * anchors + 1] = 0.9f;
  const std::size_t k0 = static_cast<std::size_t>(5) * anchors;
  out[k0 + 1] = 100.f;
  out[k0 + anchors + 1] = 50.f;
  out[k0 + 2 * anchors + 1] = 0.8f;
  const std::size_t k1 = static_cast<std::size_t>(8) * anchors;
  out[k1 + 1] = 10.f;
  out[k1 + anchors + 1] = 10.f;
  out[k1 + 2 * anchors + 1] = 0.1f;
  const LetterboxParams lb = make_letterbox(640, 640, 640);
  PitchKeypoint found[4];
  const std::uint32_t n = decode_pitch_pose(out, kpts, anchors, 0.25f, 0.4f, lb, found, 4);
  REQUIRE(n == 1);
  REQUIRE(found[0].id == 0);
  REQUIRE(std::abs(found[0].x - 100.f) < 0.01f);
  REQUIRE(std::abs(found[0].y - 50.f) < 0.01f);
}

TEST_CASE("pitch presets read the pitch_models list and skip bad entries") {
  const std::string text = R"({"detectors": [{"name": "d", "file": "d.onnx"}],
    "pitch_models": [{"name": "a", "file": "a.onnx", "note": "n"}, {"name": 3, "file": "b.onnx"}, {"file": "c.onnx"}]})";
  const auto p = parse_pitch_presets(text);
  REQUIRE(p.size() == 1);
  REQUIRE(p[0].name == "a");
  REQUIRE(p[0].file == "a.onnx");
  REQUIRE(p[0].note == "n");
  REQUIRE(parse_pitch_presets(R"({"detectors": []})").empty());
  REQUIRE(parse_detector_presets(text).size() == 1);
}

TEST_CASE("rfdetr pitch decode takes the best query, stretches back and remaps ids") {
  // 2 queries, classes {superclass, pitch}, 32 slots per class, 8 values each.
  constexpr std::uint32_t Q = 2, C = 2, K = 32, D = 8;
  float logits[Q * C] = {5.f, -3.f, 9.f, 2.f};  // query 1 wins on class 1 despite class 0's 9
  static float kps[Q * C * K * D]{};
  for (float& v : kps) v = -10.f;  // not findable
  auto slot = [&](std::uint32_t q, std::uint32_t c, std::uint32_t k) { return kps + ((q * C + c) * K + k) * D; };
  float* a = slot(1, 1, 13);  // ifap slot 13 = centre circle L (landmark 30)
  a[0] = 0.25f;
  a[1] = 0.5f;
  a[2] = 2.f;
  float* b = slot(1, 1, 0);  // findable but off-frame: dropped
  b[0] = 1.2f;
  b[1] = 0.5f;
  b[2] = 2.f;
  float* c = slot(1, 1, 5);  // below keypoint_conf (sigmoid(-1) = 0.27)
  c[0] = 0.5f;
  c[1] = 0.5f;
  c[2] = -1.f;
  slot(0, 1, 7)[2] = 3.f;  // findable on the losing query
  const LetterboxParams lb = make_stretch(1920, 1080, 576);
  PitchKeypoint found[32];
  const std::uint32_t n = decode_pitch_rfdetr(logits, kps, Q, C, C, K, D, 0.25f, 0.4f, lb, kIfapToLandmark, found, 32);
  REQUIRE(n == 1);
  REQUIRE(found[0].id == 30);
  REQUIRE(std::abs(found[0].x - 480.f) < 0.05f);
  REQUIRE(std::abs(found[0].y - 540.f) < 0.05f);
  float low[Q * C] = {-9.f, -9.f, -9.f, -9.f};  // no pitch
  REQUIRE(decode_pitch_rfdetr(low, kps, Q, C, C, K, D, 0.25f, 0.4f, lb, kIfapToLandmark, found, 32) == 0);
  // rfdetr-trained export: a spare third logit column, never a keypoint class.
  float wide[Q * 3] = {5.f, -3.f, 20.f, 9.f, 2.f, 20.f};
  REQUIRE(decode_pitch_rfdetr(wide, kps, Q, C, 3, K, D, 0.25f, 0.4f, lb, kIfapToLandmark, found, 32) == 1);
  REQUIRE(found[0].id == 30);
}

TEST_CASE("ransac fits 5 landmarks only when asked to take fewer than 6") {
  // A known pitch -> image map; 5 box landmarks seen through it.
  const float Xs[5] = {-36.f, -36.f, -52.5f, -52.5f, -41.5f};
  const float Ys[5] = {20.16f, -20.16f, 20.16f, -20.16f, 0.f};
  float sx[5], sy[5];
  for (int i = 0; i < 5; ++i) {
    const float w = 0.0004f * Xs[i] + 1.f;
    sx[i] = (12.f * Xs[i] + 3.f * Ys[i] + 960.f) / w;
    sy[i] = (-1.f * Xs[i] - 9.f * Ys[i] + 540.f) / w;
  }
  Homography h;
  REQUIRE_FALSE(fit_homography_ransac(sx, sy, Xs, Ys, 5, 2.f, h));
  REQUIRE(fit_homography_ransac(sx, sy, Xs, Ys, 5, 2.f, h, 4));
  float X, Y;
  REQUIRE(apply_homography(h, sx[4], sy[4], X, Y));
  REQUIRE(std::abs(X + 41.5f) < 0.05f);
  REQUIRE(std::abs(Y) < 0.05f);
}

namespace {
// Main camera behind the near touchline, looking at (tx, ty) on the pitch.
CameraPose look_at(double cx, double cy, double cz, double tx, double ty, double f) {
  CameraPose p;
  p.C[0] = cx, p.C[1] = cy, p.C[2] = cz;
  double z[3] = {tx - cx, ty - cy, -cz};
  const double lz = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
  for (double& v : z) v /= lz;
  const double up[3] = {0, 0, 1};
  double x[3] = {z[1] * up[2] - z[2] * up[1], z[2] * up[0] - z[0] * up[2], z[0] * up[1] - z[1] * up[0]};
  const double lx = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
  for (double& v : x) v /= lx;
  const double y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
  for (int c = 0; c < 3; ++c) p.R[0 * 3 + c] = x[c], p.R[1 * 3 + c] = y[c], p.R[2 * 3 + c] = z[c];
  p.f = f;
  return p;
}

// Image point of a pitch point through an image -> pitch map.
bool to_image(const Homography& h, float X, float Y, float& x, float& y) {
  float inv[9];
  if (!invert3(h.h, inv)) return false;
  Homography g;
  for (int i = 0; i < 9; ++i) g.h[i] = inv[i];
  return apply_homography(g, X, Y, x, y);
}
}  // namespace

TEST_CASE("a camera pose survives homography and decomposition") {
  const CameraPose truth = look_at(-2.0, -75.0, 22.0, 0.0, 0.0, 1800.0);
  Homography h;
  REQUIRE(camera_homography(truth, 1920.f, 1080.f, h));
  float X, Y;
  REQUIRE(apply_homography(h, 960.f, 540.f, X, Y));
  REQUIRE(std::abs(X) < 0.01f);
  REQUIRE(std::abs(Y) < 0.01f);
  CameraPose back;
  REQUIRE(decompose_camera(h, 1920.f, 1080.f, back));
  REQUIRE(std::abs(back.f - 1800.0) < 1.0);
  REQUIRE(std::abs(back.C[0] + 2.0) < 0.05);
  REQUIRE(std::abs(back.C[1] + 75.0) < 0.05);
  REQUIRE(std::abs(back.C[2] - 22.0) < 0.05);
  REQUIRE(std::abs(back.roll_deg) < 0.1);
}

TEST_CASE("a camera is read back from a slightly wrong fit") {
  const CameraPose truth = look_at(3.0, -70.0, 20.0, -10.0, 5.0, 2200.0);
  Homography h;
  REQUIRE(camera_homography(truth, 1920.f, 1080.f, h));
  // 12 landmarks seen with a few pixels of error, refitted freely.
  const float X[12] = {-36, -36, -52.5f, -52.5f, -41.5f, 0, 0, 0, -47, -47, -9.15f, 9.15f};
  const float Y[12] = {20.16f, -20.16f, 34, 9.16f, 0, 34, 9.15f, -9.15f, 9.16f, -9.16f, 0, 0};
  const float jx[12] = {2, -3, 1, 0, -2, 3, -1, 2, -3, 1, 2, -2}, jy[12] = {-1, 2, -3, 2, 1, -2, 3, 0, 1, -3, 2, -1};
  float sx[12], sy[12];
  for (int i = 0; i < 12; ++i) {
    REQUIRE(to_image(h, X[i], Y[i], sx[i], sy[i]));
    sx[i] += jx[i], sy[i] += jy[i];
  }
  Homography noisy;
  REQUIRE(fit_homography(sx, sy, X, Y, 12, noisy));
  CameraPose back;
  REQUIRE(decompose_camera(noisy, 1920.f, 1080.f, back));
  const double d = std::hypot(back.C[0] - 3.0, back.C[1] + 70.0, back.C[2] - 20.0);
  REQUIRE(d < 2.0);
}

TEST_CASE("a known camera centre fits a tight goal view from 2 or 3 keypoints") {
  const double C[3] = {-2.0, -75.0, 22.0};
  const CameraPose view = look_at(C[0], C[1], C[2], -44.0, 6.0, 7000.0);  // zoomed on the left goal area
  Homography truth;
  REQUIRE(camera_homography(view, 1920.f, 1080.f, truth));
  // Goal-area corners and the penalty spot; the last id is wrong (the other end).
  const float dx[4] = {-47.f, -47.f, -41.5f, 41.5f};
  const float dy[4] = {9.16f, -9.16f, 0.f, 0.f};
  float sx[4], sy[4];
  for (int i = 0; i < 3; ++i) REQUIRE(to_image(truth, dx[i], dy[i], sx[i], sy[i]));
  sx[3] = sx[2] + 300.f, sy[3] = sy[2] - 120.f;
  for (const int n : {2, 3, 4}) {
    Homography h;
    int inl = 0;
    REQUIRE(fit_camera(C, 0.0, 3.f, 1920.f, 1080.f, sx, sy, dx, dy, n, 2.f, h, inl));
    REQUIRE(inl == (n == 4 ? 3 : n));
    float X, Y;
    REQUIRE(apply_homography(h, 400.f, 900.f, X, Y));
    float tX, tY;
    REQUIRE(apply_homography(truth, 400.f, 900.f, tX, tY));
    REQUIRE(std::hypot(X - tX, Y - tY) < 0.05f);
  }
  // A camera somewhere else does not fit these 3 points.
  const double off[3] = {-2.0, -55.0, 12.0};
  Homography h;
  int inl = 0;
  fit_camera(off, 0.0, 3.f, 1920.f, 1080.f, sx, sy, dx, dy, 3, 0.3f, h, inl);
  REQUIRE(inl < 3);
}

TEST_CASE("camera prior is the median of its samples") {
  CameraPrior prior;
  REQUIRE_FALSE(prior.ready());
  CameraPose p;
  for (const double y : {-75.0, -74.0, -200.0, -76.0}) {
    p.C[0] = 0.0, p.C[1] = y, p.C[2] = 20.0;
    prior.add(p);
  }
  REQUIRE(prior.ready());
  double C[3], roll;
  prior.get(C, roll);
  REQUIRE(C[1] >= -76.0);
  REQUIRE(C[1] <= -74.0);
}

TEST_CASE("every fit outcome has a name") {
  for (int i = 0; i < kFitRejectCount; ++i) REQUIRE(fit_reject_name(static_cast<FitReject>(i))[0] != 0);
  REQUIRE(std::strcmp(fit_reject_name(FitReject::Few), "few keypoints") == 0);
}

TEST_CASE("ifap keypoint order is a permutation of the landmarks") {
  bool seen[kPitchLandmarks]{};
  for (const std::uint8_t id : kIfapToLandmark) {
    REQUIRE(id < kPitchLandmarks);
    REQUIRE_FALSE(seen[id]);
    seen[id] = true;
  }
  float X, Y;
  pitch_landmark_m(kIfapToLandmark[18], X, Y);  // centre circle R
  REQUIRE(X > 9.f);
  REQUIRE(Y == 0.f);
}

TEST_CASE("tti row matches the scalar intercept time") {
  const float tx[8] = {-40, -20, -5, 0, 8, 15, 30, 48};
  const float ty[8] = {0, 4, -10, 20, -20, 6, 12, -8};
  float row[8];
  tti_row8(-10.f, 2.f, 3.f, -1.f, tx, ty, row);
  for (int i = 0; i < 8; ++i) {
    const float s = tti_seconds(-10.f, 2.f, 3.f, -1.f, tx[i], ty[i]);
    REQUIRE(std::abs(row[i] - s) < 0.02f);
  }
}

TEST_CASE("pitch control favours the nearer team") {
  PcPlayer players[2] = {};
  players[0] = {-20.f, 0.f, 0.f, 0.f, 0};
  players[1] = {20.f, 0.f, 0.f, 0.f, 1};
  float grid[kPcCells];
  const float territory = pitch_control(players, 2, 0.f, 0.f, false, grid);
  int i0 = 0, i1 = 0;
  float best0 = 1e9f, best1 = 1e9f;
  for (int i = 0; i < kPcNx; ++i) {
    const float d0 = std::abs(pc_cell_x(i) - -20.f);
    const float d1 = std::abs(pc_cell_x(i) - 20.f);
    if (d0 < best0) { best0 = d0; i0 = i; }
    if (d1 < best1) { best1 = d1; i1 = i; }
  }
  const int row = kPcNy / 2;
  REQUIRE(grid[row * kPcNx + i0] > 0.65f);
  REQUIRE(grid[row * kPcNx + i1] < 0.35f);
  REQUIRE(territory > 0.35f);
  REQUIRE(territory < 0.65f);
}

TEST_CASE("statsbomb frame is a pitch-control input") {
  const PitchPoint centre = statsbomb_to_internal(60.f, 40.f);
  REQUIRE(std::abs(centre.x) < 0.01f);
  REQUIRE(std::abs(centre.y) < 0.01f);
  PcPlayer players[10]{};
  for (int i = 0; i < 5; ++i) {
    const PitchPoint h = statsbomb_to_internal(90.f + static_cast<float>(i), 30.f + static_cast<float>(i) * 4.f);
    players[i] = {h.x, h.y, 0.f, 0.f, 0};
    const PitchPoint a = statsbomb_to_internal(20.f + static_cast<float>(i), 28.f + static_cast<float>(i) * 4.f);
    players[5 + i] = {a.x, a.y, 0.f, 0.f, 1};
  }
  float grid[kPcCells];
  const auto t0 = std::chrono::steady_clock::now();
  pitch_control(players, 10, 0.f, 0.f, false, grid);
  const PitchPoint home = statsbomb_to_internal(92.f, 40.f);
  const PitchPoint away = statsbomb_to_internal(22.f, 40.f);
  int ih = 0, ia = 0;
  float dh = 1e9f, da = 1e9f;
  for (int i = 0; i < kPcNx; ++i) {
    const float dxh = std::abs(pc_cell_x(i) - home.x);
    const float dxa = std::abs(pc_cell_x(i) - away.x);
    if (dxh < dh) { dh = dxh; ih = i; }
    if (dxa < da) { da = dxa; ia = i; }
  }
  const int mid = kPcNy / 2;
  REQUIRE(grid[mid * kPcNx + ih] > 0.65f);
  REQUIRE(grid[mid * kPcNx + ia] < 0.35f);
  PcPlayer crowd[22]{};
  for (int i = 0; i < 22; ++i) {
    crowd[i].x = -40.f + static_cast<float>(i) * 4.f;
    crowd[i].y = (i % 2 == 0) ? -15.f : 15.f;
    crowd[i].team = static_cast<std::uint8_t>(i < 11 ? 0 : 1);
  }
  pitch_control(crowd, 22, 0.f, 0.f, true, grid);
  const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  REQUIRE(ms < 100.0);
}

TEST_CASE("kits found from the players: two shirts plus a referee") {
  KitClusterer k;
  const Lab red{45.f, 60.f, 40.f}, blue{35.f, 10.f, -50.f}, ref{20.f, 0.f, 0.f};
  for (int i = 0; i < 300; ++i) {
    const float j = static_cast<float>(i % 7) - 3.f;  // shading spread
    k.add(i % 10 == 0 ? ref : (i % 2 ? Lab{red.L + j, red.a + j, red.b} : Lab{blue.L + j, blue.a, blue.b + j}));
  }
  Lab a, b;
  REQUIRE(k.solve(30.f, 0.2f, 160, a, b));
  const bool a_red = lab_dist(a, red) < lab_dist(a, blue);
  REQUIRE(lab_dist(a_red ? a : b, red) < 6.f);
  REQUIRE(lab_dist(a_red ? b : a, blue) < 6.f);
  REQUIRE(k.added == 0);
  // Refreshed clusters keep A on its kit.
  REQUIRE(kits_crossed(blue, red, red, blue));
  REQUIRE_FALSE(kits_crossed(red, blue, red, blue));
  // Too few samples, or two kits that look alike: no answer.
  KitClusterer few;
  for (int i = 0; i < 50; ++i) few.add(i % 2 ? red : blue);
  REQUIRE_FALSE(few.solve(30.f, 0.2f, 160, a, b));
  KitClusterer alike;
  for (int i = 0; i < 300; ++i) alike.add(i % 2 ? red : Lab{red.L + 8.f, red.a, red.b});
  REQUIRE_FALSE(alike.solve(30.f, 0.2f, 160, a, b));
}

TEST_CASE("shirt colour: sun and shade read as one kit, shaded grass is not shirt") {
  // 100x100: lit grass on the left half, the same grass at half the light on the right.
  const int W = 100, H = 100;
  std::vector<std::uint8_t> px(static_cast<std::size_t>(W * H * 4));
  auto put = [&](int x, int y, int r, int g, int b) {
    std::uint8_t* p = &px[static_cast<std::size_t>((y * W + x) * 4)];
    p[0] = static_cast<std::uint8_t>(b), p[1] = static_cast<std::uint8_t>(g), p[2] = static_cast<std::uint8_t>(r), p[3] = 255;
  };
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x) x < 50 ? put(x, y, 60, 140, 50) : put(x, y, 30, 70, 25);
  // The same red kit on a player in each half; the shaded torso has grass showing beside it.
  for (int y = 10; y < 28; ++y)
    for (int x = 14; x < 26; ++x) put(x, y, 200, 30, 30);
  for (int y = 10; y < 28; ++y)
    for (int x = 64; x < 76; ++x) put(x, y, 100, 15, 15);
  ShirtSample lit, shade;
  REQUIRE(torso_sample(px.data(), W * 4, W, H, 10.f, 10.f, 20.f, 40.f, lit, 8, 40, 8));
  REQUIRE(torso_sample(px.data(), W * 4, W, H, 60.f, 10.f, 20.f, 40.f, shade, 8, 40, 8));
  // Dark grass in the box is skipped: only the kit is in the mean.
  REQUIRE(std::fabs(shade.r - 100.f) < 1.f);
  REQUIRE(std::fabs(shade.g - 15.f) < 1.f);
  REQUIRE(lit.grass_luma > 1.8f * shade.grass_luma);
  // Unscaled the two are far apart; scaled by their grass, one colour.
  REQUIRE(lab_dist(shirt_lab(lit), shirt_lab(shade)) > 20.f);
  const float ref = lit.grass_luma;
  REQUIRE(lab_dist(shirt_lab(lit, light_gain(ref, lit.grass_luma)),
                   shirt_lab(shade, light_gain(ref, shade.grass_luma))) < 3.f);
  // No grass read: no change. Gains are held in range.
  REQUIRE(light_gain(ref, -1.f) == 1.f);
  REQUIRE(light_gain(100.f, 10.f) == 2.5f);
  // Grass test: lit and shaded grass yes; black, white and yellow no.
  REQUIRE(grass_like(60, 140, 50, 8, 40));
  REQUIRE(grass_like(15, 35, 12, 8, 40));
  REQUIRE_FALSE(grass_like(10, 14, 9, 8, 40));
  REQUIRE_FALSE(grass_like(230, 235, 230, 8, 40));
  REQUIRE_FALSE(grass_like(230, 220, 40, 8, 40));
}

TEST_CASE("kits found from the players: a grass-coloured cluster gives way") {
  // Red and white kits; grass-tinted samples a little more numerous than the white kit.
  const Lab red{45.f, 60.f, 40.f}, white{90.f, 0.f, 2.f}, grassy{45.f, -30.f, 30.f};
  KitClusterer k;
  for (int i = 0; i < 300; ++i) {
    const int m = i % 20;
    k.add(m < 9 ? red : m < 14 ? white : grassy);  // 45%, 25%, 30%
  }
  Lab a, b;
  REQUIRE(k.solve(30.f, 0.2f, 160, a, b));  // without the bias, grass is a "kit"
  REQUIRE((lab_dist(a, grassy) < 5.f || lab_dist(b, grassy) < 5.f));
  k.added = 0;
  REQUIRE(k.solve(30.f, 0.2f, 160, a, b, true));
  REQUIRE((lab_dist(a, red) < 5.f || lab_dist(b, red) < 5.f));
  REQUIRE((lab_dist(a, white) < 5.f || lab_dist(b, white) < 5.f));
}

TEST_CASE("team stats swap with the teams") {
  TeamStats s;
  s.passes[0] = 7;
  s.xg[1] = 0.4f;
  s.swap();
  REQUIRE(s.passes[1] == 7);
  REQUIRE(s.passes[0] == 0);
  REQUIRE(s.xg[0] == 0.4f);
}

TEST_CASE("team colour follows the seed and survives a gap") {
  const Lab red = rgb_to_lab(180, 30, 30);
  const Lab blue = rgb_to_lab(30, 60, 180);
  REQUIRE(nearest_team(rgb_to_lab(170, 40, 40), red, true, blue, true) == 1);
  REQUIRE(nearest_team(rgb_to_lab(40, 70, 190), red, true, blue, true) == 2);
  LostLabel lost[1] = {{10.f, 2.f, red, 1, 1000}};
  REQUIRE(inherit_team(lost, 1, 12.f, 3.f, red, 1500) == 1);
  REQUIRE(inherit_team(lost, 1, 40.f, 3.f, red, 1500) == 0);
  REQUIRE(inherit_team(lost, 1, 12.f, 3.f, blue, 1500) == 0);
}

TEST_CASE("a keeper's team comes from the goal it guards") {
  // Team 1 attacks +x: its keeper is at -x.
  REQUIRE(keeper_team(-48.f, 1) == 1);
  REQUIRE(keeper_team(48.f, 1) == 2);
  REQUIRE(keeper_team(-48.f, -1) == 2);
  REQUIRE(keeper_team(48.f, -1) == 1);
  REQUIRE(keeper_team(-25.f, 1) == 1);  // a sweeper keeper off his line
  REQUIRE(keeper_team(5.f, 1) == 0);    // no keeper stands near halfway
  // A player box: third colour, deepest, inside the box.
  REQUIRE(looks_like_keeper(-49.f, 3.f, 30.f, 45.f, true));
  REQUIRE_FALSE(looks_like_keeper(-49.f, 3.f, 30.f, 45.f, false));  // someone deeper
  REQUIRE_FALSE(looks_like_keeper(-49.f, 3.f, 8.f, 45.f, true));    // wears a team kit
  REQUIRE_FALSE(looks_like_keeper(-30.f, 3.f, 30.f, 45.f, true));   // outside the area
  REQUIRE_FALSE(looks_like_keeper(-49.f, 28.f, 30.f, 45.f, true));  // out wide
}

TEST_CASE("possession closes a spell and spadl uses the spec columns") {
  Possession s;
  const PossOut start = step_possession(s, true, 0.f, 0.f, 4, 1, 1.f, 1.5f, 1000000000LL, 0);
  REQUIRE_FALSE(start.emitted);
  REQUIRE(s.held);
  const PossOut next = step_possession(s, true, 10.f, 0.f, 9, 2, 0.4f, 1.5f, 2000000000LL, 0);
  REQUIRE(next.emitted);
  REQUIRE(next.event.team == 1);
  REQUIRE(next.event.track == 4);
  REQUIRE(s.track == 9);
  Possession far;
  const PossOut none = step_possession(far, true, 0.f, 0.f, 4, 1, 5.f, 1.5f, 0, 0);
  REQUIRE_FALSE(none.emitted);
  REQUIRE_FALSE(far.held);
  char row[256];
  Event e = next.event;
  e.id = 1;
  e.match_ms_end = 2000;
  format_spadl_row(row, 256, e, 1);
  REQUIRE(std::strstr(kSpadlHeader, "type_id") != nullptr);
  REQUIRE(std::strstr(row, ",21,1,0") != nullptr);
  REQUIRE(std::strstr(row, "52.50,34.00") != nullptr);
}

namespace {

// Pitch metres -> 1920x1080 image, a broadcast-like perspective.
constexpr float kP[9] = {12.f, 0.f, 960.f, 0.f, -12.f, 540.f, 0.0005f, 0.004f, 1.f};

void project(const float* P, float X, float Y, float& x, float& y) {
  const float w = P[6] * X + P[7] * Y + P[8];
  x = (P[0] * X + P[1] * Y + P[2]) / w;
  y = (P[3] * X + P[4] * Y + P[5]) / w;
}

// Landmarks visible under P, as keypoint pairs.
int visible_landmarks(const float* P, float* sx, float* sy, float* dx, float* dy) {
  int n = 0;
  for (int i = 0; i < kPitchLandmarks; ++i) {
    float X, Y, x, y;
    pitch_landmark_m(i, X, Y);
    project(P, X, Y, x, y);
    if (x < 0 || y < 0 || x >= 1920 || y >= 1080) continue;
    sx[n] = x;
    sy[n] = y;
    dx[n] = X;
    dy[n] = Y;
    ++n;
  }
  return n;
}

}  // namespace

TEST_CASE("synthetic homography round-trips all 32 landmarks within 1 cm") {
  float sx[32], sy[32], dx[32], dy[32];
  for (int i = 0; i < kPitchLandmarks; ++i) {
    pitch_landmark_m(i, dx[i], dy[i]);
    project(kP, dx[i], dy[i], sx[i], sy[i]);
  }
  Homography H;
  REQUIRE(fit_homography(sx, sy, dx, dy, kPitchLandmarks, H));
  Homography inv;
  REQUIRE(invert3(H.h, inv.h));
  for (int i = 0; i < kPitchLandmarks; ++i) {
    float X, Y, x, y;
    REQUIRE(apply_homography(H, sx[i], sy[i], X, Y));
    REQUIRE(std::hypot(X - dx[i], Y - dy[i]) < 0.01f);
    REQUIRE(apply_homography(inv, dx[i], dy[i], x, y));
    REQUIRE(std::hypot(x - sx[i], y - sy[i]) < 0.1f);
  }
}

TEST_CASE("landmarks are real pitch markings") {
  float x, y;
  pitch_landmark_m(9, x, y);  // left penalty-area corner, top
  REQUIRE(std::abs(x - -36.f) < 1e-4f);
  REQUIRE(std::abs(y - 20.16f) < 1e-4f);
  pitch_landmark_m(21, x, y);  // right penalty spot
  REQUIRE(std::abs(x - 41.5f) < 1e-4f);
  pitch_landmark_m(31, x, y);
  REQUIRE(std::abs(x - 9.15f) < 1e-4f);
}

TEST_CASE("projection guard rejects points above the horizon") {
  Homography H;
  const float h[9] = {1, 0, 0, 0, 1, 0, 0, -0.01f, 1};
  for (int i = 0; i < 9; ++i) H.h[i] = h[i];
  float X, Y;
  REQUIRE(apply_homography(H, 10.f, 50.f, X, Y));
  REQUIRE_FALSE(apply_homography(H, 10.f, 100.f, X, Y));
  REQUIRE_FALSE(apply_homography(H, 10.f, 200.f, X, Y));
  REQUIRE(on_pitch(55.f, 0.f, 3.f));
  REQUIRE_FALSE(on_pitch(56.f, 0.f, 3.f));
}

TEST_CASE("pitch calib validates, holds jumps and smooths fits") {
  float sx[32], sy[32], dx[32], dy[32];
  const int n = visible_landmarks(kP, sx, sy, dx, dy);
  REQUIRE(n >= 8);
  Homography fit;
  REQUIRE(fit_homography_ransac(sx, sy, dx, dy, n, 2.f, fit));
  PitchCalibParams p;
  PitchCalib c;
  const float head = 200.f;

  Homography bad = fit;
  bad.rms_m = 2.f;
  REQUIRE(c.offer(bad, sx, sy, dx, dy, n, 1920, 1080, head, p) == FitReject::Rms);
  REQUIRE_FALSE(c.valid());
  REQUIRE(c.offer(fit, sx, sy, dx, dy, n, 1920, 1080, head, p) == FitReject::None);
  REQUIRE(c.valid());

  // Mirrored ids flip the determinant.
  float mx[32];
  for (int i = 0; i < n; ++i) mx[i] = -dx[i];
  Homography mirror;
  REQUIRE(fit_homography(sx, sy, mx, dy, n, mirror));
  REQUIRE(c.offer(mirror, sx, sy, mx, dy, n, 1920, 1080, head, p) == FitReject::Orient);

  // All inliers in one quadrant.
  float qx[6], qy[6], qX[6], qY[6];
  for (int i = 0; i < 6; ++i) {
    qx[i] = 100.f + 120.f * i;
    qy[i] = 300.f + 30.f * (i % 3);
    apply_homography(fit, qx[i], qy[i], qX[i], qY[i]);
  }
  REQUIRE(c.offer(fit, qx, qy, qX, qY, 6, 1920, 1080, head, p) == FitReject::Spread);

  // A 1 m shift is blended by `smooth`.
  float X0, Y0, X1, Y1;
  apply_homography(c.current(), 960.f, 800.f, X0, Y0);
  float sdx[32];
  for (int i = 0; i < n; ++i) sdx[i] = dx[i] + 1.f;
  Homography near_fit;
  REQUIRE(fit_homography(sx, sy, sdx, dy, n, near_fit));
  REQUIRE(c.offer(near_fit, sx, sy, sdx, dy, n, 1920, 1080, head, p) == FitReject::None);
  apply_homography(c.current(), 960.f, 800.f, X1, Y1);
  REQUIRE(std::abs(X1 - X0 - p.smooth) < 0.02f);
  REQUIRE(std::abs(Y1 - Y0) < 0.02f);

  // A 6 m jump waits for a second fit that agrees.
  apply_homography(c.current(), 960.f, 800.f, X0, Y0);
  for (int i = 0; i < n; ++i) sdx[i] = dx[i] + 6.f;
  Homography far_fit;
  REQUIRE(fit_homography(sx, sy, sdx, dy, n, far_fit));
  float Xf, Yf;
  apply_homography(far_fit, 960.f, 800.f, Xf, Yf);
  REQUIRE(c.offer(far_fit, sx, sy, sdx, dy, n, 1920, 1080, head, p) == FitReject::Jump);
  apply_homography(c.current(), 960.f, 800.f, X1, Y1);
  REQUIRE(std::abs(X1 - X0) < 0.01f);
  REQUIRE(c.offer(far_fit, sx, sy, sdx, dy, n, 1920, 1080, head, p) == FitReject::None);
  apply_homography(c.current(), 960.f, 800.f, X1, Y1);
  REQUIRE(std::abs(X1 - Xf) < 0.01f);

  // Camera pans 10 px right: the same pitch point is 10 px further right.
  const float G[9] = {1, 0, 10, 0, 1, 0, 0, 0, 1};
  apply_homography(c.current(), 960.f, 800.f, X0, Y0);
  c.predict(G, true, p);
  apply_homography(c.current(), 970.f, 800.f, X1, Y1);
  REQUIRE(std::abs(X1 - X0) < 0.01f);
  REQUIRE(std::abs(Y1 - Y0) < 0.01f);

  // Holdover cap, manual has none, a cut ends both.
  const float I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  for (int i = 1; i < p.holdover; ++i) c.predict(I, true, p);
  REQUIRE(c.valid());
  c.predict(I, true, p);
  REQUIRE_FALSE(c.valid());
  c.set_manual(fit);
  for (int i = 0; i < 2 * p.holdover; ++i) c.predict(I, true, p);
  REQUIRE(c.valid());
  c.predict(I, false, p);
  REQUIRE_FALSE(c.valid());
}

TEST_CASE("pitch calib takes a jump the picture backs and drops a fit at a missed cut") {
  float sx[32], sy[32], dx[32], dy[32];
  const int n = visible_landmarks(kP, sx, sy, dx, dy);
  Homography fit, far_fit;
  REQUIRE(fit_homography(sx, sy, dx, dy, n, fit));
  float sdx[32];
  for (int i = 0; i < n; ++i) sdx[i] = dx[i] + 6.f;
  REQUIRE(fit_homography(sx, sy, sdx, dy, n, far_fit));
  PitchCalibParams p;
  PitchCalib c;
  REQUIRE(c.offer(fit, sx, sy, dx, dy, n, 1920, 1080, 200.f, p) == FitReject::None);
  REQUIRE(c.offer(far_fit, sx, sy, sdx, dy, n, 1920, 1080, 200.f, p) == FitReject::Jump);
  c.take(far_fit);
  float X0, Y0, Xf, Yf;
  apply_homography(c.current(), 960.f, 800.f, X0, Y0);
  apply_homography(far_fit, 960.f, 800.f, Xf, Yf);
  REQUIRE(std::abs(X0 - Xf) < 0.01f);
  REQUIRE(c.age() == 0);
  // The held fit is gone: the next far fit is held again, not matched to it.
  REQUIRE(c.offer(fit, sx, sy, dx, dy, n, 1920, 1080, 200.f, p) == FitReject::Jump);

  c.drop();
  REQUIRE_FALSE(c.valid());
  // No fit to jump from: the next one is taken at once.
  REQUIRE(c.offer(fit, sx, sy, dx, dy, n, 1920, 1080, 200.f, p) == FitReject::None);
  // Manual calibration ignores both.
  c.set_manual(fit);
  c.drop();
  c.take(far_fit);
  REQUIRE(c.valid());
  REQUIRE(c.manual());
  apply_homography(c.current(), 960.f, 800.f, X0, Y0);
  apply_homography(fit, 960.f, 800.f, Xf, Yf);
  REQUIRE(std::abs(X0 - Xf) < 0.01f);
}

namespace {

std::uint8_t grass_g(float x, float y) {
  const float v = 110.f + 25.f * std::sin(x / 53.f) + 20.f * std::sin(y / 41.f + x / 97.f) +
                  15.f * std::sin((x - y) / 131.f);
  return static_cast<std::uint8_t>(v);
}

// grass_g moved so a point p lands at s * (p - c) + c + d.
void grass_frame(std::vector<std::uint8_t>& px, float s, float dx, float dy) {
  const float cx = 960.f, cy = 540.f;
  for (int y = 0; y < 1080; ++y) {
    for (int x = 0; x < 1920; ++x) {
      const std::uint8_t g = grass_g(cx + (x - cx - dx) / s, cy + (y - cy - dy) / s);
      std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * 1920 + x) * 4;
      p[0] = static_cast<std::uint8_t>(g * 0.35f);
      p[1] = g;
      p[2] = static_cast<std::uint8_t>(g * 0.45f);
      p[3] = 255;
    }
  }
}

}  // namespace

TEST_CASE("image gmc recovers pan and zoom") {
  std::vector<std::uint8_t> a(1920u * 1080u * 4u), b(a.size());
  grass_frame(a, 1.f, 0.f, 0.f);
  grass_frame(b, 1.01f, 37.f, -18.f);
  static GmcImage ga, gb;
  gmc_reduce_bgra(a.data(), 1920, 1080, 1920 * 4, ga);
  gmc_reduce_bgra(b.data(), 1920, 1080, 1920 * 4, gb);
  const GmcMotion m = estimate_gmc(ga, gb);
  REQUIRE(m.ok);
  REQUIRE(std::abs(m.tx - 37.f) < 4.f);
  REQUIRE(std::abs(m.ty - -18.f) < 4.f);
  REQUIRE(std::abs(m.s - 1.01f) < 0.004f);

  const GmcMotion still = estimate_gmc(ga, ga);
  REQUIRE(still.ok);
  REQUIRE(std::abs(still.tx) < 1.f);
  REQUIRE(std::abs(still.ty) < 1.f);

  std::fill(b.begin(), b.end(), std::uint8_t{90});  // grey: no grass, a cut to the crowd
  gmc_reduce_bgra(b.data(), 1920, 1080, 1920 * 4, gb);
  REQUIRE_FALSE(estimate_gmc(ga, gb).ok);
}

namespace {

// Distance in metres from a pitch point to the nearest marking line_fit models.
float mark_distance(float X, float Y) {
  float best = 1e9f;
  for (const auto& s : detail::kMarkSegs) {
    const float dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    float t = ((X - s.x0) * dx + (Y - s.y0) * dy) / (dx * dx + dy * dy);
    t = t < 0.f ? 0.f : t > 1.f ? 1.f : t;
    best = std::fmin(best, std::hypot(X - s.x0 - t * dx, Y - s.y0 - t * dy));
  }
  best = std::fmin(best, std::fabs(std::hypot(X, Y) - 9.15f));
  for (const float cx : {-41.5f, 41.5f}) {
    if (std::fabs(X) < 36.f) best = std::fmin(best, std::fabs(std::hypot(X - cx, Y) - 9.15f));
  }
  return best;
}

// Broadcast-like frame: grass with mowing stripes, 12 cm white lines through H.
void painted_frame(std::vector<std::uint8_t>& px, const Homography& H) {
  for (int y = 0; y < 1080; ++y) {
    for (int x = 0; x < 1920; ++x) {
      float X, Y;
      std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * 1920 + x) * 4;
      const bool on = apply_homography(H, x + 0.5f, y + 0.5f, X, Y);
      const int stripe = on && (static_cast<int>(std::floor(X / 5.5f)) & 1) ? 12 : 0;
      p[0] = static_cast<std::uint8_t>(40 + stripe / 2);
      p[1] = static_cast<std::uint8_t>(120 + stripe);
      p[2] = static_cast<std::uint8_t>(50 + stripe / 2);
      p[3] = 255;
      if (on && mark_distance(X, Y) < 0.06f) {
        p[0] = 220;
        p[1] = 225;
        p[2] = 220;
      }
    }
  }
}

}  // namespace

TEST_CASE("line fit scores, rejects and snaps to painted lines") {
  // A camera on a third of the pitch: around the right penalty area.
  constexpr float kQ[9] = {30.f, 0.f, -360.f, 0.f, -26.f, 560.f, 0.0002f, 0.006f, 1.f};
  float sx[32], sy[32], dx[32], dy[32];
  int n = 0;
  for (int i = 0; i < kPitchLandmarks; ++i) {
    pitch_landmark_m(i, dx[n], dy[n]);
    project(kQ, dx[n], dy[n], sx[n], sy[n]);
    ++n;
  }
  Homography truth;
  REQUIRE(fit_homography(sx, sy, dx, dy, n, truth));
  std::vector<std::uint8_t> px(1920u * 1080u * 4u);
  painted_frame(px, truth);
  LineFitParams p;

  const LineFitStats good = line_support(px.data(), 1920, 1080, 1920 * 4, truth, p);
  REQUIRE(good.in_view > 40);
  REQUIRE(good.support > 0.8f);
  REQUIRE(good.constrained);

  // A fit 6 m and 4 m off: the shape is right, but nothing lies under it.
  float ox[32], oy[32];
  for (int i = 0; i < n; ++i) {
    ox[i] = dx[i] + 6.f;
    oy[i] = dy[i] + 4.f;
  }
  Homography wrong;
  REQUIRE(fit_homography(sx, sy, ox, oy, n, wrong));
  REQUIRE(line_support(px.data(), 1920, 1080, 1920 * 4, wrong, p).support < p.min_support);

  // The prediction drifted (a 9 px pan and a 1% zoom the motion step missed):
  // the line refit pulls it back within 15 cm across the visible area.
  const float G[9] = {1.01f, 0.f, 9.f - 0.01f * 960.f, 0.f, 1.01f, -0.01f * 540.f, 0.f, 0.f, 1.f};
  float Gi[9], drift[9];
  REQUIRE(invert3(G, Gi));
  detail::mul3(truth.h, Gi, drift);
  Homography pred = truth;
  for (int i = 0; i < 9; ++i) pred.h[i] = drift[i];
  Homography refined;
  LineFitStats st;
  REQUIRE(line_refine(px.data(), 1920, 1080, 1920 * 4, pred, p, refined, st));
  REQUIRE(st.support > 0.8f);
  float worst_pred = 0.f, worst = 0.f;
  for (const float y : {500.f, 800.f, 1050.f}) {
    for (const float x : {100.f, 960.f, 1800.f}) {
      float tX, tY, pX, pY, rX, rY;
      if (!apply_homography(truth, x, y, tX, tY)) continue;
      apply_homography(pred, x, y, pX, pY);
      apply_homography(refined, x, y, rX, rY);
      worst_pred = std::fmax(worst_pred, std::hypot(pX - tX, pY - tY));
      worst = std::fmax(worst, std::hypot(rX - tX, rY - tY));
    }
  }
  REQUIRE(worst_pred > 0.5f);
  REQUIRE(worst < 0.15f);

  // A plain grass frame: nothing to match, no refit.
  painted_frame(px, Homography{});
  REQUIRE_FALSE(line_refine(px.data(), 1920, 1080, 1920 * 4, truth, p, refined, st));
}

TEST_CASE("config profile round-trips byte for byte") {
  Config c{};
  c.version = 77;
  c.conf_player = 0.4123f;
  c.h_smooth = 0.123456789f;
  c.line_min_support = 0.5f;
  c.h_holdover = 123;
  c.green_margin = 11;
  c.layers = 0xdeadbeefu;
  c.attack_dir = 0;
  c.minimap_dead_mode = 1;
  Config back{};
  REQUIRE(config_from_json(config_to_json(c), back));
  REQUIRE(std::memcmp(&c, &back, sizeof(Config)) == 0);

  // Out-of-range values clamp; unknown keys and bad JSON do not break a load.
  REQUIRE(config_from_json(R"({"conf_player": 9, "nope": 1})", back));
  REQUIRE(back.conf_player == 0.95f);
  REQUIRE(back.h_smooth == Config{}.h_smooth);
  REQUIRE_FALSE(config_from_json("{not json", back));

  Config r = c;
  cfg_reset_group(r, CfgGroup::Pitch);
  REQUIRE(r.h_smooth == Config{}.h_smooth);
  REQUIRE(r.conf_player == c.conf_player);

  // Every visible field's default sits inside its slider range.
  const Config d{};
  for (const CfgField& f : kConfigFields) {
    if (f.group == CfgGroup::Hidden) continue;
    const double v = cfg_get(d, f);
    INFO(f.key);
    REQUIRE(v >= f.lo);
    REQUIRE(v <= f.hi);
    REQUIRE(f.hint);
    REQUIRE(std::strlen(f.hint) > 10);  // every slider explains itself on hover
  }
}

TEST_CASE("play gate: short pan ignored, close-up enters, return needs all-clear") {
  constexpr std::int64_t ms = 1000000;
  const std::uint8_t all = kSigAngle | kSigSize | kSigScene;
  PlayGate g;
  std::int64_t t = 0;
  auto run = [&](int dur_ms, std::uint8_t dead) {
    for (int k = 0; k < dur_ms; k += 40) {
      g.update(t, all, dead, 400, 700);
      t += 40 * ms;
    }
  };
  run(1000, 0);
  REQUIRE(g.state() == PlayState::InPlay);
  run(240, kSigAngle);  // a quick pan tilts the view for a moment
  run(400, 0);
  REQUIRE(g.state() == PlayState::InPlay);
  run(480, kSigSize);  // a close-up
  REQUIRE(g.state() == PlayState::Dead);
  REQUIRE(g.reasons() == kSigSize);
  run(400, 0);
  run(120, kSigScene);  // one signal back before 700 ms of all-clear
  run(400, 0);
  REQUIRE(g.state() == PlayState::Dead);
  run(400, 0);
  REQUIRE(g.state() == PlayState::InPlay);
  // A signal that is not available cannot hold the ball dead.
  for (int k = 0; k < 30; ++k, t += 40 * ms) g.update(t, kSigScene, kSigBallOff, 400, 700);
  REQUIRE(g.state() == PlayState::InPlay);
}

TEST_CASE("view angle: side-on is small, end-on is large, reverse is over 90") {
  float sx[32], sy[32], dx[32], dy[32];
  for (int i = 0; i < kPitchLandmarks; ++i) {
    pitch_landmark_m(i, dx[i], dy[i]);
    project(kP, dx[i], dy[i], sx[i], sy[i]);
  }
  Homography side;
  REQUIRE(fit_homography(sx, sy, dx, dy, kPitchLandmarks, side));
  float deg = 0;
  REQUIRE(view_angle_deg(side, 1920, 1080, deg));
  REQUIRE(deg < 15.f);
  // Behind the goal: pitch x runs up the image.
  const float E[9] = {0.f, 12.f, 960.f, -12.f, 0.f, 540.f, 0.004f, 0.f, 1.f};
  for (int i = 0; i < kPitchLandmarks; ++i) project(E, dx[i], dy[i], sx[i], sy[i]);
  Homography end;
  REQUIRE(fit_homography(sx, sy, dx, dy, kPitchLandmarks, end));
  REQUIRE(view_angle_deg(end, 1920, 1080, deg));
  REQUIRE(deg > 60.f);
  // Reverse angle: pitch x runs right to left.
  const float R[9] = {-12.f, 0.f, 960.f, 0.f, 12.f, 540.f, -0.0005f, -0.004f, 1.f};
  for (int i = 0; i < kPitchLandmarks; ++i) project(R, dx[i], dy[i], sx[i], sy[i]);
  Homography rev;
  REQUIRE(fit_homography(sx, sy, dx, dy, kPitchLandmarks, rev));
  REQUIRE(view_angle_deg(rev, 1920, 1080, deg));
  REQUIRE(deg > 90.f);
}

TEST_CASE("dead-ball records export as type 22") {
  Event e{};
  e.type = EventType::DeadBall;
  e.match_ms_end = 5000;
  char row[256];
  format_spadl_row(row, 256, e, 1);
  REQUIRE(std::strstr(row, ",22,1,0") != nullptr);
}

TEST_CASE("scorebug text parses codes, score and clock") {
  ScorebugRead r;
  REQUIRE(parse_scorebug("ARS 1 - 0 EVE", r));
  REQUIRE(std::string(r.home) == "ARS");
  REQUIRE(std::string(r.away) == "EVE");
  REQUIRE(r.home_score == 1);
  REQUIRE(r.away_score == 0);
  REQUIRE(r.clock_ms == -1);
  REQUIRE(parse_scorebug("23:41 MCI 2\xE2\x80\x93" "1 LIV", r));  // en dash
  REQUIRE(std::string(r.home) == "MCI");
  REQUIRE(r.away_score == 1);
  REQUIRE(r.clock_ms == (23 * 60 + 41) * 1000);
  REQUIRE(parse_scorebug("BHA1 0NFO 90:00", r));
  REQUIRE(std::string(r.away) == "NFO");
  REQUIRE(r.clock_ms == 90 * 60000);
  REQUIRE_FALSE(parse_scorebug("Premier League", r));
  REQUIRE_FALSE(parse_scorebug("ARS 1", r));

  ScorebugVote v;
  REQUIRE(parse_scorebug("ARS 1 0 EVE", r));
  REQUIRE_FALSE(v.add(r));
  REQUIRE_FALSE(v.add(r));
  REQUIRE(v.add(r));
  REQUIRE(parse_scorebug("ARS 1 0 EUE", r));  // a misread restarts the count
  REQUIRE_FALSE(v.add(r));
}

TEST_CASE("scorebug roi finder locks on a static graphic over a moving picture") {
  const int W = 1280, H = 720;
  std::vector<std::uint8_t> px(static_cast<std::size_t>(W) * H * 4);
  static ScorebugRoiFinder f;
  f.reset();
  for (int k = 0; k < 40; ++k) {
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x) {
        std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * W + x) * 4;
        // Panning crowd/pitch texture.
        const std::uint8_t v = static_cast<std::uint8_t>(((x + 7 * k) * 13 + y * 7) % 200);
        p[0] = p[1] = p[2] = v;
        // Scorebug: dark box with white text-like stripes at (64..320, 32..64).
        if (x >= 64 && x < 320 && y >= 32 && y < 64) {
          const bool glyph = ((x / 3) % 4 == 0) && y > 38 && y < 58;
          p[0] = p[1] = p[2] = glyph ? 240 : 20;
        }
      }
    f.add(px.data(), W, H, W * 4, 30, 0.2f, 12.f);
  }
  REQUIRE(f.done());
  const int* r = f.roi();
  REQUIRE(r[0] <= 64);
  REQUIRE(r[1] <= 32);
  REQUIRE(r[0] + r[2] >= 320);
  REQUIRE(r[1] + r[3] >= 64);
  REQUIRE(r[2] <= 320);
}

TEST_CASE("espn responses fill MatchInfo") {
  const std::string teams = R"({"sports":[{"leagues":[{"teams":[
    {"team":{"id":"363","abbreviation":"CHE","displayName":"Chelsea"}},
    {"team":{"id":"366","abbreviation":"SUN","displayName":"Sunderland"}}]}]}]})";
  const auto list = espn::parse_teams(teams);
  REQUIRE(list.size() == 2);
  REQUIRE(list[0].id == 363);
  REQUIRE(list[1].code == "SUN");

  const std::string sb = R"({"events":[{"id":"1","competitions":[{"competitors":[
      {"homeAway":"home","team":{"id":"1"}},{"homeAway":"away","team":{"id":"2"}}]}]},
    {"id":"740685","competitions":[{"competitors":[
      {"homeAway":"away","form":"DDLWL","team":{"id":"366","abbreviation":"SUN","displayName":"Sunderland","color":"EB172B","alternateColor":"FFB6C1"}},
      {"homeAway":"home","form":"DWWLD","team":{"id":"363","abbreviation":"CHE","displayName":"Chelsea","color":"144992"}}]}]}]})";
  MatchInfo m{};
  REQUIRE(espn::parse_scoreboard(sb, 366, 363, m));
  REQUIRE(m.event_id == 740685);
  REQUIRE(std::string(m.team[0].code) == "CHE");
  REQUIRE(std::string(m.team[1].form) == "DDLWL");
  REQUIRE(m.team[0].color == 0x144992u);
  REQUIRE(m.team[1].alt_color == 0xFFB6C1u);
  REQUIRE_FALSE(espn::parse_scoreboard(sb, 363, 999, m));

  const std::string sum = R"({"rosters":[{"homeAway":"home","formation":"4-2-3-1","roster":[
      {"starter":true,"jersey":"1","athlete":{"displayName":"Robert Sanchez"},"position":{"abbreviation":"G"}},
      {"starter":false,"jersey":"12","athlete":{"displayName":"Sub Keeper"},"position":{"abbreviation":"G"}}]}],
    "boxscore":{"teams":[{"team":{"id":"363"},"statistics":[
      {"name":"possessionPct","displayValue":"68.4"},{"name":"totalPasses","displayValue":"629"},
      {"name":"accuratePasses","displayValue":"567"},{"name":"totalShots","displayValue":"16"}]}]}})";
  REQUIRE(espn::parse_summary(sum, m));
  REQUIRE(m.lineup_ok == 1);
  REQUIRE(std::string(m.team[0].formation) == "4-2-3-1");
  REQUIRE(m.team[0].n == 2);
  REQUIRE(m.team[0].squad[0].jersey == 1);
  REQUIRE(m.team[0].squad[1].starter == 0);
  REQUIRE(m.team[0].post.passes == 629);
  REQUIRE(std::abs(m.team[0].post.possession_pct - 68.4f) < 0.01f);

  const std::string roster = R"({"athletes":[
      {"displayName":"Robert Sanchez","jersey":"1","injuries":[],"status":{"type":"active"},
       "statistics":{"splits":{"categories":[{"stats":[{"abbreviation":"APP","value":6.0}]},
                                             {"stats":[{"abbreviation":"G","value":0.0},{"abbreviation":"A","value":1.0}]}]}}},
      {"displayName":"Not In Lineup","jersey":"9","injuries":[{"status":"Out"}]}]})";
  REQUIRE(espn::parse_roster(roster, m.team[0]));
  REQUIRE(m.team[0].squad[0].apps == 6);
  REQUIRE(m.team[0].squad[0].assists == 1);
  REQUIRE(m.team[0].squad[0].starter == 1);  // lineup flags kept
  REQUIRE(m.team[0].n == 2);                 // lineup out: no extra entries

  TeamInfo pre{};  // before lineups: the roster becomes the squad
  REQUIRE(espn::parse_roster(roster, pre));
  REQUIRE(pre.n == 2);
  REQUIRE(pre.squad[1].out == 1);
  REQUIRE_FALSE(espn::parse_summary("{bad", m));
}

namespace {
// Feeds a ball path to the detector at 25 fps. holder(t) gives the holder.
struct Sim {
  EventDetector d;
  EventParams p;
  Event log[64];
  int n = 0;
  float t = 0.f;
  float team_m[2] = {99.f, 99.f};  // each team's nearest player to the ball
  void frame(float bx, float by, std::uint16_t holder, std::uint8_t team, float nearest = 0.5f) {
    EventFrame f;
    f.t_s = t;
    f.ball = true;
    f.bx = bx;
    f.by = by;
    f.holder = holder;
    f.team = team;
    f.nearest_m = holder ? 0.5f : nearest;
    f.team_ball_m[0] = team_m[0];
    f.team_ball_m[1] = team_m[1];
    n += d.step(f, 0.04f, log + n, p);
    t += 0.04f;
  }
  // Ball travels from a to b at speed v with nobody near it.
  void fly(float ax, float ay, float bx, float by, float v) {
    const float d = std::hypot(bx - ax, by - ay);
    const int steps = static_cast<int>(d / (v * 0.04f));
    for (int k = 1; k <= steps; ++k) {
      const float a = static_cast<float>(k) / steps;
      frame(ax + a * (bx - ax), ay + a * (by - ay), 0, 0, 5.f);
    }
  }
};
}  // namespace

TEST_CASE("events: pass completion leniency on contested receptions") {
  // Team A's #7 plays it 15 m; team B's #21 ends up on it with A's mate m away.
  auto play = [](float leniency, float v, float mate) {
    Sim s;
    s.p.pass_leniency = leniency;
    for (int k = 0; k < 10; ++k) s.frame(0.f, 0.f, 7, 1);
    s.fly(0.f, 0.f, 15.f, 0.f, v);
    s.team_m[0] = mate;
    for (int k = 0; k < 5; ++k) s.frame(15.f, 0.f, 21, 2);
    return s;
  };
  // Ground ball, team-mate 3 m off: contested, completed by default.
  Sim a = play(0.7f, 5.f, 3.f);
  REQUIRE(a.n == 1);
  REQUIRE(a.log[0].result == EventResult::Success);
  REQUIRE(a.d.team_stats().passes_ok[0] == 1);
  REQUIRE(a.d.team_stats().recoveries[1] == 1);  // B still won it
  // Leniency off: lost.
  Sim b = play(0.f, 5.f, 3.f);
  REQUIRE(b.log[0].result == EventResult::Fail);
  // Cut out in flight with the mate 3 m off: a clear interception.
  Sim c = play(0.7f, 15.f, 3.f);
  REQUIRE(c.n == 2);
  REQUIRE(c.log[0].result == EventResult::Fail);
  REQUIRE(c.log[1].type == EventType::Interception);
  // ... but with the mate 1 m off it was a challenge: completed, no interception.
  Sim d = play(0.7f, 15.f, 1.f);
  REQUIRE(d.n == 1);
  REQUIRE(d.log[0].result == EventResult::Success);
  // Nobody from A near: lost.
  Sim e = play(1.f, 5.f, 99.f);
  REQUIRE(e.log[0].result == EventResult::Fail);
}

TEST_CASE("events: pass cooldown drops a burst of passes") {
  // #7 -> #9 -> #7 -> #9, 10 m each at 30 m/s with one-frame touches: about
  // 0.4 s apart. Then a pass 2 s later.
  auto play = [](float cooldown) {
    Sim s;
    s.p.pass_cooldown_s = cooldown;
    for (int k = 0; k < 10; ++k) s.frame(0.f, 0.f, 7, 1);
    for (int i = 0; i < 3; ++i) {
      const float a = (i % 2) ? 10.f : 0.f, b = (i % 2) ? 0.f : 10.f;
      s.fly(a, 0.f, b, 0.f, 30.f);
      s.frame(b, 0.f, (i % 2) ? 7 : 9, 1);
    }
    for (int k = 0; k < 50; ++k) s.frame(10.f, 0.f, 9, 1);
    s.fly(10.f, 0.f, 25.f, 0.f, 15.f);
    for (int k = 0; k < 5; ++k) s.frame(25.f, 0.f, 7, 1);
    return s;
  };
  REQUIRE(play(0.f).d.team_stats().passes[0] == 4);
  const Sim c = play(0.8f);
  REQUIRE(c.d.team_stats().passes[0] == 2);  // the first of the burst, and the later one
  REQUIRE(c.d.team_stats().passes_ok[0] == 2);
}

TEST_CASE("events: completed pass, interception, out of play, shot and key pass") {
  Sim s;
  for (int k = 0; k < 10; ++k) s.frame(0.f, 0.f, 7, 1);  // #7 (team A) on the ball
  s.fly(0.f, 0.f, 20.f, 5.f, 15.f);
  for (int k = 0; k < 10; ++k) s.frame(20.f, 5.f, 9, 1);  // #9 receives: completed
  REQUIRE(s.n == 1);
  REQUIRE(s.log[0].type == EventType::Pass);
  REQUIRE(s.log[0].result == EventResult::Success);
  REQUIRE(s.d.team_stats().passes_ok[0] == 1);
  const float r9 = s.d.track(7)->rating;
  REQUIRE(r9 > 0.f);  // forward pass gains xT

  s.fly(20.f, 5.f, 10.f, -10.f, 15.f);
  for (int k = 0; k < 5; ++k) s.frame(10.f, -10.f, 21, 2);  // team B takes it in flight
  REQUIRE(s.n == 3);
  REQUIRE(s.log[1].result == EventResult::Fail);
  REQUIRE(s.log[2].type == EventType::Interception);
  REQUIRE(s.d.track(9)->rating < 0.f);
  REQUIRE(s.d.track(21)->rating > 0.f);

  // Team B kicks it 15 m and the ball goes dead: incomplete.
  s.fly(10.f, -10.f, -5.f, -30.f, 15.f);
  s.n += s.d.stop(s.t, s.log + s.n, s.p);
  REQUIRE(s.n == 4);
  REQUIRE(s.log[3].result == EventResult::Fail);
  REQUIRE(s.d.team_stats().passes[1] == 1);

  // Team A: pass into the area toward +x (a key pass), then a shot.
  for (int k = 0; k < 10; ++k) s.frame(20.f, 10.f, 7, 1);
  s.fly(20.f, 10.f, 40.f, 5.f, 15.f);
  for (int k = 0; k < 10; ++k) s.frame(40.f, 5.f, 9, 1);
  REQUIRE(s.d.team_stats().key_passes[0] == 1);
  // Until a shot, the key pass's xG (valued where it was received) counts.
  REQUIRE(s.d.last_key_xg() > 0.3f);
  REQUIRE(std::fabs(s.d.team_stats().xg[0] - s.d.last_key_xg()) < 1e-5f);
  s.fly(40.f, 5.f, 52.f, 0.5f, 20.f);
  for (int k = 0; k < 3; ++k) s.frame(52.f, 0.5f, 1, 2);  // the keeper gathers it
  REQUIRE(s.d.team_stats().shots[0] == 1);
  REQUIRE(s.log[s.n - 1].type == EventType::Shot);
  REQUIRE(s.d.team_stats().key_passes[0] == 1);  // that pass is not counted twice
  // The shot carries the chance: the key pass's xG comes off.
  REQUIRE(s.d.last_shot_xg() > s.d.last_key_xg());
  REQUIRE(std::fabs(s.d.team_stats().xg[0] - s.d.last_shot_xg()) < 1e-5f);
  const float before = s.d.track(9)->rating;
  s.d.goal(s.t + 2.f, s.p);
  REQUIRE(s.d.track(9)->rating > before + 0.9f);
  REQUIRE(s.d.team_stats().poss_s[0] > 0.f);

  // A short tap to a team-mate (under pass_min_dist_m) is not a pass.
  const auto passes = s.d.team_stats().passes[0];
  for (int k = 0; k < 5; ++k) s.frame(0.f, 0.f, 7, 1);
  s.fly(0.f, 0.f, 3.f, 0.f, 10.f);
  for (int k = 0; k < 5; ++k) s.frame(3.f, 0.f, 9, 1);
  REQUIRE(s.d.team_stats().passes[0] == passes);
}

TEST_CASE("events: key passes have a cooldown, and keep their xG only with no shot") {
  Sim s;
  // Team A works it into the box, then two quick passes inside it.
  for (int k = 0; k < 10; ++k) s.frame(20.f, 10.f, 7, 1);
  s.fly(20.f, 10.f, 40.f, 5.f, 15.f);
  for (int k = 0; k < 5; ++k) s.frame(40.f, 5.f, 9, 1);
  REQUIRE(s.d.team_stats().key_passes[0] == 1);
  const float kp = s.d.team_stats().xg[0];
  REQUIRE(kp > 0.f);
  s.fly(40.f, 5.f, 45.f, -5.f, 15.f);
  for (int k = 0; k < 5; ++k) s.frame(45.f, -5.f, 11, 1);  // within 1.5 s: not another
  REQUIRE(s.d.team_stats().key_passes[0] == 1);
  REQUIRE(s.d.team_stats().xg[0] == kp);
  // Team B wins it: the move ended with no shot, so the key pass xG stays.
  s.fly(45.f, -5.f, 38.f, -12.f, 15.f);
  for (int k = 0; k < 5; ++k) s.frame(38.f, -12.f, 21, 2);
  REQUIRE(s.d.team_stats().xg[0] == kp);
  REQUIRE(s.d.team_stats().shots[0] == 0);

  // Past the cooldown, a new key pass then a shot: only the shot's xG is added.
  for (int k = 0; k < 40; ++k) s.frame(20.f, 10.f, 7, 1);
  s.fly(20.f, 10.f, 40.f, 5.f, 15.f);
  for (int k = 0; k < 5; ++k) s.frame(40.f, 5.f, 9, 1);
  REQUIRE(s.d.team_stats().key_passes[0] == 2);
  s.fly(40.f, 5.f, 52.f, 0.5f, 20.f);
  for (int k = 0; k < 3; ++k) s.frame(52.f, 0.5f, 1, 2);
  REQUIRE(s.d.team_stats().shots[0] == 1);
  REQUIRE(std::fabs(s.d.team_stats().xg[0] - kp - s.d.last_shot_xg()) < 1e-5f);

  // Cooldown 0: the second pass in the box counts too.
  Sim z;
  z.p.key_pass_cooldown_s = 0.f;
  for (int k = 0; k < 10; ++k) z.frame(20.f, 10.f, 7, 1);
  z.fly(20.f, 10.f, 40.f, 5.f, 15.f);
  for (int k = 0; k < 5; ++k) z.frame(40.f, 5.f, 9, 1);
  z.fly(40.f, 5.f, 45.f, -5.f, 15.f);
  for (int k = 0; k < 5; ++k) z.frame(45.f, -5.f, 11, 1);
  REQUIRE(z.d.team_stats().key_passes[0] == 2);
}

TEST_CASE("events: pass and shot when the flight is not detected") {
  Sim s;
  auto miss = [&](int k) {
    for (int i = 0; i < k; ++i) {
      EventFrame f;
      f.t_s = s.t;
      s.n += s.d.step(f, 0.04f, s.log + s.n, s.p);
      s.t += 0.04f;
    }
  };
  for (int k = 0; k < 10; ++k) s.frame(0.f, 0.f, 7, 1);
  miss(5);  // a short miss at the feet keeps the holder: no release
  for (int k = 0; k < 5; ++k) s.frame(0.5f, 0.f, 7, 1);
  REQUIRE(s.n == 0);
  REQUIRE(s.d.team_stats().poss_s[0] > 0.55f);
  miss(15);  // the pass is not seen in flight
  for (int k = 0; k < 10; ++k) s.frame(15.f, 4.f, 9, 1);
  REQUIRE(s.n == 1);
  REQUIRE(s.log[0].type == EventType::Pass);
  REQUIRE(s.log[0].result == EventResult::Success);
  // #9 shoots from 25 m, not seen in flight; the keeper (team B) holds it.
  for (int k = 0; k < 10; ++k) s.frame(28.f, 2.f, 9, 1);
  miss(15);
  for (int k = 0; k < 5; ++k) s.frame(51.f, 1.f, 1, 2);
  REQUIRE(s.d.team_stats().shots[0] == 1);
  REQUIRE(s.d.team_stats().key_passes[0] == 1);
  REQUIRE(s.d.team_stats().passes[0] == 1);  // not also an incomplete pass
}

TEST_CASE("xT is higher near the attacked goal and mirrors with direction") {
  REQUIRE(xt_at(50.f, 0.f, 1) > 0.2f);
  REQUIRE(xt_at(-50.f, 0.f, 1) < 0.02f);
  REQUIRE(xt_at(-50.f, 0.f, -1) == xt_at(50.f, 0.f, 1));
}

TEST_CASE("spadl export types and results for M13 events") {
  Event e{};
  char row[256];
  e.type = EventType::Pass;
  e.result = EventResult::Success;
  format_spadl_row(row, 256, e, 1);
  REQUIRE(std::strstr(row, ",0,1,0") != nullptr);
  e.type = EventType::Shot;
  e.result = EventResult::Unknown;
  format_spadl_row(row, 256, e, 1);
  REQUIRE(std::strstr(row, ",11,0,0") != nullptr);
  e.type = EventType::Interception;
  format_spadl_row(row, 256, e, 1);
  REQUIRE(std::strstr(row, ",10,1,0") != nullptr);
}

TEST_CASE("thumbnail box filter averages each box") {
  const int w = 1280, h = 720;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(w) * h * 4);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      std::uint8_t* p = &src[(static_cast<std::size_t>(y) * w + x) * 4];
      p[0] = static_cast<std::uint8_t>((x & 1) ? 200 : 100);  // columns alternate
      p[1] = 77;
      p[2] = static_cast<std::uint8_t>(y < h / 2 ? 0 : 250);
      p[3] = 0;
    }
  auto sc = std::make_unique<ThumbScaler>();
  REQUIRE(sc->prepare(w, h));
  REQUIRE_FALSE(ThumbScaler().prepare(320, 180));
  std::vector<std::uint8_t> dst(kThumbBytes);
  sc->run(src.data(), static_cast<std::size_t>(w) * 4, dst.data());
  const std::uint8_t* top = &dst[(10 * kThumbW + 100) * 4];
  const std::uint8_t* bot = &dst[(260 * kThumbW + 100) * 4];
  REQUIRE(std::abs(top[0] - 150) <= 34);  // 2 or 3 columns: 133..167
  REQUIRE(top[1] == 77);
  REQUIRE(top[2] == 0);
  REQUIRE(bot[2] == 250);
  REQUIRE(top[3] == 255);
}

TEST_CASE("thumb ring keeps the last kThumbRing frames and a clip copies its window") {
  auto ring = std::make_unique<ThumbRing>();
  ring->allocate();
  auto keys = std::make_unique<KeyRing>();
  const int total = kThumbRing + 50;
  const int dead_k = (total - 80) / 8 * 8;  // on a key
  const float last_t = 0.04f * static_cast<float>(total - 1);
  for (int k = 0; k < total; ++k) {
    ThumbMeta m;
    m.t_s = 0.04f * k;
    if (k % 8 == 0) {  // inference keeps one frame in eight
      ThumbMeta key = m;
      key.dead = k == dead_k ? 1 : 0;
      key.pitch_valid = 1;
      key.h[0] = static_cast<float>(k);
      keys->write(key);
    }
    std::uint8_t* px = ring->begin_write(m);
    px[0] = static_cast<std::uint8_t>(k & 0xff);
    ring->end_write();
  }
  ThumbMeta m;
  REQUIRE_FALSE(ring->read(10, m, nullptr));  // overwritten
  REQUIRE(ring->read(static_cast<std::uint64_t>(total - 1), m, nullptr));
  REQUIRE(std::fabs(m.t_s - last_t) < 1e-3f);
  auto clip = std::make_unique<ClipBuffer>();
  clip->allocate();
  ClipReq r;
  r.t_s = last_t - 2.f;  // window t - 4 .. t + 1.5, dead frame (last - 3.16 s) before it
  bool dead_before = false;
  const int n = copy_clip(*ring, *keys, r, *clip, dead_before);
  REQUIRE(n >= 136);
  REQUIRE(n <= 139);
  REQUIRE(clip->meta[0].t_s >= r.t_s - kClipBeforeS - 1e-3f);
  REQUIRE(clip->meta[n - 1].t_s <= r.t_s + kClipAfterS + 1e-3f);
  REQUIRE(clip->frame(0)[0] == static_cast<std::uint8_t>(static_cast<int>(clip->meta[0].t_s / 0.04f + 0.5f) & 0xff));
  REQUIRE(dead_before);
  for (int i = 0; i < n; ++i) {  // every thumbnail has the pitch of the nearest key
    const int k = static_cast<int>(clip->meta[i].t_s / 0.04f + 0.5f);
    REQUIRE(clip->meta[i].pitch_valid == 1);
    REQUIRE(std::abs(clip->meta[i].h[0] - static_cast<float>(k)) <= 4.f);
  }
  r.t_s = 0.04f * static_cast<float>(dead_k) - 1.f;  // the dead frame is now after the event
  copy_clip(*ring, *keys, r, *clip, dead_before);
  REQUIRE_FALSE(dead_before);
  KeyRing none;  // no keys near: thumbnails still play, without a pitch
  REQUIRE(copy_clip(*ring, none, r, *clip, dead_before) >= 136);
  REQUIRE(clip->meta[0].pitch_valid == 0);
  REQUIRE_FALSE(dead_before);
}

TEST_CASE("thumb pacer keeps about fps frames a second from any source rate") {
  auto count = [](float src_fps, int fps) {
    ThumbPacer p;
    int n = 0;
    for (int k = 0; k < static_cast<int>(src_fps * 10.f); ++k) n += p.take(static_cast<float>(k) / src_fps, fps) ? 1 : 0;
    return n / 10.f;
  };
  REQUIRE(std::fabs(count(60.f, 50) - 50.f) < 1.f);
  REQUIRE(std::fabs(count(50.f, 50) - 50.f) < 1.f);  // every frame at the source rate
  REQUIRE(std::fabs(count(60.f, 25) - 25.f) < 1.f);
  REQUIRE(std::fabs(count(25.f, 50) - 25.f) < 1.f);  // capped by the source
  REQUIRE(std::fabs(count(60.f, 200) - 50.f) < 1.f);  // clamped to kReplayFpsMax
  ThumbPacer p;
  REQUIRE(p.take(100.f, 25));
  REQUIRE(p.take(5.f, 25));  // clock went back
}

TEST_CASE("panel flip: moves after react time, holds, then goes home") {
  PanelFlip f;
  const bool home_hit[2] = {true, false};
  const bool clear[2] = {false, false};
  const bool both[2] = {true, true};
  std::int64_t t = 0;
  for (; t < 100; t += 20) f.update(home_hit, t, 2000, 150, 0.02f);
  REQUIRE(f.side() == 0);  // a pass across the panel is not enough
  for (; t < 200; t += 20) f.update(home_hit, t, 2000, 150, 0.02f);
  REQUIRE(f.side() == 1);
  REQUIRE(f.pos() < 1.f);  // slides
  const std::int64_t moved = t - 20;
  // Ball crosses to the mirror side right away: held there.
  const bool mirror_hit[2] = {false, true};
  for (; t < moved + 1900; t += 20) f.update(mirror_hit, t, 2000, 150, 0.02f);
  REQUIRE(f.side() == 1);
  REQUIRE(f.pos() == 1.f);
  // After the hold, home is clear: back home.
  for (; t < moved + 2400; t += 20) f.update(clear, t, 2000, 150, 0.02f);
  REQUIRE(f.side() == 0);
  // Both sides covered: stay.
  for (int k = 0; k < 200; ++k, t += 20) f.update(both, t, 2000, 150, 0.02f);
  REQUIRE(f.side() == 0);
  f.force(1);
  REQUIRE(f.pos() == 1.f);
}

TEST_CASE("team ratings: level at the start, xG favours the shooting side") {
  TeamStats s;
  const TeamRatings a0 = team_ratings(s, 0);
  REQUIRE(std::fabs(a0.overall - 5.f) < 1e-4f);
  REQUIRE(std::fabs(a0.attack - 5.f) < 1e-4f);
  REQUIRE(shot_xg(41.5f, 0.f, 52.5f) > shot_xg(27.5f, 0.f, 52.5f));  // 11 m beats 25 m
  REQUIRE(shot_xg(46.5f, 0.f, 52.5f) > 0.3f);
  REQUIRE(shot_xg(27.5f, 0.f, 52.5f) < 0.2f);
  // The overlay's scale: a final ball into the six-yard box against one
  // defender, a contested shot from the edge of the box, a crowded long shot.
  const float kp = key_pass_xg(48.5f, 1.f, 52.5f, 1.f);
  REQUIRE(kp > 0.45f);
  REQUIRE(kp < 0.6f);
  REQUIRE(kp < 0.8f * shot_xg(48.5f, 1.f, 52.5f, 1.f));  // a shot from there is worth a quarter more
  const float edge = shot_xg(36.f, 0.f, 52.5f, 1.5f);
  REQUIRE(edge > 0.2f);
  REQUIRE(edge < 0.4f);
  const float far = shot_xg(24.5f, 5.f, 52.5f, 3.f);
  REQUIRE(far > 0.02f);
  REQUIRE(far < 0.1f);
  REQUIRE(shot_xg(52.4f, 0.f, 52.5f) <= kXgMax);
  REQUIRE(shot_xg(52.4f, 0.f, 52.5f) > 0.95f);
  REQUIRE(key_pass_xg(52.4f, 0.f, 52.5f) > 0.7f);                      // about 3/4 of a shot at the top
  REQUIRE(key_pass_xg(52.4f, 0.f, 52.5f) < 0.8f);
  REQUIRE(shot_xg(46.f, 18.f, 52.5f) < shot_xg(34.5f, 0.f, 52.5f));    // a tight angle costs
  // Pressure: a marker at 1 m, one 10 m away in the shooting lane, the keeper, one far off.
  REQUIRE(xg_pressure(41.f, 0.f, false, 40.f, 0.f, 52.5f) == 1.f);
  REQUIRE(xg_pressure(50.f, 0.5f, false, 40.f, 0.f, 52.5f) == 0.5f);
  REQUIRE(xg_pressure(52.f, 0.f, true, 40.f, 0.f, 52.5f) == 0.f);
  REQUIRE(xg_pressure(30.f, 0.f, false, 40.f, 0.f, 52.5f) == 0.f);
  s.shots[0] = 4;
  s.xg[0] = 1.2f;
  s.recoveries[1] = 6;
  s.passes[0] = 20;
  s.passes_ok[0] = 18;
  s.passes[1] = 20;
  s.passes_ok[1] = 11;
  const TeamRatings a = team_ratings(s, 0), b = team_ratings(s, 1);
  REQUIRE(a.attack > 6.f);
  REQUIRE(b.attack < 4.f);
  REQUIRE(a.build > b.build);
  REQUIRE(a.overall > b.overall);
  REQUIRE(a.attack <= 10.f);
}

TEST_CASE("events: a struck ball lost at once, then a dead ball, is a shot") {
  Sim s;
  for (int k = 0; k < 10; ++k) s.frame(36.f, 3.f, 9, 1);  // 16.8 m out, central
  for (int k = 0; k < 30; ++k) {  // never seen again
    EventFrame f;
    f.t_s = s.t;
    s.n += s.d.step(f, 0.04f, s.log + s.n, s.p);
    s.t += 0.04f;
  }
  Event out[4];
  s.d.stop(s.t, out, s.p);
  REQUIRE(s.d.team_stats().shots[0] == 1);
  // Same from the halfway line is not a shot.
  Sim w;
  for (int k = 0; k < 10; ++k) w.frame(0.f, 3.f, 9, 1);
  for (int k = 0; k < 30; ++k) {
    EventFrame f;
    f.t_s = w.t;
    w.n += w.d.step(f, 0.04f, w.log + w.n, w.p);
    w.t += 0.04f;
  }
  w.d.stop(w.t, out, w.p);
  REQUIRE(w.d.team_stats().shots[0] == 0);
}

// ---- M18 match flow ----

TEST_CASE("events: a shot worth under min_shot_xg is not counted") {
  for (const float floor : {0.f, 0.9f}) {
    Sim s;
    s.p.min_shot_xg = floor;
    for (int k = 0; k < 10; ++k) s.frame(36.f, 3.f, 9, 1);  // 16.8 m out, well under 0.9 xG
    for (int k = 0; k < 30; ++k) {
      EventFrame f;
      f.t_s = s.t;
      s.n += s.d.step(f, 0.04f, s.log + s.n, s.p);
      s.t += 0.04f;
    }
    Event out[4];
    s.d.stop(s.t, out, s.p);
    REQUIRE(s.d.team_stats().shots[0] == (floor > 0.f ? 0u : 1u));
    if (floor > 0.f) REQUIRE(s.d.team_stats().xg[0] == 0.f);
  }
}

TEST_CASE("events: a back-pass toward the team's own goal is never a shot") {
  // Team A attacks +x. A hard ball from 25 m out, straight at A's own goal
  // mouth, gathered by A's keeper: a pass, and nobody's shot.
  Sim s;
  for (int k = 0; k < 10; ++k) s.frame(-28.f, 2.f, 4, 1);
  s.fly(-28.f, 2.f, -50.f, 0.5f, 20.f);
  for (int k = 0; k < 5; ++k) s.frame(-50.f, 0.5f, 1, 1);
  REQUIRE(s.d.team_stats().shots[0] == 0);
  REQUIRE(s.d.team_stats().shots[1] == 0);
  REQUIRE(s.d.team_stats().passes_ok[0] == 1);

  // The same ball running loose over the goal line and dead: still no shot.
  Sim d;
  for (int k = 0; k < 10; ++k) d.frame(-28.f, 2.f, 4, 1);
  d.fly(-28.f, 2.f, -52.f, 0.5f, 20.f);
  d.n += d.d.stop(d.t, d.log + d.n, d.p);
  REQUIRE(d.d.team_stats().shots[0] == 0);
  REQUIRE(d.d.team_stats().shots[1] == 0);

  // Team B attacks -x, so the mirror image is a shot by B at that goal.
  Sim b;
  for (int k = 0; k < 10; ++k) b.frame(-28.f, 2.f, 14, 2);
  b.fly(-28.f, 2.f, -52.f, 0.5f, 20.f);
  for (int k = 0; k < 3; ++k) b.frame(-52.f, 0.5f, 1, 1);
  REQUIRE(b.d.team_stats().shots[1] == 1);
  REQUIRE(b.d.team_stats().shots[0] == 0);
}

TEST_CASE("config: no implicit padding after the M18 fields") {
  REQUIRE(offsetof(Config, pad_end) + sizeof(Config::pad_end) == sizeof(Config));
  REQUIRE(offsetof(Config, bug_card_text) == offsetof(Config, replay_fps) + 1);
  const Config d{};
  REQUIRE((d.layers & kLayerHeat) != 0);
  REQUIRE(d.replay_log_n == 8);
  REQUIRE(d.replay_fps == 50);
}

TEST_CASE("match flow: momentum bins, smoothing, goals and team swap") {
  MatchFlow f;
  f.set_bin(10);
  // Team A (attacking +x) holds the ball in B's box for 10 s; B in its own half.
  for (int k = 0; k < 250; ++k) f.possession(0.04f, 1, 48.f, 0.f, 1);
  f.set_bin(12);
  for (int k = 0; k < 250; ++k) f.possession(0.04f, 2, 30.f, 0.f, 1);  // B attacks -x: deep in its own half
  const FlowSnapshot& s = f.snapshot();
  REQUIRE(s.threat[0][10] > 10.f * s.threat[1][12]);  // the box is worth far more
  REQUIRE(s.max_bin == 12);
  REQUIRE(flow_value(s, 10) > 0.f);
  REQUIRE(flow_value(s, 9) > 0.f);  // smoothed into the neighbours
  REQUIRE(flow_value(s, 12) < 0.f);
  REQUIRE(flow_value(s, 40) == 0.f);

  const float before = s.threat[1][12];
  f.shot(2, 0.3f);
  REQUIRE(s.threat[1][12] == before + kFlowShotBase + kFlowShotXg * 0.3f);
  f.key_pass(2);
  const float pre_goal = s.threat[1][12];
  f.goal(2);
  REQUIRE(s.goal_n == 1);
  REQUIRE(s.goals[0].bin == 12);
  REQUIRE(s.threat[1][12] == pre_goal + kFlowGoal);  // a goal moves the chart too

  // Passes: all of them go to the map, turned to attack +x; a completed one
  // into the attacking third adds a little threat, one in midfield none.
  const float pre_pass = s.threat[1][12];
  f.pass(2, 10.f, 4.f, -5.f, 6.f, true, 1);  // B attacks -x: midfield
  REQUIRE(s.threat[1][12] == pre_pass);
  f.pass(2, -15.f, 4.f, -30.f, 6.f, true, 1);  // into B's attacking third
  REQUIRE(s.threat[1][12] > pre_pass + kFlowPass - 1e-4f);
  REQUIRE(s.threat[1][12] < pre_pass + 1.f);
  f.pass(2, -30.f, 6.f, -45.f, 0.f, false, 1);  // a miss: mapped, no threat
  REQUIRE(s.pass_n[1] == 3);
  REQUIRE(s.pass_count(1) == 3);
  REQUIRE(s.passes[1][1].x0() == 15.f);
  REQUIRE(s.passes[1][1].x1() == 30.f);
  REQUIRE(s.passes[1][1].y1() == -6.f);
  REQUIRE(s.passes[1][1].ok == 1);
  REQUIRE(s.passes[1][2].ok == 0);
  // Possession in the attacking third outweighs the same xT elsewhere.
  MatchFlow g;
  g.possession(0.04f, 1, 20.f, 30.f, 1);
  REQUIRE(g.snapshot().threat[0][0] == xt_at(20.f, 30.f, 1) * kFlowThirdMult * 0.04f);
  f.second_half();
  REQUIRE(s.half2_bin == 12);

  f.swap_teams();
  REQUIRE(s.goals[0].team == 1);
  REQUIRE(s.pass_n[0] == 3);
  REQUIRE(flow_value(s, 10) < 0.f);

  f.set_bin(999);  // clamps
  REQUIRE(s.cur_bin == kFlowBins - 1);
  f.possession(5.f, 1, 0.f, 0.f, 1);  // a gap, not a frame: ignored
  REQUIRE(s.max_bin == 12);
}

TEST_CASE("match flow: back line height needs the line in view") {
  // Team 1 attacks +x: keeper on the line, back four 30 m out, others ahead.
  LinePlayer p[] = {{-51.f, 0.f, 1, 1},  {-22.f, -20.f, 1, 0}, {-23.f, -7.f, 1, 0}, {-22.f, 7.f, 1, 0},
                    {-23.f, 20.f, 1, 0}, {-5.f, 0.f, 1, 0},    {10.f, 5.f, 1, 0},   {-20.f, 3.f, 2, 0},
                    {0.f, 0.f, 2, 0},    {15.f, -5.f, 2, 0},   {20.f, 8.f, 2, 0}};
  const int n = static_cast<int>(std::size(p));
  float h = 0.f;
  REQUIRE(def_line_m(p, n, 1, 1, -45.f, 15.f, h));
  REQUIRE(std::abs(h - 29.7f) < 0.5f);  // mean of the three deepest outfielders

  // The picture stops at x = -22: the deepest on screen may not be the line.
  REQUIRE_FALSE(def_line_m(p, n, 1, 1, -22.f, 30.f, h));

  // A keeper the detector calls a player is dropped (alone, near the line).
  p[0].keeper = 0;
  REQUIRE(def_line_m(p, n, 1, 1, -52.5f, 15.f, h));
  REQUIRE(std::abs(h - 29.7f) < 0.5f);

  // Team 2 attacks -x: its line is measured from x = +52.5.
  REQUIRE(def_line_m(p, n, 2, -1, -30.f, 40.f, h));
  REQUIRE(std::abs(h - 35.f) < 0.1f);  // 52.5 - mean(20, 15), two of four
  REQUIRE_FALSE(def_line_m(p, 6, 2, -1, -30.f, 40.f, h));  // no team 2 players

  MatchFlow f;
  for (int k = 0; k < 100; ++k) f.line(0.04f, p, n, 1, -52.5f, 40.f, 33.f);
  const LineStats& l = f.snapshot().line;
  REQUIRE(std::abs(l.avg_m(0) - 29.7f) < 0.5f);
  REQUIRE(l.high_pct(0) == 0.f);
  REQUIRE(l.high_pct(1) == 100.f);  // 35 m against a 33 m mark
  REQUIRE(std::abs(l.play_s - 4.f) < 0.01f);
  REQUIRE(l.box_pct(0) == 0.f);
}

TEST_CASE("half time: one long break after the 40th minute swaps ends once") {
  HalfTime ht;
  float t = 0.f;
  auto play = [&](float seconds, int clock0_ms) {
    bool hit = false;
    for (float e = 0.f; e < seconds; e += 1.f, t += 1.f)
      hit = ht.step(t, false, clock0_ms + static_cast<int>(e * 1000.f), 300.f) || hit;
    return hit;
  };
  REQUIRE_FALSE(play(600.f, 0));
  t += 400.f;  // a long injury stoppage in the 10th minute: not half time
  REQUIRE_FALSE(play(600.f, 10 * 60000));
  REQUIRE_FALSE(ht.step(t, true, 45 * 60000, 300.f));  // dead frames never trigger
  t += 120.f;                                          // a short break late in the half
  REQUIRE_FALSE(play(60.f, 44 * 60000));
  t += 900.f;  // the interval
  REQUIRE(ht.step(t, false, 45 * 60000, 300.f));
  REQUIRE(ht.second_half());
  t += 900.f;
  REQUIRE_FALSE(ht.step(t, false, 60 * 60000, 300.f));  // only once

  // No scorebug: needs 25 minutes of match and a break twice as long.
  HalfTime blind;
  REQUIRE_FALSE(blind.step(0.f, false, -1, 300.f));
  REQUIRE_FALSE(blind.step(700.f, false, -1, 300.f));   // early
  REQUIRE_FALSE(blind.step(1800.f, false, -1, 300.f));  // a long gap, but it is the first after 25'
  REQUIRE_FALSE(blind.step(2200.f, false, -1, 300.f));  // 400 s: under twice the gap
  REQUIRE(blind.step(2900.f, false, -1, 300.f));

  HalfTime off;
  REQUIRE_FALSE(off.step(0.f, false, 44 * 60000, 0.f));
  REQUIRE_FALSE(off.step(5000.f, false, 45 * 60000, 0.f));
}

TEST_CASE("scorer names from OCR text, lineup layout and provider scoring plays") {
  MatchInfo m{};
  auto add = [](TeamInfo& t, const char* name, const char* pos, int jersey, int starter, int place) {
    PlayerInfo& p = t.squad[t.n++];
    std::snprintf(p.name, sizeof(p.name), "%s", name);
    std::snprintf(p.pos, sizeof(p.pos), "%s", pos);
    p.jersey = static_cast<std::uint8_t>(jersey);
    p.starter = static_cast<std::uint8_t>(starter);
    p.place = static_cast<std::uint8_t>(place);
  };
  TeamInfo& a = m.team[0];
  std::snprintf(a.formation, sizeof(a.formation), "4-3-3");
  add(a, "Bench Player", "M", 30, 0, 0);
  add(a, "David Raya", "G", 22, 1, 1);
  add(a, "Ben White", "RB", 4, 1, 2);
  add(a, "Jurrien Timber", "LB", 12, 1, 3);
  add(a, "William Saliba", "CD-R", 2, 1, 4);
  add(a, "Gabriel Magalhaes", "CD-L", 6, 1, 5);
  add(a, "Declan Rice", "CM-L", 41, 1, 6);
  add(a, "Martin Odegaard", "CM-R", 8, 1, 7);
  add(a, "Thomas Partey", "CM", 5, 1, 8);
  add(a, "Bukayo Saka", "RF", 7, 1, 9);
  add(a, "Gabriel Martinelli", "LF", 11, 1, 10);
  add(a, "Kai Havertz", "F", 29, 1, 11);
  add(m.team[1], "Son Heung-Min", "F", 7, 1, 11);
  add(m.team[1], "Jed Rice", "M", 40, 0, 0);

  int side = -1, idx = -1;
  REQUIRE(find_player("ARS 1 - 0 TOT 23:10 SAKA 23'", m, side, idx));
  REQUIRE(side == 0);
  REQUIRE(std::string(m.team[0].squad[idx].name) == "Bukayo Saka");
  REQUIRE(find_player("goal heung-min", m, side, idx));  // case-insensitive
  REQUIRE(side == 1);
  REQUIRE_FALSE(find_player("ARS 1 - 0 TOT 23:10", m, side, idx));
  REQUIRE_FALSE(find_player("PRICELESS SAKAMOTO", m, side, idx));  // whole words only
  REQUIRE(find_player("RICE 60'", m, side, idx));  // two Rices: the starter
  REQUIRE(side == 0);

  XiSpot s[11];
  REQUIRE(layout_xi(a, s) == 11);
  REQUIRE(std::string(a.squad[s[0].idx].name) == "David Raya");
  REQUIRE(s[0].depth == 0.f);
  // Back four, left to right: Timber (LB), Magalhaes (CD-L), Saliba (CD-R), White (RB).
  REQUIRE(a.squad[s[1].idx].jersey == 12);
  REQUIRE(a.squad[s[2].idx].jersey == 6);
  REQUIRE(a.squad[s[3].idx].jersey == 2);
  REQUIRE(a.squad[s[4].idx].jersey == 4);
  REQUIRE(s[1].lat < s[4].lat);
  REQUIRE(a.squad[s[8].idx].jersey == 11);  // front three: Martinelli, Havertz, Saka
  REQUIRE(a.squad[s[10].idx].jersey == 7);
  REQUIRE(s[10].depth == 1.f);
  std::snprintf(a.formation, sizeof(a.formation), "5-4-2");  // does not add up to 11: falls back
  REQUIRE(layout_xi(a, s) == 11);
  REQUIRE(layout_xi(m.team[1], s) == 1);
  REQUIRE(layout_xi(TeamInfo{}, s) == 0);

  m.team[0].provider_id = 359;
  m.team[1].provider_id = 367;
  const std::string sum = R"({"header":{"competitions":[{"details":[
      {"clock":{"value":3700.0},"scoringPlay":true,"ownGoal":true,"team":{"id":"359"},
       "participants":[{"athlete":{"displayName":"Own Goaler"}}]},
      {"clock":{"value":500.0},"scoringPlay":false,"team":{"id":"359"}},
      {"clock":{"value":856.0,"displayValue":"15'"},"scoringPlay":true,"ownGoal":false,"team":{"id":"367"},
       "participants":[{"athlete":{"displayName":"Son Heung-Min"}},{"athlete":{"displayName":"An Assister"}}]}]}]}})";
  const auto goals = espn::parse_goals(sum, m);
  REQUIRE(goals.size() == 2);
  REQUIRE(std::string(goals[0].name) == "Son Heung-Min");  // sorted by the clock
  REQUIRE(goals[0].side == 1);
  REQUIRE(goals[0].minute == 15);
  REQUIRE(goals[1].own_goal == 1);
  REQUIRE(espn::parse_goals("{bad", m).empty());
  REQUIRE(espn::parse_goals("{}", m).empty());

  const std::string roster = R"({"rosters":[{"homeAway":"home","roster":[
      {"starter":true,"jersey":"1","formationPlace":"1","athlete":{"displayName":"A Keeper"}}]}]})";
  MatchInfo r{};
  REQUIRE(espn::parse_summary(roster, r));
  REQUIRE(r.team[0].squad[0].place == 1);
}

TEST_CASE("scorebug: stacked layout, lone letters as digits, known codes as hints") {
  ScorebugRead r;
  REQUIRE(parse_scorebug("ARS 1 CHE 0 45:00", r));  // two rows, read top to bottom
  REQUIRE(std::string(r.home) == "ARS");
  REQUIRE(std::string(r.away) == "CHE");
  REQUIRE(r.home_score == 1);
  REQUIRE(r.away_score == 0);
  REQUIRE(r.clock_ms == 45 * 60000);
  REQUIRE(parse_scorebug("ARS O - I EVE", r));  // OCR's 0 and 1
  REQUIRE(r.home_score == 0);
  REQUIRE(r.away_score == 1);
  // One letter off a known code is that code.
  REQUIRE(parse_scorebug("ARS 2 1 EUE", r, "ARS", "EVE"));
  REQUIRE(std::string(r.away) == "EVE");
  REQUIRE(r.home_score == 2);
  // Other text that looks like a score loses to the read naming both teams.
  REQUIRE(parse_scorebug("LIVE 1 2 UHD ARS 0 0 EVE", r));
  REQUIRE(std::string(r.home) == "LIVE");
  REQUIRE(parse_scorebug("LIVE 1 2 UHD ARS 0 0 EVE", r, "ARS", "EVE"));
  REQUIRE(std::string(r.home) == "ARS");
  REQUIRE(r.home_score == 0);
  // Unknown codes still parse with hints given.
  REQUIRE(parse_scorebug("LIV 3 1 TOT", r, "ARS", "EVE"));
  REQUIRE(std::string(r.home) == "LIV");

  REQUIRE(code_name_score("MCI", "Manchester City") > code_name_score("MCI", "Manchester United"));
  REQUIRE(code_name_score("ARS", "Arsenal") >= 2);
  REQUIRE(code_name_score("NFO", "Nottingham Forest") >= 2);
  REQUIRE(code_name_score("XYZ", "Arsenal") == -1);
  REQUIRE(code_name_score("RSE", "Arsenal") == -1);  // must start the name
}

TEST_CASE("team code aliases: Augsburg is FCA as well as AUG") {
  espn::TeamEntry aug{1, "AUG", "FC Augsburg", ""};
  REQUIRE(espn::team_has_code(aug, "AUG"));
  REQUIRE(espn::team_has_code(aug, "FCA"));
  espn::TeamEntry fca{2, "FCA", "Augsburg", ""};  // a provider that already says FCA
  REQUIRE(espn::team_has_code(fca, "AUG"));
  REQUIRE(std::string(espn::team_alt_code("FC Augsburg", "AUG", 0)) == "FCA");
  REQUIRE(espn::team_alt_code("FC Augsburg", "AUG", 1) == nullptr);
  espn::TeamEntry bvb{3, "BVB", "Borussia Dortmund", ""};
  REQUIRE_FALSE(espn::team_has_code(bvb, "FCA"));
  REQUIRE(espn::team_alt_code("Borussia Dortmund", "BVB", 0) == nullptr);
}

namespace {
// Words on a row at y, 20 px tall, laid out from x with 10 px per letter and a 10 px gap.
void bug_row(std::vector<BugWord>& out, float x, float y, std::initializer_list<const char*> ws) {
  for (const char* w : ws) {
    BugWord b;
    b.x = x;
    b.y = y;
    b.h = 20.f;
    b.w = 10.f * static_cast<float>(std::strlen(w));
    std::snprintf(b.s, sizeof(b.s), "%s", w);
    out.push_back(b);
    x += b.w + 10.f;
  }
}
}  // namespace

TEST_CASE("scorebug words: scores sit beside their code, one team is enough") {
  ScorebugRead r;
  std::vector<BugWord> w;
  bug_row(w, 0, 0, {"TOT", "1", "-", "2", "ARS", "23:41"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r));
  REQUIRE(std::string(r.home) == "TOT");
  REQUIRE(std::string(r.away) == "ARS");
  REQUIRE(r.home_score == 1);
  REQUIRE(r.away_score == 2);
  REQUIRE(r.clock_ms == (23 * 60 + 41) * 1000);
  // Hints given in the other order: out is in hint order.
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "TOT"));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);

  // ARS not read: the number past TOT's score is ARS's.
  w.clear();
  bug_row(w, 0, 0, {"TOT", "1", "-", "3"});
  REQUIRE_FALSE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r));
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "TOT", "ARS"));
  REQUIRE(r.home_score == 1);
  REQUIRE(r.away_score == 3);
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "TOT"));
  REQUIRE(r.home_score == 3);
  REQUIRE(r.away_score == 1);
  // Reversed side: "1 - 3 ARS" with TOT missing.
  w.clear();
  bug_row(w, 0, 0, {"1", "-", "3", "ARS"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "TOT", "ARS"));
  REQUIRE(r.home_score == 1);
  REQUIRE(r.away_score == 3);

  // Stacked rows, codes on different y; the score is on its code's row.
  w.clear();
  bug_row(w, 0, 0, {"CHE", "0"});
  bug_row(w, 0, 30, {"LIV", "2"});
  bug_row(w, 120, 15, {"67:12"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r));
  REQUIRE(std::string(r.home) == "CHE");
  REQUIRE(r.home_score == 0);
  REQUIRE(r.away_score == 2);
  // Bottom code misread: the number under CHE's score is LIV's.
  w.clear();
  bug_row(w, 0, 0, {"CHE", "0"});
  bug_row(w, 0, 30, {"~~~", "2"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "CHE", "LIV"));
  REQUIRE(r.home_score == 0);
  REQUIRE(r.away_score == 2);
  // Only one row read: that side only.
  w.clear();
  bug_row(w, 0, 30, {"LIV", "2"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "CHE", "LIV"));
  REQUIRE(r.home_score == -1);
  REQUIRE(r.away_score == 2);

  // A channel name with a number does not score for a known team, and a
  // number beside another code is never taken as the missing team's.
  w.clear();
  bug_row(w, 0, 0, {"TNT", "1"});
  bug_row(w, 0, 40, {"ARS", "0", "LIV", "4"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "EVE"));
  REQUIRE(r.home_score == 0);
  REQUIRE(r.away_score == -1);
  // One letter off and lower case still match a known code; added time is no score.
  w.clear();
  bug_row(w, 0, 0, {"Ars", "2", "-", "1", "EUE", "90:00", "+4"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "EVE"));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);
  // "ARS1" glued and "O" as zero.
  w.clear();
  bug_row(w, 0, 0, {"ARS1", "O", "EVE"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "EVE"));
  REQUIRE(r.home_score == 1);
  REQUIRE(r.away_score == 0);
}

TEST_CASE("score vote: a changed score needs agreeing reads") {
  ScoreVote v;
  REQUIRE_FALSE(v.add(0, 0, 1, 0));
  REQUIRE(v.pending());
  REQUIRE(v.add(0, 0, 1, 0));  // one more goal: two reads
  REQUIRE_FALSE(v.add(1, 0, 1, 0));
  REQUIRE_FALSE(v.pending());
  // A misread digit: gone on the next read.
  REQUIRE_FALSE(v.add(1, 0, 1, 8));
  REQUIRE_FALSE(v.add(1, 0, 1, 0));
  REQUIRE_FALSE(v.pending());
  // A goal ruled out needs three reads.
  REQUIRE_FALSE(v.add(1, 0, 0, 0));
  REQUIRE_FALSE(v.add(1, 0, 0, 0));
  REQUIRE(v.add(1, 0, 0, 0));
  // Goals in quick succession each count after two reads.
  REQUIRE_FALSE(v.add(0, 0, 1, 0));
  REQUIRE(v.add(0, 0, 1, 0));
  REQUIRE_FALSE(v.add(1, 0, 1, 1));
  REQUIRE(v.add(1, 0, 1, 1));
  // A jump (a logo read as a digit: 1-1 to 16-1) needs `jump` reads, at the slow cadence.
  for (int k = 0; k < 5; ++k) {
    REQUIRE_FALSE(v.add(1, 1, 16, 1, 6));
    REQUIRE_FALSE(v.pending());
  }
  REQUIRE(v.add(1, 1, 16, 1, 6));
  // ... and a read of the score on show starts it again.
  for (int k = 0; k < 5; ++k) REQUIRE_FALSE(v.add(1, 1, 3, 1, 6));
  REQUIRE_FALSE(v.add(1, 1, 1, 1, 6));
  REQUIRE_FALSE(v.add(1, 1, 3, 1, 6));
  // Both sides at once is a jump too.
  REQUIRE_FALSE(v.add(1, 1, 2, 2, 3));
  REQUIRE_FALSE(v.add(1, 1, 2, 2, 3));
  REQUIRE(v.add(1, 1, 2, 2, 3));
  // The first score read after start: two reads, unless past 9.
  ScoreVote w;
  REQUIRE_FALSE(w.add(-1, -1, 2, 1));
  REQUIRE(w.add(-1, -1, 2, 1));
  ScoreVote x;
  REQUIRE_FALSE(x.add(-1, -1, 26, 1, 4));
  REQUIRE_FALSE(x.add(-1, -1, 26, 1, 4));
  REQUIRE_FALSE(x.add(-1, -1, 26, 1, 4));
  REQUIRE(x.add(-1, -1, 26, 1, 4));
}

TEST_CASE("match clock: kept locally, misreads dropped by timing") {
  constexpr std::int64_t S = 1000000000LL;
  auto mmss = [](int m, int s) { return (m * 60 + s) * 1000; };
  MatchClock c;
  REQUIRE(c.at(0) == -1);
  // One read is only a candidate; a second that moved on with time locks it.
  c.read(mmss(66, 8), 100 * S);
  REQUIRE_FALSE(c.locked());
  REQUIRE(c.pending(100 * S));
  c.read(mmss(66, 13), 105 * S);
  REQUIRE(c.locked());
  REQUIRE(c.running());
  // It runs between reads.
  REQUIRE(c.at(125 * S) / 1000 == mmss(66, 33) / 1000);
  // One-off misreads ("86:08", "6:28") never show.
  c.read(mmss(86, 28), 125 * S);
  REQUIRE(c.at(126 * S) / 1000 == mmss(66, 34) / 1000);
  c.read(mmss(6, 33), 130 * S);
  REQUIRE(c.at(130 * S) / 1000 == mmss(66, 38) / 1000);
  // Agreeing reads keep it in line (drift corrected to the shown second).
  c.read(mmss(66, 44), 135 * S);  // the model says 66:43
  REQUIRE(c.at(135 * S) / 1000 == mmss(66, 44) / 1000);
  // Two seconds off is a candidate, not a correction, until a later read fits it.
  c.read(mmss(66, 50), 140 * S);  // model 66:49
  REQUIRE(c.at(140 * S) / 1000 == mmss(66, 50) / 1000);
  c.read(mmss(66, 57), 145 * S);  // model 66:55: off by 2
  REQUIRE(c.at(145 * S) / 1000 == mmss(66, 55) / 1000);
  c.read(mmss(67, 2), 150 * S);  // fits the candidate run on: taken
  REQUIRE(c.at(150 * S) / 1000 == mmss(67, 2) / 1000);

  // Half time: the bug stops at 45:00. Equal reads 3 s apart stop the model.
  MatchClock h;
  h.read(mmss(44, 50), 0);
  h.read(mmss(44, 55), 5 * S);
  REQUIRE(h.running());
  h.read(mmss(45, 0), 10 * S);
  h.read(mmss(45, 0), 15 * S);
  h.read(mmss(45, 0), 20 * S);
  REQUIRE(h.locked());
  REQUIRE_FALSE(h.running());
  REQUIRE(h.at(60 * S) == mmss(45, 0));
  // ... and runs again when the second half starts.
  h.read(mmss(45, 1), 300 * S);
  REQUIRE(h.running());
  REQUIRE(h.at(310 * S) / 1000 == mmss(45, 11) / 1000);

  // Two quick equal reads lock at once; a seek back in a replay starts over.
  MatchClock q;
  q.read(mmss(12, 0), 50 * S);
  q.read(mmss(12, 0), 50 * S + S / 2);
  REQUIRE(q.locked());
  q.read(mmss(3, 0), 10 * S);
  REQUIRE_FALSE(q.locked());
}

TEST_CASE("score watch: the score digits' pixels, apart from the OCR") {
  const int W = 64, H = 32;
  std::vector<std::uint8_t> px(static_cast<std::size_t>(W * H * 4), 40);
  auto digit = [&](int x0, std::uint8_t v) {  // a bright bar where a digit sits
    for (int y = 10; y < 22; ++y)
      for (int x = x0; x < x0 + 6; ++x)
        for (int c = 0; c < 3; ++c) px[static_cast<std::size_t>((y * W + x) * 4 + c)] = v;
  };
  digit(10, 220);
  digit(40, 220);
  const std::int16_t box[2][4] = {{8, 8, 10, 16}, {38, 8, 10, 16}};
  constexpr std::int64_t MS = 1000000LL;
  ScoreWatch w;
  REQUIRE(w.state(0) == 0);
  w.set(box);
  REQUIRE_FALSE(w.frame(px.data(), W, H, W * 4, 0, 12.f, 500 * MS));  // takes the reference
  REQUIRE(w.state(0) == 1);
  REQUIRE(w.state(1) == 1);
  // The away digit changes: changed after the hold, and a read is asked for once.
  digit(40, 40);
  for (int y = 10; y < 14; ++y)
    for (int x = 40; x < 46; ++x)
      for (int c = 0; c < 3; ++c) px[static_cast<std::size_t>((y * W + x) * 4 + c)] = 220;
  REQUIRE_FALSE(w.frame(px.data(), W, H, W * 4, 100 * MS, 12.f, 500 * MS));
  REQUIRE(w.state(1) == 1);
  REQUIRE(w.frame(px.data(), W, H, W * 4, 700 * MS, 12.f, 500 * MS));
  REQUIRE(w.state(1) == 2);
  REQUIRE(w.state(0) == 1);
  REQUIRE_FALSE(w.frame(px.data(), W, H, W * 4, 800 * MS, 12.f, 500 * MS));
  // Still changed with no new reference: asked again 3 s on.
  REQUIRE(w.frame(px.data(), W, H, W * 4, 3800 * MS, 12.f, 500 * MS));
  // A new reference (the score confirmed): unchanged again.
  w.set(box);
  w.frame(px.data(), W, H, W * 4, 3900 * MS, 12.f, 500 * MS);
  REQUIRE(w.state(1) == 1);
  // A flash shorter than the hold is not a change.
  digit(10, 40);
  REQUIRE_FALSE(w.frame(px.data(), W, H, W * 4, 4000 * MS, 12.f, 500 * MS));
  digit(10, 220);
  REQUIRE_FALSE(w.frame(px.data(), W, H, W * 4, 4200 * MS, 12.f, 500 * MS));
  REQUIRE(w.state(0) == 1);

  // The vote: a goal read whose pixels did not change takes the slow path.
  ScoreVote v;
  REQUIRE_FALSE(v.add(1, 0, 2, 0, 6, false));
  REQUIRE_FALSE(v.pending());
  REQUIRE_FALSE(v.add(1, 0, 2, 0, 6, false));
  ScoreVote v2;
  REQUIRE_FALSE(v2.add(1, 0, 2, 0, 6, true));
  REQUIRE(v2.add(1, 0, 2, 0, 6, true));
}

TEST_CASE("scorebug words: where each score was read") {
  ScorebugRead r;
  std::vector<BugWord> w;
  bug_row(w, 0, 0, {"ARS", "2", "-", "1", "CHE"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "CHE"));
  // "2" is the second word: x 40, 10 wide; "1" the fourth: x 80.
  REQUIRE(std::fabs(r.box[0][0] - 40.f) < 0.01f);
  REQUIRE(std::fabs(r.box[0][2] - 10.f) < 0.01f);
  REQUIRE(std::fabs(r.box[0][3] - 20.f) < 0.01f);
  REQUIRE(std::fabs(r.box[1][0] - 80.f) < 0.01f);
  // Hints the other way round: boxes follow the hint order.
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "CHE", "ARS"));
  REQUIRE(std::fabs(r.box[0][0] - 80.f) < 0.01f);
  // The flat text gives no boxes.
  REQUIRE(parse_scorebug("ARS 2 - 1 CHE", r, "ARS", "CHE"));
  REQUIRE(r.box[0][2] == 0.f);
}

TEST_CASE("scorebug: a logo between the scores read as a digit") {
  ScorebugRead r;
  // Flat text: "261k" is 2, the lion as 6, 1, and the panel pattern as k.
  REQUIRE(parse_scorebug("ARS 261k CHE 66:08", r, "ARS", "CHE"));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);
  REQUIRE(r.clock_ms == (66 * 60 + 8) * 1000);
  REQUIRE(parse_scorebug("ARS 26 1 CHE", r, "ARS", "CHE"));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);
  REQUIRE(parse_scorebug("ARS 2 61 KCHE", r, "ARS", "CHE"));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);
  REQUIRE(parse_scorebug("ARS 261 CHE", r));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);

  std::vector<BugWord> w;
  for (auto ws : {std::initializer_list<const char*>{"ARS", "261k", "CHE", "66:08"},
                  std::initializer_list<const char*>{"ARS", "26", "1", "CHE"},
                  std::initializer_list<const char*>{"ARS", "2", "61", "kCHE"},
                  std::initializer_list<const char*>{"ARS", "2", "6", "1", "CHEk"}}) {
    w.clear();
    bug_row(w, 0, 0, ws);
    REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "CHE"));
    REQUIRE(r.home_score == 2);
    REQUIRE(r.away_score == 1);
  }
  // Unhinted words too.
  w.clear();
  bug_row(w, 0, 0, {"ARS", "26", "1", "CHE"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r));
  REQUIRE(r.home_score == 2);
  REQUIRE(r.away_score == 1);
}

TEST_CASE("scorebug: crests read as digits give way to the score on show") {
  ScorebugRead r;
  std::vector<BugWord> w;
  auto words = [&](std::initializer_list<const char*> ws, int ch, int ca) {
    w.clear();
    bug_row(w, 0, 0, ws);
    return parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "CHE", ch, ca);
  };
  // A crest beside each code read as 6: no change, then one goal, both seen.
  REQUIRE(words({"ARS", "6", "2", "-", "1", "6", "CHE"}, 2, 1));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  REQUIRE(words({"ARS", "6", "3", "-", "1", "6", "CHE"}, 2, 1));
  REQUIRE((r.home_score == 3 && r.away_score == 1));
  REQUIRE(words({"ARS", "6", "2", "-", "2", "6", "CHE"}, 2, 1));
  REQUIRE((r.home_score == 2 && r.away_score == 2));
  // Crest on one side only, or a divider read as 1.
  REQUIRE(words({"ARS", "8", "2", "1", "CHE"}, 2, 1));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  REQUIRE(words({"ARS", "2", "1", "1", "CHE"}, 2, 0));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  // Home on the right: the order of the numbers follows the codes.
  REQUIRE(words({"CHE", "6", "1", "-", "2", "6", "ARS"}, 2, 1));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  // A real jump with nothing extra is still read as it is (the vote holds it).
  REQUIRE(words({"ARS", "2", "-", "1", "CHE"}, 0, 0));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  // Stacked, a crest on each row.
  w.clear();
  bug_row(w, 0, 0, {"6", "ARS", "2"});
  bug_row(w, 0, 30, {"6", "CHE", "1"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "ARS", "CHE", 2, 1));
  REQUIRE((r.home_score == 2 && r.away_score == 1));

  // Flat text: the same, side by side and stacked.
  REQUIRE(parse_scorebug("ARS 6 2 1 6 CHE 66:08", r, "ARS", "CHE", 2, 1));
  REQUIRE((std::string(r.home) == "ARS" && r.home_score == 2 && r.away_score == 1));
  REQUIRE(parse_scorebug("ARS 6 3 1 6 CHE", r, "ARS", "CHE", 2, 1));
  REQUIRE((r.home_score == 3 && r.away_score == 1));
  REQUIRE(parse_scorebug("ARS 6 2 CHE 6 1", r, "ARS", "CHE", 2, 1));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  REQUIRE(parse_scorebug("CHE 6 1 2 6 ARS", r, "ARS", "CHE", 2, 1));
  REQUIRE((std::string(r.home) == "CHE" && r.home_score == 1 && r.away_score == 2));
  // A plain pattern a jump off, with nothing better, stands.
  REQUIRE(parse_scorebug("ARS 2 1 CHE", r, "ARS", "CHE", 0, 0));
  REQUIRE((r.home_score == 2 && r.away_score == 1));
  // No score on show: crests are not passed over.
  REQUIRE_FALSE(parse_scorebug("ARS 6 2 1 6 CHE", r, "ARS", "CHE"));
}

TEST_CASE("scorebug: broadcast layouts and glued PaddleOCR tokens") {
  ScorebugRead r;
  // Horizontal bar with glued score: "00:34 RMA0-0 GIR"
  REQUIRE(parse_scorebug("00:34 RMA0-0 GIR", r));
  REQUIRE((std::string(r.home) == "RMA" && std::string(r.away) == "GIR"));
  REQUIRE((r.home_score == 0 && r.away_score == 0 && r.clock_ms == 34000));

  // Premier League style with central crest skipped -> leading-zero "01" or "O1"
  REQUIRE(parse_scorebug("MUN 01 MCI 90:00", r));
  REQUIRE((std::string(r.home) == "MUN" && std::string(r.away) == "MCI"));
  REQUIRE((r.home_score == 0 && r.away_score == 1 && r.clock_ms == 90 * 60000));
  REQUIRE(parse_scorebug("MUN O1 mCI", r));
  REQUIRE((std::string(r.home) == "MUN" && std::string(r.away) == "MCI"));
  REQUIRE((r.home_score == 0 && r.away_score == 1));

  // Stacked LaLiga style: "val 0 90:00 BAR5" (mixed/lower case with hints)
  REQUIRE(parse_scorebug("val 0 90:00 BAR5", r, "VAL", "BAR"));
  REQUIRE((std::string(r.home) == "VAL" && std::string(r.away) == "BAR"));
  REQUIRE((r.home_score == 0 && r.away_score == 5 && r.clock_ms == 90 * 60000));

  // Compact green-pill style: "LIV2-1TOT"
  REQUIRE(parse_scorebug("LIV2-1TOT", r));
  REQUIRE((std::string(r.home) == "LIV" && std::string(r.away) == "TOT"));
  REQUIRE((r.home_score == 2 && r.away_score == 1));

  // Word-box variants with leading-zero "01" and "O1"
  std::vector<BugWord> w;
  bug_row(w, 0, 0, {"NFO", "01", "CHE", "95:08"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "NFO", "CHE"));
  REQUIRE((r.home_score == 0 && r.away_score == 1 && r.clock_ms == (95 * 60 + 8) * 1000));

  w.clear();
  bug_row(w, 0, 0, {"NFO", "O1", "CHE"});
  REQUIRE(parse_scorebug_words(w.data(), static_cast<int>(w.size()), r, "NFO", "CHE"));
  REQUIRE((r.home_score == 0 && r.away_score == 1));
}

namespace {
BallCand cand(float px, float py, float score, float x, float y, float near_m) {
  BallCand b;
  b.px = px;
  b.py = py;
  b.score = score;
  b.pitch_ok = true;
  b.x = x;
  b.y = y;
  b.near_m = near_m;
  return b;
}
}  // namespace

TEST_CASE("ball picker: one ball, no teleports, spare balls and graphics left out") {
  BallPickParams p;
  SECTION("the ball at a player's feet is confirmed, a brighter spare ball by the line never is") {
    BallPicker k;
    int picked_spare = 0, picked_real = 0;
    for (int f = 0; f < 200; ++f) {
      const float t = 0.04f * f;
      // Real ball dribbled along; unseen from frame 80 to 140.
      BallCand c[2] = {cand(1700.f, 300.f, 0.9f, 20.f, 34.5f, 30.f),
                       cand(400.f + 3.f * f, 600.f, 0.5f, -20.f + 0.15f * f, 0.f, 1.f)};
      const int n = f >= 80 && f < 140 ? 1 : 2;
      const int i = k.pick(c, n, t, 0.f, 0.f, p);
      picked_spare += i == 0;
      picked_real += i == 1;
      if (f == 1) REQUIRE(i == -1);  // not yet confirmed
      if (f == 10 || f == 150) REQUIRE(i == 1);
    }
    REQUIRE(picked_spare == 0);
    REQUIRE(picked_real > 120);
  }
  SECTION("a one-frame hit far away does not move the ball") {
    BallPicker k;
    for (int f = 0; f < 40; ++f) {
      BallCand c[2] = {cand(600.f + 2.f * f, 500.f, 0.5f, 0.1f * f, 0.f, 1.f),
                       cand(1500.f, 200.f, 0.95f, 35.f, -20.f, 1.f)};
      const int n = f == 20 ? 2 : 1;
      const int i = k.pick(c, n, 0.04f * f, 0.f, 0.f, p);
      if (f >= 3) REQUIRE(i == 0);
    }
  }
  SECTION("a new ball far away takes over once the old one is gone, after `confirm` frames") {
    BallPicker k;
    for (int f = 0; f < 10; ++f) {
      BallCand c = cand(600.f, 500.f, 0.6f, 0.f, 0.f, 1.f);
      k.pick(&c, 1, 0.04f * f, 0.f, 0.f, p);
    }
    REQUIRE(k.tracking());
    // A long pass, unseen in flight, received 40 m away.
    BallCand c = cand(1500.f, 400.f, 0.6f, 40.f, 5.f, 1.f);
    REQUIRE(k.pick(&c, 1, 0.9f, 0.f, 0.f, p) == -1);
    REQUIRE(k.pick(&c, 1, 0.94f, 0.f, 0.f, p) == -1);
    REQUIRE(k.pick(&c, 1, 0.98f, 0.f, 0.f, p) == 0);
  }
  SECTION("a loose ball with nobody near counts when it moves") {
    BallPicker k;
    int first = -1;
    for (int f = 0; f < 20 && first < 0; ++f) {
      BallCand c = cand(600.f + 12.f * f, 500.f, 0.6f, 0.6f * f, 0.f, 20.f);
      if (k.pick(&c, 1, 0.04f * f, 0.f, 0.f, p) == 0) first = f;
    }
    REQUIRE(first >= 3);
    REQUIRE(first <= 6);
  }
  SECTION("a ball outside the lines is not a new ball") {
    BallPicker k;
    for (int f = 0; f < 30; ++f) {
      BallCand c = cand(600.f, 100.f, 0.9f, 10.f, -36.5f, 1.f);
      REQUIRE(k.pick(&c, 1, 0.04f * f, 0.f, 0.f, p) == -1);
    }
  }
  SECTION("a graphic fixed on the screen while the camera pans") {
    BallPicker k;
    int picked = 0;
    for (int f = 0; f < 120; ++f) {
      // Its pitch position slides with the pan, past players.
      BallCand c = cand(1800.f, 950.f, 0.9f, -30.f + 0.5f * f, 20.f, 1.f);
      picked += k.pick(&c, 1, 0.04f * f, -6.f, 0.f, p) == 0;
    }
    REQUIRE(picked == 0);
  }
  SECTION("the tracked ball follows the camera shift") {
    BallPicker k;
    for (int f = 0; f < 30; ++f) {
      // Ball still on the pitch; the picture pans 30 px a frame.
      BallCand c = cand(1000.f - 30.f * f, 500.f, 0.6f, 5.f, 5.f, 1.f);
      const int i = k.pick(&c, 1, 0.04f * f, -30.f, 0.f, p);
      if (f >= 3) REQUIRE(i == 0);
    }
  }
}

TEST_CASE("events: a goal with no shot seen adds one where the team last had the ball") {
  Sim s;
  for (int k = 0; k < 10; ++k) s.frame(40.f, 5.f, 9, 1);  // team A on the ball in the area
  REQUIRE(s.d.team_stats().shots[0] == 0);
  Event e;
  REQUIRE(s.d.goal_shot(s.t + 20.f, 1, &e, s.p) == 1);
  REQUIRE(e.type == EventType::Shot);
  REQUIRE(e.result == EventResult::Goal);
  REQUIRE(e.sx == 40.f);
  REQUIRE(e.ex == 52.5f);
  REQUIRE(s.d.team_stats().shots[0] == 1);
  REQUIRE(std::fabs(s.d.team_stats().xg[0] - shot_xg(40.f, 5.f, 52.5f)) < 1e-5f);
  REQUIRE(s.d.track(9)->shots == 1);
  REQUIRE(s.d.track(9)->rating > 1.f);
  // Team B never had it near A's goal: from the penalty spot, under some pressure.
  REQUIRE(s.d.goal_shot(s.t + 30.f, 2, &e, s.p) == 1);
  REQUIRE(e.sx == -41.5f);
  REQUIRE(e.ex == -52.5f);
  REQUIRE(std::fabs(s.d.last_shot_xg() - shot_xg(-41.5f, 0.f, -52.5f, 1.f)) < 1e-5f);
  REQUIRE(s.d.team_stats().shots[1] == 1);
}

TEST_CASE("events: a ball that jumps is not a struck ball") {
  Sim s;
  for (int k = 0; k < 10; ++k) s.frame(25.f, 0.f, 7, 1);
  // False hits near the goal for a few frames, nobody near them, then back.
  for (int k = 0; k < 2; ++k) s.frame(50.f, 0.f, 0, 0, 20.f);
  for (int k = 0; k < 10; ++k) s.frame(25.f, 0.f, 7, 1);
  REQUIRE(s.d.team_stats().shots[0] == 0);
}


namespace {
// A 5 x 7 digit, scaled by 4, light on a dark panel, at (x, y) of a BGRA image.
void draw_digit(std::vector<std::uint8_t>& img, int w, int d, int x, int y, int noise = 0) {
  static const char* kFont[10][7] = {
      {"01110", "10001", "10011", "10101", "11001", "10001", "01110"},
      {"00100", "01100", "00100", "00100", "00100", "00100", "01110"},
      {"01110", "10001", "00001", "00010", "00100", "01000", "11111"},
      {"11111", "00010", "00100", "00010", "00001", "10001", "01110"},
      {"00010", "00110", "01010", "10010", "11111", "00010", "00010"},
      {"11111", "10000", "11110", "00001", "00001", "10001", "01110"},
      {"00110", "01000", "10000", "11110", "10001", "10001", "01110"},
      {"11111", "00001", "00010", "00100", "01000", "01000", "01000"},
      {"01110", "10001", "10001", "01110", "10001", "10001", "01110"},
      {"01110", "10001", "10001", "01111", "00001", "00010", "01100"}};
  unsigned seed = 12345u + static_cast<unsigned>(noise);
  for (int r = 0; r < 28; ++r)
    for (int c = 0; c < 20; ++c) {
      const bool on = kFont[d][r / 4][c / 4] == '1';
      seed = seed * 1103515245u + 12345u;
      const int n = noise ? static_cast<int>((seed >> 16) % (2 * noise + 1)) - noise : 0;
      std::uint8_t* p = &img[static_cast<std::size_t>((y + r) * w + x + c) * 4];
      const int v = (on ? 235 : 40) + n;
      p[0] = static_cast<std::uint8_t>(std::clamp(v + (on ? 0 : 40), 0, 255));
      p[1] = p[2] = static_cast<std::uint8_t>(std::clamp(v, 0, 255));
      p[3] = 255;
    }
}
}  // namespace

TEST_CASE("glyph bank reads learned score glyphs and flags new ones") {
  constexpr int W = 80, H = 60;
  std::vector<std::uint8_t> img(W * H * 4, 0);
  const float box[4] = {30.f, 16.f, 20.f, 28.f};
  float p[GlyphBank::kN];
  GlyphBank b;
  REQUIRE(b.empty());
  // Learn 1 and 2 from a few noisy confirmed reads.
  for (int d : {1, 2})
    for (int k = 0; k < 4; ++k) {
      std::fill(img.begin(), img.end(), std::uint8_t{30});
      draw_digit(img, W, d, 30, 16, 6 + k);
      REQUIRE(GlyphBank::patch(img.data(), W, H, W * 4, box, p));
      b.learn(d, p);
    }
  REQUIRE(b.count(1) == 4);
  REQUIRE(b.count(2) == 4);
  // A clean 2 reads as 2, whatever the OCR said.
  std::fill(img.begin(), img.end(), std::uint8_t{30});
  draw_digit(img, W, 2, 30, 16, 3);
  REQUIRE(GlyphBank::patch(img.data(), W, H, W * 4, box, p));
  GlyphView g = glyph_view(b, p, 2, 0.85f);
  REQUIRE(g.value == 2);
  REQUIRE_FALSE(g.novel);
  // A 4 matches nothing stored: novel while the score on show (2) is stored.
  std::fill(img.begin(), img.end(), std::uint8_t{30});
  draw_digit(img, W, 4, 30, 16, 3);
  REQUIRE(GlyphBank::patch(img.data(), W, H, W * 4, box, p));
  g = glyph_view(b, p, 2, 0.85f);
  REQUIRE(g.value == -1);
  REQUIRE(g.novel);
  // Flat or off the image: no patch.
  std::fill(img.begin(), img.end(), std::uint8_t{30});
  REQUIRE_FALSE(GlyphBank::patch(img.data(), W, H, W * 4, box, p));
  const float off[4] = {70.f, 16.f, 20.f, 28.f};
  REQUIRE_FALSE(GlyphBank::patch(img.data(), W, H, W * 4, off, p));
  // A patch unlike the stored 2 is skipped four times, then replaces it.
  draw_digit(img, W, 2, 30, 16);
  for (std::size_t i = 0; i < img.size(); ++i) img[i] = static_cast<std::uint8_t>(255 - img[i]);  // a new style
  REQUIRE(GlyphBank::patch(img.data(), W, H, W * 4, box, p));
  for (int k = 0; k < 4; ++k) b.learn(2, p);
  REQUIRE(b.count(2) == 4);
  b.learn(2, p);
  REQUIRE(b.count(2) == 1);
  b.clear();
  REQUIRE(b.empty());
}

TEST_CASE("provider view of a score read") {
  ProviderScore p;
  REQUIRE(provider_view(p, 0, 1, 600000) == 0);  // nothing known
  p.state = 2;
  p.score[0] = 1;
  p.score[1] = 0;
  REQUIRE(provider_view(p, 0, 1, -1) == 1);  // live: the provider's score
  REQUIRE(provider_view(p, 0, 2, -1) == 0);  // ahead of it: the provider lags
  REQUIRE(provider_prior(p, 0, 0, 1, 0, -1) == 1);
  REQUIRE(provider_prior(p, 0, 0, 1, 1, -1) == 0);  // away has no view
  REQUIRE(provider_view(p, 0, 0, -1) == -1);  // below it: a lost goal
  // Final 2-1: home at 10' and 60', away own goal at 30'.
  p = {};
  p.state = 3;
  p.score[0] = 2;
  p.score[1] = 1;
  p.n = 3;
  const std::uint8_t mins[3] = {10, 30, 60}, sides[3] = {0, 1, 0}, og[3] = {0, 1, 0};
  for (int k = 0; k < 3; ++k) {
    p.play[k].minute = mins[k];
    p.play[k].sec = static_cast<std::uint16_t>((mins[k] - 1) * 60);
    p.play[k].side = sides[k];
    p.play[k].own_goal = og[k];
  }
  REQUIRE(provider_view(p, 0, 3, -1) == -1);           // more than the final score
  REQUIRE(provider_view(p, 0, 1, -1) == 0);            // no clock: no view
  REQUIRE(provider_view(p, 0, 1, 20 * 60000) == 1);    // 21': the 10' goal is in
  REQUIRE(provider_view(p, 0, 2, 20 * 60000) == -1);   // the second is not yet
  REQUIRE(provider_view(p, 0, 0, 20 * 60000) == -1);   // and the first is
  REQUIRE(provider_view(p, 0, 1, 9 * 60000) == 1);     // 10': within two minutes either way
  REQUIRE(provider_view(p, 0, 0, 9 * 60000) == 1);
  REQUIRE(provider_view(p, 1, 1, 35 * 60000) == 1);    // the own goal counts for either side
  REQUIRE(provider_view(p, 1, 0, 35 * 60000) == 1);
  REQUIRE(provider_prior(p, 0, 0, 1, 0, 20 * 60000) == 1);
  REQUIRE(provider_prior(p, 1, 0, 2, 0, 20 * 60000) == -1);
  // Due: goals the clock is 75 s past (the 10' goal is at 9:00).
  REQUIRE(provider_due(p, 0, 10 * 60000, 75000) == 0);   // 10:00: 60 s past it
  REQUIRE(provider_due(p, 0, 11 * 60000, 75000) == 1);
  REQUIRE(provider_due(p, 1, 40 * 60000, 75000) == 1);   // the own goal, as the provider lists it
  REQUIRE(provider_due(p, 0, 89 * 60000, 75000) == 2);
  REQUIRE(provider_due(p, 0, -1, 75000) == -1);          // no clock
  REQUIRE(provider_play(p, 0, 1)->sec == 59 * 60);
  REQUIRE(provider_play(p, 0, 2) == nullptr);
  p.state = 2;  // the same in play
  REQUIRE(provider_due(p, 0, 11 * 60000, 75000) == 1);
  p.state = 1;
  REQUIRE(provider_due(p, 0, 11 * 60000, 75000) == -1);
  p.state = 3;
  // Plays missing for a goal: no view by minute.
  p.n = 2;
  REQUIRE(provider_view(p, 0, 2, 20 * 60000) == 0);
  REQUIRE(provider_due(p, 0, 89 * 60000, 75000) == -1);
}

TEST_CASE("score vote follows the provider prior") {
  ScoreVote v;
  REQUIRE(v.add(0, 0, 1, 0, 6, true, 1));    // the provider agrees: one read
  REQUIRE(v.add(1, 0, 2, 0, 6, true, 1));
  ScoreVote u;
  REQUIRE(u.add(-1, -1, 2, 1, 6, true, 1));  // unknown score, provider agrees
  ScoreVote x;
  for (int k = 0; k < 11; ++k) REQUIRE_FALSE(x.add(0, 0, 1, 0, 6, true, -1));
  REQUIRE(x.add(0, 0, 1, 0, 6, true, -1));   // ruled out: twice the jump reads
  ScoreVote y;
  REQUIRE_FALSE(y.add(0, 0, 1, 0, 6, false, 1));  // pixels unchanged: no fast path
}

TEST_CASE("provider score from a summary") {
  MatchInfo m{};
  m.team[0].provider_id = 359;
  m.team[1].provider_id = 367;
  const std::string sum = R"({"header":{"competitions":[{"status":{"type":{"state":"post"}},
      "competitors":[{"homeAway":"away","score":"1","team":{"id":"367"}},
                     {"homeAway":"home","score":"2","team":{"id":"359"}}],
      "details":[{"clock":{"value":3700.0},"scoringPlay":true,"team":{"id":"359"}},
                 {"clock":{"value":600.0},"scoringPlay":true,"team":{"id":"367"}},
                 {"clock":{"value":5000.0},"scoringPlay":true,"team":{"id":"359"}}]}]}})";
  ProviderScore p;
  REQUIRE(espn::parse_provider(sum, m, p));
  REQUIRE(p.state == 3);
  REQUIRE(p.score[0] == 2);
  REQUIRE(p.score[1] == 1);
  REQUIRE(p.n == 3);
  REQUIRE(p.play[0].side == 1);
  REQUIRE(p.play[0].minute == 11);
  REQUIRE(p.play[0].sec == 600);
  REQUIRE(p.play[2].minute == 84);
  REQUIRE(p.play[0].kind == kGoalOpen);
  REQUIRE_FALSE(espn::parse_provider("{bad", m, p));
  REQUIRE(p.state == 3);  // unchanged on failure
  REQUIRE(espn::parse_provider(R"({"header":{"competitions":[{"status":{"type":{"state":"in"}}}]}})", m, p));
  REQUIRE(p.state == 2);
  REQUIRE(p.score[0] == -1);
}

TEST_CASE("goal kind from the provider's play") {
  MatchInfo m{};
  const std::string sum = R"({"header":{"competitions":[{"details":[
      {"clock":{"value":100.0},"scoringPlay":true,"penaltyKick":true,"type":{"text":"Goal"}},
      {"clock":{"value":200.0},"scoringPlay":true,"type":{"text":"Penalty - Scored"}},
      {"clock":{"value":300.0},"scoringPlay":true,"type":{"text":"Goal - Header"}},
      {"clock":{"value":400.0},"scoringPlay":true,"type":{"text":"Goal - Free-kick"}},
      {"clock":{"value":500.0},"scoringPlay":true,"ownGoal":true,"type":{"text":"Own Goal"}},
      {"clock":{"value":600.0},"scoringPlay":true,"type":{"text":"Goal - Volley"}}]}]}})";
  const auto g = espn::parse_goals(sum, m);
  REQUIRE(g.size() == 6);
  REQUIRE(g[0].kind == kGoalPenalty);
  REQUIRE(g[1].kind == kGoalPenalty);
  REQUIRE(g[2].kind == kGoalHeader);
  REQUIRE(g[3].kind == kGoalFreeKick);
  REQUIRE(g[4].kind == kGoalOwn);
  REQUIRE(g[5].kind == kGoalOpen);
  REQUIRE(g[5].sec == 600);
}

TEST_CASE("goal shot by the provider's kind") {
  EventParams ep;
  Event e{};
  EventDetector d;
  // A penalty taken 80 s late: from the spot, xG 0.76, at the goal's time.
  REQUIRE(d.goal_shot(100.f, 1, &e, ep, kGoalPenalty, 80.f) == 1);
  REQUIRE(std::fabs(d.last_shot_xg() - kPenaltyXg) < 1e-6f);
  REQUIRE(d.team_stats().shots[0] == 1);
  REQUIRE(std::fabs(e.sx - 41.5f) < 1e-4f);
  REQUIRE(e.match_ms_start == 20000);
  REQUIRE(e.result == EventResult::Goal);
  // An own goal: no shot.
  REQUIRE(d.goal_shot(200.f, 2, &e, ep, kGoalOwn, 0.f) == 0);
  REQUIRE(d.team_stats().shots[1] == 0);
  // A header, unseen: 8 m out, 0.6 of a shot from there.
  REQUIRE(d.goal_shot(300.f, 2, &e, ep, kGoalHeader, 0.f) == 1);
  REQUIRE(std::fabs(e.sx - (-44.5f)) < 1e-4f);
  REQUIRE(std::fabs(d.last_shot_xg() - kHeaderXgMult * shot_xg(-44.5f, 0.f, -52.5f, 0.f)) < 1e-5f);
  // A direct free kick.
  REQUIRE(d.goal_shot(400.f, 1, &e, ep, kGoalFreeKick, 0.f) == 1);
  REQUIRE(std::fabs(d.last_shot_xg() - kFreeKickXg) < 1e-6f);
  REQUIRE(std::fabs(d.team_stats().xg[0] - (kPenaltyXg + kFreeKickXg)) < 1e-5f);
}

TEST_CASE("CTC greedy decode") {
  const std::vector<std::string> dict = {"0", "1", "2", "A"};
  // C = 6: blank, 0, 1, 2, A, space. "2", "2", blank, "2", space, "A" -> "22 A".
  const int C = 6;
  const int seq[6] = {3, 3, 0, 3, 5, 4};
  std::vector<float> probs(6 * C, 0.02f);
  for (int t = 0; t < 6; ++t) probs[static_cast<std::size_t>(t * C + seq[t])] = 0.9f;
  std::string out;
  float conf = 0.f;
  ctc_greedy(probs.data(), 6, C, dict, out, conf);
  REQUIRE(out == "22 A");
  REQUIRE(std::fabs(conf - 0.9f) < 1e-5f);
  std::vector<float> blank(3 * C, 0.f);
  for (int t = 0; t < 3; ++t) blank[static_cast<std::size_t>(t * C)] = 1.f;
  ctc_greedy(blank.data(), 3, C, dict, out, conf);
  REQUIRE(out.empty());
  REQUIRE(conf == 0.f);
}

TEST_CASE("espn: cards and substitutions from keyEvents") {
  MatchInfo m;
  m.team[0].provider_id = 337;
  m.team[1].provider_id = 360;
  const std::string text = R"({"keyEvents":[
    {"id":"3","type":{"type":"substitution"},"clock":{"value":2700.0},"team":{"id":"360"},
     "participants":[{"athlete":{"displayName":"Luke Shaw"}},{"athlete":{"displayName":"Lisandro Martinez"}}]},
    {"id":"1","type":{"type":"yellow-card"},"clock":{"value":2057.0},"team":{"id":"360"},
     "participants":[{"athlete":{"displayName":"Lisandro Martinez"}}]},
    {"id":"2","type":{"type":"red-card"},"clock":{"value":4000.0},"team":{"id":"337"},
     "participants":[{"athlete":{"displayName":"Kevin Schade"}}]},
    {"id":"4","type":{"type":"goal"},"clock":{"value":100.0},"team":{"id":"337"}}]})";
  const espn::Bookings b = espn::parse_bookings(text, m);
  REQUIRE(b.cards.size() == 2);
  REQUIRE(b.cards[0].color == kCardYellow);
  REQUIRE(b.cards[0].side == 1);
  REQUIRE(b.cards[0].minute == 35);
  REQUIRE(std::string(b.cards[0].name) == "Lisandro Martinez");
  REQUIRE(b.cards[1].color == kCardRed);
  REQUIRE(b.cards[1].side == 0);
  REQUIRE(b.cards[1].id == 2);
  REQUIRE(b.subs.size() == 1);
  REQUIRE(std::string(b.subs[0].on) == "Luke Shaw");
  REQUIRE(std::string(b.subs[0].off) == "Lisandro Martinez");
  REQUIRE(b.subs[0].minute == 46);
  REQUIRE(b.subs[0].source == kSrcProvider);
  m.card_n = 0;
  for (const CardInfo& c : b.cards) m.cards[m.card_n++] = c;
  REQUIRE(m.cards_of(1, kCardYellow) == 1);
  REQUIRE(m.cards_of(0, kCardRed) == 1);
  REQUIRE(m.cards_of(0, kCardYellow) == 0);
}

TEST_CASE("Stats reset: counts go, the match's own marks stay") {
  MatchFlow f;
  f.set_bin(50);
  f.second_half();
  f.shot(1, 0.4f);
  f.pass(2, 0.f, 0.f, 10.f, 5.f, true, 1);
  f.goal(1);
  f.reset();
  const FlowSnapshot& s = f.snapshot();
  REQUIRE(s.shot_n == 0);
  REQUIRE(s.pass_n[1] == 0);
  REQUIRE(s.max_bin == -1);
  REQUIRE(s.threat[0][50] == 0.f);
  REQUIRE(s.cur_bin == 50);
  REQUIRE(s.half2_bin == 50);
  REQUIRE(s.goal_n == 1);
  REQUIRE(s.goals[0].team == 1);

  EventDetector d;
  EventParams p;
  Event out[4];
  d.goal_shot(100.f, 1, out, p);
  REQUIRE(d.team_stats().shots[0] == 1);
  d.reset();
  REQUIRE(d.team_stats().shots[0] == 0);
  REQUIRE(d.team_stats().xg[0] == 0.f);
  REQUIRE_FALSE(d.take_back_goal(1));  // nothing left to undo
}

TEST_CASE("HalfTime: the user's pick holds") {
  HalfTime h;
  h.force(true);
  REQUIRE(h.second_half());
  REQUIRE_FALSE(h.step(10.f, false, 50 * 60000, 300.f));  // already in the second half
  h.force(false);
  REQUIRE_FALSE(h.second_half());
}

TEST_CASE("layout_xi: rows by position code, not formation place (ESPN 4-2-3-1 and 3-4-2-1)") {
  TeamInfo t;
  auto add = [&](const char* name, const char* pos, int place) {
    PlayerInfo& p = t.squad[t.n++];
    std::snprintf(p.name, sizeof(p.name), "%s", name);
    std::snprintf(p.pos, sizeof(p.pos), "%s", pos);
    p.starter = 1;
    p.place = static_cast<std::uint8_t>(place);
  };
  // As the provider lists them (Man Utd, 28 Nov 2026).
  std::snprintf(t.formation, sizeof(t.formation), "4-2-3-1");
  add("Lammens", "G", 1);
  add("Maguire", "CD-L", 6);
  add("Yoro", "CD-R", 5);
  add("Martinez", "LB", 3);
  add("Dalot", "RB", 2);
  add("Fernandes", "AM", 10);
  add("Mainoo", "LM", 4);
  add("Tielemans", "RM", 8);
  add("Zirkzee", "F", 9);
  add("Dorgu", "AM-L", 11);
  add("Diallo", "AM-R", 7);
  XiSpot s[11];
  REQUIRE(layout_xi(t, s) == 11);
  auto name = [&](int k) { return std::string(t.squad[s[k].idx].name); };
  REQUIRE(name(0) == "Lammens");
  REQUIRE(name(1) == "Martinez");  // back four, left to right
  REQUIRE(name(2) == "Maguire");
  REQUIRE(name(3) == "Yoro");
  REQUIRE(name(4) == "Dalot");
  REQUIRE(name(5) == "Mainoo");  // the two holding
  REQUIRE(name(6) == "Tielemans");
  REQUIRE(name(7) == "Dorgu");  // the three behind the striker
  REQUIRE(name(8) == "Fernandes");
  REQUIRE(name(9) == "Diallo");
  REQUIRE(name(10) == "Zirkzee");  // the striker alone at the top
  REQUIRE(s[10].depth == 1.f);
  REQUIRE(s[7].depth < 1.f);

  // 3-4-2-1: "CF-L" / "CF-R" are the two behind the "F".
  TeamInfo u;
  t = u;
  std::snprintf(t.formation, sizeof(t.formation), "3-4-2-1");
  add("K", "G", 1);
  add("RWB", "RM", 2);
  add("LWB", "LM", 3);
  add("CBL", "CD-L", 4);
  add("CB", "CD", 5);
  add("CBR", "CD-R", 6);
  add("CMR", "CM-R", 7);
  add("CML", "CM-L", 8);
  add("ST", "F", 9);
  add("AMR", "CF-R", 10);
  add("AML", "CF-L", 11);
  REQUIRE(layout_xi(t, s) == 11);
  REQUIRE(name(1) == "CBL");
  REQUIRE(name(4) == "LWB");
  REQUIRE(name(7) == "RWB");
  REQUIRE(name(8) == "AML");
  REQUIRE(name(9) == "AMR");
  REQUIRE(name(10) == "ST");
}

TEST_CASE("match flow: a goal taken back leaves the chart; shots are marked") {
  MatchFlow f;
  f.set_bin(20);
  f.shot(1, 0.3f);
  const float before = f.snapshot().threat[0][20];
  f.goal(1);
  f.goal(2);
  REQUIRE(f.snapshot().goal_n == 2);
  f.undo_goal(1);
  REQUIRE(f.snapshot().goal_n == 1);
  REQUIRE(f.snapshot().goals[0].team == 2);
  REQUIRE(std::fabs(f.snapshot().threat[0][20] - before) < 1e-5f);
  f.undo_goal(1);  // none left for A: nothing happens
  REQUIRE(f.snapshot().goal_n == 1);
  REQUIRE(f.snapshot().shot_n == 1);
  REQUIRE(f.snapshot().shots[0].xg == 30);
  f.high_win(2);
  REQUIRE(f.snapshot().threat[1][20] == kFlowGoal + kFlowHighWin);
}

TEST_CASE("flow_curve: a wave in -1..1 that a goal does not flatten") {
  FlowSnapshot s;
  for (int b = 0; b < 60; ++b) {
    s.threat[0][b] = b < 30 ? 1.f : 0.3f;  // A on top, then B
    s.threat[1][b] = b < 30 ? 0.3f : 1.f;
  }
  s.threat[0][10] += 12.f;  // a goal and a big chance in one minute
  float c[60];
  flow_curve(s, c, 60);
  for (float v : c) REQUIRE(std::fabs(v) <= 1.f);
  REQUIRE(c[20] > 0.4f);   // ordinary pressure still reads clearly
  REQUIRE(c[45] < -0.4f);
  REQUIRE(c[10] > c[20]);  // the spike tops out above it
  REQUIRE(c[9] > c[20]);   // and spreads into its neighbours
  float z[5];
  flow_curve(FlowSnapshot{}, z, 5);
  for (float v : z) REQUIRE(v == 0.f);
}

TEST_CASE("provider_backs: a stream behind or ahead of the provider") {
  ProviderScore p;
  REQUIRE(provider_backs(p, 0, 0, 1, -1) == 0);  // no provider score: no view
  p.state = 2;
  p.score[0] = 1;
  p.score[1] = 0;
  REQUIRE(provider_backs(p, 0, 0, 1, -1) == 1);   // it has the goal
  REQUIRE(provider_backs(p, 1, 0, 1, -1) == -1);  // it does not (yet)
  p.score[0] = 2;
  REQUIRE(provider_backs(p, 0, 0, 1, -1) == 1);   // stream behind: the provider is further on
  REQUIRE(provider_backs(p, 0, -1, 0, -1) == 1);  // first read below it
  REQUIRE(provider_backs(p, 0, 2, 1, -1) == -1);  // taken back, but the provider still has it
  p.score[0] = 1;
  REQUIRE(provider_backs(p, 0, 2, 1, -1) == 1);   // ... and once it drops it too
  REQUIRE(provider_backs(p, 0, 1, 1, -1) == 0);   // no change
}

TEST_CASE("events: a goal taken back takes off the shot added for it") {
  Sim s;
  // Team A has the ball 15 m out, then the scorebug shows a goal with no shot seen.
  for (int k = 0; k < 10; ++k) s.frame(37.f, 2.f, 9, 1);
  const TeamStats before = s.d.team_stats();
  const float r9 = s.d.track(9) ? s.d.track(9)->rating : 0.f;
  Event e;
  REQUIRE(s.d.goal_shot(s.t + 2.f, 1, &e, s.p) == 1);
  REQUIRE(s.d.team_stats().shots[0] == before.shots[0] + 1);
  REQUIRE(s.d.team_stats().xg[0] > before.xg[0]);
  REQUIRE(s.d.take_back_goal(1));
  REQUIRE(s.d.team_stats().shots[0] == before.shots[0]);
  REQUIRE(std::fabs(s.d.team_stats().xg[0] - before.xg[0]) < 1e-5f);
  REQUIRE(std::fabs(s.d.track(9)->rating - r9) < 1e-5f);
  REQUIRE(s.d.track(9)->shots == 0);
  REQUIRE_FALSE(s.d.take_back_goal(1));  // nothing left to take back

  // A goal from a seen shot: only the goal's rating comes off; the shot stays.
  s.fly(37.f, 2.f, 52.f, 0.5f, 20.f);
  for (int k = 0; k < 3; ++k) s.frame(52.f, 0.5f, 1, 2);
  REQUIRE(s.d.team_stats().shots[0] == before.shots[0] + 1);
  const float shot_r = s.d.track(9)->rating;
  s.d.goal(s.t + 1.f, s.p, 0.f, 1);
  REQUIRE(s.d.track(9)->rating > shot_r + 0.9f);
  REQUIRE_FALSE(s.d.take_back_goal(1));
  REQUIRE(std::fabs(s.d.track(9)->rating - shot_r) < 1e-5f);
  REQUIRE(s.d.team_stats().shots[0] == before.shots[0] + 1);

  // The chart: the added shot's mark and threat go with it.
  MatchFlow f;
  f.set_bin(5);
  f.shot(1, 0.2f);
  f.shot(1, 0.5f);
  f.undo_shot(1);
  REQUIRE(f.snapshot().shot_n == 1);
  REQUIRE(f.snapshot().shots[0].xg == 20);
  REQUIRE(std::fabs(f.snapshot().threat[0][5] - (kFlowShotBase + kFlowShotXg * 0.2f)) < 1e-5f);
}

TEST_CASE("card_caption: Red Card / Yellow Card as words, nothing else") {
  REQUIRE(card_caption("RED CARD  B. Saka") == kCardRed);
  REQUIRE(card_caption("Yellow Card 34' Martinez") == kCardYellow);
  REQUIRE(card_caption("REDCARD SAKA") == kCardRed);
  REQUIRE(card_caption("second yellow - Yoro") == kCardRed);
  REQUIRE(card_caption("yellow card ... red card") == kCardRed);  // a red wins
  REQUIRE(card_caption("ARS 1 - 0 TOT 23:10") == 0);
  REQUIRE(card_caption("Fred Cardoso") == 0);           // not whole words
  REQUIRE(card_caption("RED ARMY CARDIFF") == 0);
  REQUIRE(card_caption("Yellow") == 0);                 // no "card"
  REQUIRE(card_caption("") == 0);

  // The player named in the caption gets it (Services::caption_card).
  MatchInfo m;
  m.teams_ok = 1;
  PlayerInfo& p = m.team[1].squad[m.team[1].n++];
  std::snprintf(p.name, sizeof(p.name), "Lisandro Martinez");
  p.starter = 1;
  int side = -1, idx = -1;
  REQUIRE(find_player("YELLOW CARD  MARTINEZ", m, side, idx));
  REQUIRE(side == 1);
  REQUIRE(idx == 0);
}

// ---- GOAL API ----

TEST_CASE("goal api: helpers, leagues and team codes") {
  REQUIRE(goalapi::hash_id("cmr77dvhg0018rx06z11d3k9z") == goalapi::hash_id("cmr77dvhg0018rx06z11d3k9z"));
  REQUIRE(goalapi::hash_id("a") != goalapi::hash_id("b"));
  REQUIRE(goalapi::minute_of("67") == 67);
  REQUIRE(goalapi::minute_of("45+2") == 47);
  REQUIRE(goalapi::minute_of("90+3'") == 93);
  REQUIRE(goalapi::minute_of("Half Time") == 0);
  REQUIRE(goalapi::team_code("Arsenal") == "ARS");
  REQUIRE(goalapi::team_code("Manchester United") == "MUN");
  REQUIRE(goalapi::team_code("Coventry City") == "COV");
  REQUIRE(goalapi::team_code("Brentford FC") == "BRE");
  REQUIRE(goalapi::team_code("Leeds United") == "LEE");
  REQUIRE(goalapi::team_code("FC Barcelona") == "BAR");

  const std::string leagues = R"({"success":true,"data":[
      {"id":"ru","name":"Premier League","countryName":"Russia","season":"2026/2027","popularity":40,"isActive":true},
      {"id":"en","name":"Premier League","countryName":"England","season":"2026/2027","popularity":99,"isActive":true},
      {"id":"en-old","name":"Premier League","countryName":"England","season":"2025/2026","popularity":99,"isActive":false},
      {"id":"pl2","name":"Premier League 2","countryName":"England","season":"2026/2027","popularity":10,"isActive":true}]})";
  const auto list = goalapi::parse_leagues(leagues);
  REQUIRE(list.size() == 4);
  REQUIRE(goalapi::pick_league(list, *goalapi::league_hint("eng.1")) == "en");
  REQUIRE(goalapi::pick_league(list, *goalapi::league_hint("ita.1")).empty());
  const std::string ucl = R"({"data":[{"id":"cl","name":"UEFA Champions League","country":{"name":"eurocups"},"isActive":true}]})";
  REQUIRE(goalapi::pick_league(goalapi::parse_leagues(ucl), *goalapi::league_hint("uefa.champions")) == "cl");

  const std::string teams = R"({"success":true,"data":[{"id":"t-ars","name":"Arsenal"},{"id":"t-mun","name":"Manchester United"},{"name":"no id"}]})";
  const auto tl = goalapi::parse_teams(teams);
  REQUIRE(tl.size() == 2);
  REQUIRE(tl[1].key == "t-mun");
  REQUIRE(tl[1].id == goalapi::hash_id("t-mun"));
  REQUIRE(tl[1].code == "MUN");
}

TEST_CASE("goal api: fixture, form, lineups and players fill MatchInfo") {
  const std::string fixtures = R"({"success":true,"data":[
      {"id":"f-other","homeTeamId":"t-ars","awayTeamId":"t-che","homeTeamName":"Arsenal","awayTeamName":"Chelsea"},
      {"id":"f1","homeTeam":{"id":"t-cov","name":"Coventry City"},"awayTeam":{"id":"t-mun","name":"Manchester United"},
       "homeTeamSystem":"4-2-3-1","matchStatus":"SCHEDULED"}]})";
  MatchInfo m{};
  std::string key;
  REQUIRE(goalapi::find_fixture(fixtures, "t-mun", "t-cov", m, key));
  REQUIRE(key == "f1");
  REQUIRE(m.event_id == goalapi::hash_id("f1"));
  REQUIRE(std::string(m.team[0].name) == "Coventry City");
  REQUIRE(std::string(m.team[0].code) == "COV");
  REQUIRE(m.team[1].provider_id == goalapi::hash_id("t-mun"));
  REQUIRE(std::string(m.team[0].formation) == "4-2-3-1");
  REQUIRE_FALSE(goalapi::find_fixture(fixtures, "t-mun", "t-ars", m, key));

  const std::string fix = R"({"success":true,"data":{"id":"f1","matchStatus":"LIVE","matchPeriod":"SECOND_HALF",
      "matchElapsed":67,"homeTeamScore":"1","awayTeamScore":"2","awayTeamSystem":"3-4-2-1"}})";
  ProviderScore p;
  REQUIRE(goalapi::parse_fixture(fix, m, p));
  REQUIRE(p.state == 2);
  REQUIRE(p.score[0] == 1);
  REQUIRE(p.score[1] == 2);
  REQUIRE(std::string(m.team[1].formation) == "3-4-2-1");
  ProviderScore pre;
  REQUIRE(goalapi::parse_fixture(R"({"data":{"matchStatus":"SCHEDULED","homeTeamScore":null}})", m, pre));
  REQUIRE(pre.state == 1);
  REQUIRE(pre.score[0] == -1);

  const std::string results = R"({"data":[
      {"homeTeamId":"t-cov","awayTeamId":"x","homeTeamScore":"2","awayTeamScore":"0","kickoffUtc":"2026-11-01T15:00:00Z"},
      {"homeTeamId":"y","awayTeamId":"t-cov","homeTeamScore":"3","awayTeamScore":"1","kickoffUtc":"2026-11-08T15:00:00Z"},
      {"homeTeamId":"t-cov","awayTeamId":"z","homeTeamScore":"1","awayTeamScore":"1","kickoffUtc":"2026-10-25T15:00:00Z"},
      {"homeTeamId":"t-cov","awayTeamId":"q","homeTeamScore":null,"awayTeamScore":null,"kickoffUtc":"2026-12-20T15:00:00Z"}]})";
  REQUIRE(goalapi::parse_form(results, "t-cov") == "DWL");

  // Lineups: starters by lineupPosition (back to front), then the bench.
  const std::string lu = R"({"success":true,"data":{"hasLineups":true,"homeFormation":"4-2-3-1","awayFormation":"4-3-3",
      "home":{"startingLineups":[
        {"lineupPlayer":"Striker","lineupNumber":"9","lineupPosition":"11","playerPosition":"Forwards"},
        {"lineupPlayer":"Keeper","lineupNumber":"1","lineupPosition":"1","playerPosition":"Goalkeepers"},
        {"lineupPlayer":"RB","lineupNumber":"2","lineupPosition":"2","playerPosition":"Defenders"},
        {"lineupPlayer":"CB1","lineupNumber":"5","lineupPosition":"3","playerPosition":"Defenders"},
        {"lineupPlayer":"CB2","lineupNumber":"6","lineupPosition":"4","playerPosition":"Defenders"},
        {"lineupPlayer":"LB","lineupNumber":"3","lineupPosition":"5","playerPosition":"Defenders"},
        {"lineupPlayer":"DM1","lineupNumber":"4","lineupPosition":"6","playerPosition":"Midfielders"},
        {"lineupPlayer":"DM2","lineupNumber":"8","lineupPosition":"7","playerPosition":"Midfielders"},
        {"lineupPlayer":"RW","lineupNumber":"7","lineupPosition":"8","playerPosition":"Forwards"},
        {"lineupPlayer":"AM","lineupNumber":"10","lineupPosition":"9","playerPosition":"Midfielders"},
        {"lineupPlayer":"LW","lineupNumber":"11","lineupPosition":"10","playerPosition":"Forwards"}],
       "substitutes":[{"lineupPlayer":"Sub","lineupNumber":"14","lineupPosition":null,"playerPosition":"Midfielders"}]},
      "away":{"startingLineups":[],"substitutes":[]}}})";
  REQUIRE(goalapi::parse_lineups(lu, m));
  REQUIRE(m.lineup_ok == 1);
  REQUIRE(m.team[0].n == 12);
  REQUIRE(m.team[0].squad[11].starter == 0);
  REQUIRE(std::string(m.team[0].squad[1].pos) == "GK");
  XiSpot xi[11];
  REQUIRE(layout_xi(m.team[0], xi) == 11);
  REQUIRE(std::string(m.team[0].squad[xi[0].idx].name) == "Keeper");
  // The wide forwards sit in the row of three, the striker alone up front.
  REQUIRE(std::string(m.team[0].squad[xi[10].idx].name) == "Striker");
  REQUIRE(std::string(m.team[0].squad[xi[7].idx].name) == "RW");
  REQUIRE(std::string(m.team[0].squad[xi[9].idx].name) == "LW");
  REQUIRE(m.team[1].n == 0);  // no lineup for the away side yet

  // Season stats onto the lineup by shirt number; the lineup's name stays.
  const std::string players = R"({"success":true,"data":[
      {"name":"Full Striker Name","number":"9","type":"Forwards","injured":"No","matchPlayed":"14","goals":"8","assists":2,"shotsTotal":"31"},
      {"name":"Injured Guy","number":"23","type":"Defenders","injured":"Yes"}]})";
  REQUIRE(goalapi::parse_players(players, m.team[0]));
  REQUIRE(m.team[0].n == 12);  // lineup out: nobody added
  REQUIRE(std::string(m.team[0].squad[0].name) == "Striker");
  REQUIRE(m.team[0].squad[0].goals == 8);
  REQUIRE(m.team[0].squad[0].assists == 2);
  REQUIRE(m.team[0].squad[0].starter == 1);
  TeamInfo pre_t{};
  REQUIRE(goalapi::parse_players(players, pre_t));
  REQUIRE(pre_t.n == 2);
  REQUIRE(pre_t.squad[1].out == 1);
  REQUIRE(std::string(pre_t.squad[1].pos) == "DEF");
}

TEST_CASE("goal api: events give goals, cards and substitutions") {
  MatchInfo m{};
  m.team[0].n = 2;
  std::snprintf(m.team[0].squad[0].name, sizeof(m.team[0].squad[0].name), "%s", "Starter A");
  m.team[0].squad[0].starter = 1;
  std::snprintf(m.team[0].squad[1].name, sizeof(m.team[0].squad[1].name), "%s", "Bench B");
  // Grouped, as GET /fixtures/{id}/events returns it.
  const std::string ev = R"({"success":true,"fixtureId":"f1","data":[],"grouped":{
      "goals":[{"time":"23","type":"Goal","score":"1 - 0","homeScorer":"Starter A","awayScorer":null,"info":null},
               {"time":"45+2","type":"Goal","score":"1 - 1","homeScorer":null,"awayScorer":"Away Nine","info":"Penalty"},
               {"time":"80","type":"Goal","score":"1 - 2","homeScorer":"Own Goaler","awayScorer":null,"info":"Own Goal"}],
      "cards":[{"time":"30","type":"Yellow Card","homeScorer":null,"awayScorer":"Away Five"},
               {"time":"88","type":"Red Card","homeScorer":"Starter A","awayScorer":null},
               {"time":"89","type":"card","homeScorer":"Nobody"}],
      "substitutions":[{"time":"60","type":"Substitution","homeScorer":"Starter A","homeAssist":"Bench B"},
                       {"time":"70","type":"subst","awayScorer":"Off Guy | On Guy"}],
      "other":[]}})";
  const goalapi::Events e = goalapi::parse_events(ev, m);
  REQUIRE(e.goals.size() == 3);
  REQUIRE(e.goals[0].side == 0);
  REQUIRE(std::string(e.goals[0].name) == "Starter A");
  REQUIRE(e.goals[0].kind == kGoalOpen);
  REQUIRE(e.goals[1].side == 1);
  REQUIRE(e.goals[1].minute == 47);
  REQUIRE(e.goals[1].kind == kGoalPenalty);
  REQUIRE(e.goals[2].side == 1);  // the score says the away side went up
  REQUIRE(e.goals[2].own_goal == 1);
  REQUIRE(e.bookings.cards.size() == 2);  // the colourless one is dropped
  REQUIRE(e.bookings.cards[0].color == kCardYellow);
  REQUIRE(e.bookings.cards[0].side == 1);
  REQUIRE(std::string(e.bookings.cards[0].name) == "Away Five");
  REQUIRE(e.bookings.cards[1].color == kCardRed);
  REQUIRE(e.bookings.cards[1].minute == 88);
  REQUIRE(e.bookings.subs.size() == 2);
  // The starter went off, whichever field held him.
  REQUIRE(std::string(e.bookings.subs[0].off) == "Starter A");
  REQUIRE(std::string(e.bookings.subs[0].on) == "Bench B");
  REQUIRE(e.bookings.subs[1].side == 1);
  REQUIRE(std::string(e.bookings.subs[1].off) == "Off Guy");
  REQUIRE(std::string(e.bookings.subs[1].on) == "On Guy");
  REQUIRE_FALSE(e.raw_card.empty());
  ProviderScore p;
  goalapi::add_plays(e, p);
  REQUIRE(p.n == 3);

  // Not grouped: the type decides.
  const std::string flat = R"({"data":[{"time":"10","type":"yellowcard","homeFault":"Starter A"},
      {"time":"12","homeScorer":"Starter A","score":"1-0"},{"time":"50","type":"substitution","awayScorer":"X | Y"}]})";
  const goalapi::Events f = goalapi::parse_events(flat, m);
  REQUIRE(f.goals.size() == 1);
  REQUIRE(f.bookings.cards.size() == 1);
  REQUIRE(f.bookings.cards[0].color == kCardYellow);
  REQUIRE(std::string(f.bookings.cards[0].name) == "Starter A");
  REQUIRE(f.bookings.subs.size() == 1);
  REQUIRE(goalapi::parse_events("{bad", m).goals.empty());
}

TEST_CASE("goal api: full-time team statistics") {
  MatchInfo m{};
  const std::string st = R"({"success":true,"data":{"hasStatistics":true,"match":{"fullTime":[
      {"type":"Ball Possession","home":"58%","away":"42%"},{"type":"Passes Total","home":"512","away":"377"},
      {"type":"Passes Accurate","home":"451","away":""},{"type":"Shots Total","home":"14","away":"9"}],
      "firstHalf":[],"secondHalf":[]},"players":{"home":[],"away":[]}}})";
  REQUIRE(goalapi::parse_statistics(st, m));
  REQUIRE(std::abs(m.team[0].post.possession_pct - 58.f) < 0.01f);
  REQUIRE(m.team[1].post.passes == 377);
  REQUIRE(m.team[0].post.passes_ok == 451);
  REQUIRE(m.team[1].post.passes_ok == -1);  // empty: not recorded
  REQUIRE(m.team[0].post.shots == 14);
}

TEST_CASE("win probability: odds fit and live update") {
  using namespace touchfc;
  REQUIRE(std::fabs(moneyline_prob(100.f) - 0.5f) < 1e-6f);
  REQUIRE(std::fabs(moneyline_prob(-200.f) - 2.f / 3.f) < 1e-6f);
  REQUIRE(std::fabs(moneyline_prob(300.f) - 0.25f) < 1e-6f);
  // Fit goal means to 1X2 odds and get the odds back.
  const float p[3] = {0.5f, 0.26f, 0.24f};
  float lh, la;
  fit_goal_means(p, lh, la);
  REQUIRE(lh > la);
  const Outcome o = poisson_outcome(lh, la);
  REQUIRE(std::fabs(o.home - p[0]) < 0.01f);
  REQUIRE(std::fabs(o.draw - p[1]) < 0.01f);
  REQUIRE(std::fabs(o.away - p[2]) < 0.01f);
  // Kick-off is the pre-match line; a lead late on is close to a win.
  WinInput in;
  in.pre_h = lh;
  in.pre_a = la;
  REQUIRE(std::fabs(live_outcome(in).home - p[0]) < 0.01f);
  in.minute = 85.f;
  in.goals_a = 1;
  const Outcome late = live_outcome(in);
  REQUIRE(late.away > 0.8f);
  REQUIRE(std::fabs(late.home + late.draw + late.away - 1.f) < 1e-4f);
  // Full time: settled.
  in.minute = 200.f;
  REQUIRE(live_outcome(in).away > 0.999f);
  // Level at half time: a red card for the home side helps the away side.
  in.minute = 45.f;
  in.goals_a = 0;
  const Outcome level = live_outcome(in);
  in.reds_h = 1;
  REQUIRE(live_outcome(in).away > level.away);
  // The side making more chances gains.
  in.reds_h = 0;
  in.seen_min = 40.f;
  in.xg_h = 0.2f;
  in.xg_a = 1.8f;
  REQUIRE(live_outcome(in).away > level.away);
}

TEST_CASE("espn summary: odds and league table") {
  using namespace touchfc;
  const std::string body = R"({
    "odds": [{"provider": {"name": "DraftKings"}, "homeTeamOdds": {"moneyLine": 125},
              "awayTeamOdds": {"moneyLine": 205}, "drawOdds": {"moneyLine": 270.0}}],
    "standings": {"header": "English Premier League Standings", "groups": [{"standings": {"entries": [
      {"team": "Manchester City", "id": "382", "stats": [{"name": "rank", "value": 1.0}, {"name": "points", "value": 21.0},
        {"name": "gamesPlayed", "value": 8.0}, {"name": "wins", "value": 7.0}, {"name": "ties", "value": 0.0},
        {"name": "losses", "value": 1.0}, {"name": "pointDifferential", "value": 11.0}]},
      {"team": "Chelsea", "id": "363", "stats": [{"name": "rank", "value": 2.0}, {"name": "points", "value": 18.0},
        {"name": "pointDifferential", "value": -2.0}]}]}}]}
  })";
  MatchInfo m;
  m.team[0].provider_id = 363;
  REQUIRE(espn::parse_summary(body, m));
  REQUIRE(m.odds_ok == 1);
  REQUIRE(std::strcmp(m.odds_by, "DraftKings") == 0);
  REQUIRE(std::fabs(m.odds_p[0] + m.odds_p[1] + m.odds_p[2] - 1.f) < 1e-5f);
  REQUIRE(m.odds_p[0] > m.odds_p[2]);
  REQUIRE(m.table_n == 2);
  REQUIRE(std::strcmp(m.table_name, "English Premier League") == 0);
  REQUIRE(m.table[0].id == 382);
  REQUIRE(m.table[0].pts == 21);
  REQUIRE(m.table[0].w == 7);
  REQUIRE(m.table[0].gd == 11);
  REQUIRE(m.table[1].gd == -2);
  // Kept: a later (in-play) price does not replace the pre-match one.
  const float before = m.odds_p[0];
  std::string later = body;
  later.replace(later.find("125"), 3, "-500");
  REQUIRE(espn::parse_summary(later, m));
  REQUIRE(m.odds_p[0] == before);
}
