#include "pipeline.hpp"

#include "log.hpp"
#include "marker.hpp"
#include "threads_win.hpp"

#include "touchfc/pitch_control.hpp"
#include "touchfc/pitch_landmarks.hpp"
#include "touchfc/possession.hpp"

#include "touchfc/frame_check.hpp"
#include "touchfc/time.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace touchfc {

// SeqLock default-constructs to zero words; seed the in-class defaults.
Pipeline::Pipeline(FramePool& pool) : pool_(pool) { config_.store(Config{}); }

Pipeline::~Pipeline() { join(); }

void Pipeline::start(FrameSource& source, HdrSink& sink, Detector& detector, bool pin,
                      PitchModel* pitch) {
  source_ = &source;
  sink_ = &sink;
  detector_ = &detector;
  pitch_ = pitch;
  live_ = source.is_live();
  pin_ = pin;
  stop_.store(false, std::memory_order_relaxed);
  t1_done_.store(false, std::memory_order_relaxed);
  t2_done_.store(false, std::memory_order_relaxed);
  t3_done_.store(false, std::memory_order_relaxed);
  // M15 buffers: ~155 MB ring, two ~145 MB clips (50 fps). Allocated here, before the threads.
  // Short of memory: run on without mini replay rather than fail the start.
  bool mem_ok = thumb_ring_.allocate();
  for (auto& c : clips_) mem_ok = mem_ok && c.allocate();
  if (!mem_ok) {
    thumb_ring_.release();
    for (auto& c : clips_) c.px.reset();
    log_line("mini replay off: not enough free memory for its buffers (~450 MB)");
  }
  thumb_scaler_.prepare(static_cast<int>(pool_.width()), static_cast<int>(pool_.height()));
  t1_ = std::thread([this] { run_t1(); });
  t2_ = std::thread([this] { run_t2(); });
  t3_ = std::thread([this] { run_t3(); });
  t6_ = std::thread([this] { run_t6(); });
}

void Pipeline::request_stop() {
  stop_.store(true, std::memory_order_release);
  if (source_) source_->request_stop();
  to_infer_.wake();
  to_track_.wake();
  to_present_.wake();
  commands_.wake();
  live_in_wake_.notify();
  pool_wake_.notify();
}

void Pipeline::join() {
  if (!t1_.joinable() && !t2_.joinable() && !t3_.joinable() && !t6_.joinable()) return;
  request_stop();
  if (t1_.joinable()) t1_.join();
  if (t2_.joinable()) t2_.join();
  if (t3_.joinable()) t3_.join();
  if (t6_.joinable()) t6_.join();
  {
    std::string s = "pitch: valid " + std::to_string(pitch_valid_frames_) + " of " + std::to_string(pitch_frames_) +
                    " frames; fits";
    for (int i = 0; i < kFitRejectCount; ++i)
      if (reject_n_[i]) s += std::string(" ") + fit_reject_name(static_cast<FitReject>(i)) + " " + std::to_string(reject_n_[i]);
    if (mirror_n_) s += "; mirrored ids fixed " + std::to_string(mirror_n_);
    s += "; camera fits kept " + std::to_string(camera_fit_n_) + ", camera samples " + std::to_string(cam_prior_.samples());
    if (jump_take_n_) s += "; jumps taken (old fit off the lines) " + std::to_string(jump_take_n_);
    if (cut_drop_n_) s += "; fits dropped at a cut " + std::to_string(cut_drop_n_);
    log_line(s);
  }
  if (kit_frames_[0]) {
    char s[260];
    std::snprintf(s, sizeof(s),
                  "teams: source %u; %u frames, %u not wide or dead; %d shirt samples, %u solves, last sep %.1f "
                  "share %.2f; direction %.0f s of evidence, B - A %.1f m",
                  static_cast<unsigned>(seed_src_), kit_frames_[0], kit_frames_[1], kits_.n, kit_frames_[2],
                  kits_.last_sep, kits_.last_share, dir_w_, dir_ema_);
    log_line(s);
  }
  if (thumb_ring_.written())
    log_line("mini replay: " + std::to_string(thumb_ring_.written()) + " thumbnails, " +
             std::to_string(static_cast<double>(thumb_ns.load()) / 1.0e6) + " ms each");
  drain_ring(to_infer_);
  drain_ring(to_track_);
  drain_ring(to_present_);
  for (;;) {
    const std::uint32_t slot = live_in_.take();
    if (slot == Mailbox::kEmpty) break;
    pool_.release(slot);
  }
  for (;;) {
    const std::uint32_t slot = live_present_.take();
    if (slot == Mailbox::kEmpty) break;
    pool_.release(slot);
  }
}

void Pipeline::release_presented(std::uint32_t slot) noexcept {
  pool_.release(slot);
  pool_wake_.notify();
}

void Pipeline::drain_ring(BlockingSpsc<std::uint32_t, kDepth>& ring) {
  std::uint32_t slot = 0;
  while (ring.try_pop(slot)) pool_.release(slot);
}

void Pipeline::note(int producer, FrameId frame, Stage stage, TimeNs begin, TimeNs end) noexcept {
  if (begin <= 0 || end < begin) return;
  TelemetrySample sample;
  sample.frame = frame;
  sample.stage = static_cast<std::uint8_t>(stage);
  sample.t_begin = begin;
  sample.t_end = end;
  telemetry_.push(producer, sample);
}

void Pipeline::run_t1() {
  if (pin_) pin_current_thread_to_one_ccd();
  set_pipeline_thread();
  while (!stop_.load(std::memory_order_acquire)) {
    int index = -1;
    while (index < 0 && !stop_.load(std::memory_order_acquire)) {
      index = pool_.try_acquire();
      if (index >= 0) break;
      const std::uint32_t seen = pool_wake_.load();
      index = pool_.try_acquire();
      if (index >= 0) break;
      pool_wake_.wait_from(seen, 64);
    }
    if (index < 0) break;

    FrameSlot& slot = pool_.slot(static_cast<std::uint32_t>(index));
    slot.meta = {};
    slot.det_count = 0;
    slot.meta.width = pool_.width();
    slot.meta.height = pool_.height();
    if (!source_->decode_into(slot)) {
      pool_.release(static_cast<std::uint32_t>(index));
      pool_wake_.notify();
      break;
    }
    if (slot.meta.t_capture == 0) slot.meta.t_capture = now_ns();
    slot.meta.id = next_id_++;
    const std::uint64_t hash =
        hash_bytes_stride(slot.bgra.get(), static_cast<std::size_t>(slot.meta.height) * slot.stride, 64);
    if (have_hash_ && hash == last_hash_) {
      slot.meta.flags = static_cast<std::uint8_t>(slot.meta.flags | kFlagDeduped);
      dedupes.fetch_add(1, std::memory_order_relaxed);
    }
    have_hash_ = true;
    last_hash_ = hash;
    if (looks_black_bgra(slot.bgra.get(), slot.meta.width, slot.meta.height, slot.stride)) {
      slot.meta.flags = static_cast<std::uint8_t>(slot.meta.flags | kFlagBlack);
      black_frames.fetch_add(1, std::memory_order_relaxed);
    }
    write_thumb(slot);
    slot.meta.t_pre_done = now_ns();
    note(0, slot.meta.id, Stage::Preprocess, slot.meta.t_capture, slot.meta.t_pre_done);

    if (live_) {
      const std::uint32_t displaced = live_in_.publish(static_cast<std::uint32_t>(index));
      live_in_wake_.notify();
      if (displaced != Mailbox::kEmpty) {
        pool_.release(displaced);
        drops.fetch_add(1, std::memory_order_relaxed);
        pool_wake_.notify();
      }
    } else if (!to_infer_.push_wait(static_cast<std::uint32_t>(index), stop_)) {
      pool_.release(static_cast<std::uint32_t>(index));
      break;
    }
  }
  t1_done_.store(true, std::memory_order_release);
  to_infer_.wake();
  live_in_wake_.notify();
}

void Pipeline::run_t2() {
  if (pin_) pin_current_thread_to_one_ccd();
  set_pipeline_thread();
  for (;;) {
    std::uint32_t index = 0;
    if (live_) {
      index = live_in_.take();
      if (index == Mailbox::kEmpty) {
        if (t1_done_.load(std::memory_order_acquire) || stop_.load(std::memory_order_acquire)) {
          index = live_in_.take();
          if (index == Mailbox::kEmpty) break;
        } else {
          const std::uint32_t seen = live_in_wake_.load();
          index = live_in_.take();
          if (index == Mailbox::kEmpty) {
            live_in_wake_.wait_from(seen, 32);
            continue;
          }
        }
      }
    } else if (!to_infer_.pop_until(index, t1_done_)) {
      break;
    }

    FrameSlot& slot = pool_.slot(index);
    const TimeNs begin = slot.meta.t_pre_done;
    slot.kp_fresh = 0;
    slot.kp_n = 0;
    const Config cfg = config_.load();
    if (detector_) {
      detector_->configure(std::min(cfg.conf_player, cfg.conf_ball), cfg.nms_iou);
      detector_->run(slot);
    }
    SceneParams sp;
    sp.margin = cfg.green_margin;
    sp.min_green = cfg.green_min;
    sp.wide_frac = cfg.scene_wide_frac;
    sp.mid_frac = cfg.scene_mid_frac;
    sp.close_frac = cfg.scene_close_frac;
    slot.scene = static_cast<std::uint8_t>(classify_scene_bgra(slot.bgra.get(), slot.meta.width,
                                                               slot.meta.height, slot.stride, sp, &slot.green_frac));
    // Keypoints on every kp_interval-th wide frame, and close ones with
    // kp_close: set pieces and tight goal views often read close on grass
    // share. The fit checks turn away close-ups with no pitch to fit.
    const bool kp_scene = slot.scene == static_cast<std::uint8_t>(Scene::Wide) ||
                          (cfg.kp_close && slot.scene == static_cast<std::uint8_t>(Scene::Close));
    if (pitch_ && kp_scene) {
      const std::uint32_t every = cfg.kp_interval ? cfg.kp_interval : 1u;
      if (slot.meta.id % every == 0) {
        const float kc = pitch_->rfdetr_head() ? cfg.conf_keypoint_detr : cfg.conf_keypoint;
        const float kp_conf = kc > 0.f ? kc : 0.40f;
        pitch_->run(slot, kp_conf);
      }
    }
    slot.meta.t_inf_done = now_ns();
    note(1, slot.meta.id, Stage::Inference, begin, slot.meta.t_inf_done);
    if (live_) {
      if (!to_track_.try_push(index)) {
        pool_.release(index);
        drops.fetch_add(1, std::memory_order_relaxed);
        pool_wake_.notify();
      }
    } else if (!to_track_.push_wait(index, stop_)) {
      pool_.release(index);
      break;
    }
  }
  std::uint32_t leftover = 0;
  while (to_infer_.try_pop(leftover)) pool_.release(leftover);
  t2_done_.store(true, std::memory_order_release);
  to_track_.wake();
}

void Pipeline::update_possession(FrameSlot& slot) {
  const Config cfg = config_.load();
  const float limit = cfg.poss_dist_m > 0.f ? cfg.poss_dist_m : 1.5f;
  int ball = -1;
  float best_score = -1.f;
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    if (slot.dets[i].class_id != 3 || slot.dets[i].score <= best_score) continue;
    best_score = slot.dets[i].score;
    ball = static_cast<int>(i);
  }
  // Dead ball: no holder, so an open spell closes and none starts.
  const bool have = !play_dead_ && ball >= 0 && slot.pitch_ok[static_cast<std::uint32_t>(ball)];
  float bx = 0, by = 0;
  if (have) {
    bx = slot.pitch_x[static_cast<std::uint32_t>(ball)];
    by = slot.pitch_y[static_cast<std::uint32_t>(ball)];
  }
  float best_d = 1e9f;
  float team_d[2] = {1e9f, 1e9f};  // nearest of each team, squared
  std::uint16_t track = 0;
  std::uint8_t team = 0;
  if (have) {
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      if (slot.dets[i].class_id == 3 || slot.dets[i].track_id == 0 || slot.det_team[i] == 0 || !slot.pitch_ok[i])
        continue;
      const float dx = slot.pitch_x[i] - bx;
      const float dy = slot.pitch_y[i] - by;
      const float d = dx * dx + dy * dy;
      if (slot.det_team[i] == 1 || slot.det_team[i] == 2)
        team_d[slot.det_team[i] - 1] = std::fmin(team_d[slot.det_team[i] - 1], d);
      if (d < best_d) {
        best_d = d;
        track = slot.dets[i].track_id;
        team = slot.det_team[i];
      }
    }
  }
  if (poss_t0_ == 0) poss_t0_ = last_track_t_ns_;
  const float dist = track != 0 ? std::sqrt(best_d) : 99.f;
  const PossOut out = step_possession(poss_, have, bx, by, track, team, dist, limit, last_track_t_ns_, poss_t0_);
  if (out.emitted) log_event(out.event);

  // M13 events. The holder must be within poss_dist_m; pressure is the
  // nearest opponent to the holder.
  if (!play_dead_) {
    EventParams ep;
    ep.pass_min_dist_m = cfg.pass_min_dist_m;
    ep.ball_flight_min_mps = cfg.ball_flight_min_mps;
    ep.shot_speed_mps = cfg.shot_speed_mps;
    ep.shot_zone_m = cfg.shot_zone_m;
    ep.shot_end_m = cfg.shot_end_m;
    ep.shot_blind_m = cfg.shot_blind_m;
    ep.min_shot_xg = cfg.min_shot_xg;
    ep.key_pass_window_s = cfg.key_pass_window_s;
    ep.key_pass_cooldown_s = cfg.key_pass_cooldown_s;
    ep.pass_leniency = 0.01f * static_cast<float>(cfg.pass_leniency_pct);
    ep.pass_cooldown_s = cfg.pass_cooldown_s;
    ep.attack_dir = attack_dir.load(std::memory_order_relaxed);
    ep.rating_pass_k = cfg.rating_pass_k;
    ep.rating_press_mult = cfg.rating_press_mult;
    ep.rating_press_m = cfg.rating_press_m;
    ep.rating_pass_floor = cfg.rating_pass_floor;
    ep.rating_loss_k = cfg.rating_loss_k;
    ep.rating_loss_base = cfg.rating_loss_base;
    ep.rating_int = cfg.rating_int;
    ep.rating_shot = cfg.rating_shot;
    ep.rating_goal = cfg.rating_goal;
    EventFrame f;
    f.t_s = play_t_s_;
    f.ball = have;
    f.bx = bx;
    f.by = by;
    f.poss_dist_m = limit;
    f.nearest_m = track != 0 ? std::sqrt(best_d) : 99.f;
    for (int k = 0; k < 2; ++k) f.team_ball_m[k] = team_d[k] < 1e8f ? std::sqrt(team_d[k]) : 99.f;
    if (f.nearest_m <= limit) {
      f.holder = track;
      f.team = team;
      float hx = 0.f, hy = 0.f;
      for (std::uint32_t i = 0; i < slot.det_count; ++i)
        if (slot.dets[i].track_id == track) {
          hx = slot.pitch_x[i];
          hy = slot.pitch_y[i];
        }
      for (std::uint32_t i = 0; i < slot.det_count; ++i) {
        if (!slot.pitch_ok[i] || slot.det_team[i] == 0 || slot.det_team[i] == team) continue;
        f.opp_dist_m = std::fmin(f.opp_dist_m, std::hypot(slot.pitch_x[i] - hx, slot.pitch_y[i] - hy));
        if (slot.dets[i].class_id <= 1)
          f.pressure += xg_pressure(slot.pitch_x[i], slot.pitch_y[i], slot.dets[i].class_id == 1, hx, hy,
                                    (team == 2 ? -ep.attack_dir : ep.attack_dir) >= 0 ? 52.5f : -52.5f);
      }
    }
    const float dt = last_event_t_s_ >= 0.f ? play_t_s_ - last_event_t_s_ : 0.f;
    last_event_t_s_ = play_t_s_;
    Event evs[4];
    const TeamStats before = events_.team_stats();
    const int n = events_.step(f, dt, evs, ep);
    const TeamStats& after = events_.team_stats();
    const bool key = after.key_passes[0] + after.key_passes[1] != before.key_passes[0] + before.key_passes[1];
    flow_.set_bin(flow_bin());
    for (int k = 0; k < n; ++k) {
      log_event(evs[k]);
      if (evs[k].type == EventType::Shot) {
        const float xg = events_.last_shot_xg();
        request_clip(play_t_s_, &evs[k], 1, xg);
        flow_.shot(evs[k].team, xg);
        push_feed(FeedKind::Shot, evs[k].team, xg);
        ocr_fast_until_ = last_track_t_ns_ + 40000000000LL;  // a goal may follow
      } else if (evs[k].type == EventType::Pass) {
        const bool ok = evs[k].result == EventResult::Success;
        flow_.pass(evs[k].team, evs[k].sx, evs[k].sy, evs[k].ex, evs[k].ey, ok, ep.attack_dir >= 0 ? 1 : -1);
        // Only a chance worth replaying: at least replay_kp_min_xg.
        if (key && ok && events_.last_key_xg() >= cfg.replay_kp_min_xg)
          request_clip(play_t_s_, &evs[k], 0, events_.last_key_xg());
      }
    }
    for (std::uint8_t t = 1; t <= 2; ++t) {
      if (after.key_passes[t - 1] != before.key_passes[t - 1]) {
        flow_.key_pass(t, events_.last_key_xg());
        push_feed(FeedKind::KeyPass, t, events_.last_key_xg());
      }
      if (after.recoveries[t - 1] != before.recoveries[t - 1]) push_feed(FeedKind::Turnover, t);
      if (after.high_rec[t - 1] != before.high_rec[t - 1]) flow_.high_win(t);
    }
    update_flow(slot, cfg, dt, f.holder ? f.team : 0, have, bx, by);
  }
  slot.team_stats = events_.team_stats();
  const TrackStats* hs = slot.poss_track ? events_.track(slot.poss_track) : nullptr;
  slot.holder_rating = hs ? hs->rating : 0.f;
  slot.holder_passes = hs ? hs->passes : 0;
  slot.holder_passes_ok = hs ? hs->passes_ok : 0;
  slot.holder_shots = hs ? hs->shots : 0;
  slot.ball_ok = have ? 1 : 0;
  slot.ball_x = bx;
  slot.ball_y = by;
  slot.poss_team = poss_.held ? poss_.team : 0;
  slot.poss_track = poss_.held ? poss_.track : 0;
  slot.poss_spell_s = poss_.held ? static_cast<float>(last_track_t_ns_ - poss_.start_ns) * 1e-9f : 0.f;
}

// M18. The minute on the momentum chart: the scorebug clock, carried forward
// on the play clock between reads (at most 15 s, so a hidden scorebug or half
// time does not run it on); without a scorebug, minutes since the first frame.
int Pipeline::flow_bin() const noexcept {
  if (clock_ref_ms_ < 0) return static_cast<int>(play_t_s_ / 60.f);
  const float ahead = std::clamp(play_t_s_ - clock_ref_t_, 0.f, 15.f);
  return static_cast<int>((static_cast<float>(clock_ref_ms_) + ahead * 1000.f) / 60000.f);
}

void Pipeline::push_feed(FeedKind kind, std::uint8_t team, float xg) noexcept {
  FeedItem it;
  it.kind = kind;
  it.team = team;
  it.xg = xg;
  feed_.try_push(it);  // full: present is not drawing; the news is dropped
}

// In play only. Possession weighted by xT into the minute's bin, and the two
// back lines from the players the picture shows.
void Pipeline::update_flow(const FrameSlot& slot, const Config& cfg, float dt, std::uint8_t team, bool have,
                           float bx, float by) {
  const int dir = attack_dir.load(std::memory_order_relaxed) >= 0 ? 1 : -1;
  if (have && team) flow_.possession(dt, team, bx, by, dir);
  if (!slot.pitch_valid) return;
  // Pitch x range in view, from the picture's left and right edges at 60% height.
  const float W = static_cast<float>(slot.meta.width), H = static_cast<float>(slot.meta.height);
  float x0, y0, x1, y1;
  if (!apply_homography(calib_.current(), 0.f, 0.6f * H, x0, y0) ||
      !apply_homography(calib_.current(), W, 0.6f * H, x1, y1))
    return;
  if (x0 > x1) std::swap(x0, x1);
  LinePlayer ps[32];
  int n = 0;
  for (std::uint32_t i = 0; i < slot.det_count && n < 32; ++i) {
    const std::uint8_t t = slot.det_team[i];
    if ((t != 1 && t != 2) || !slot.pitch_ok[i] || slot.dets[i].class_id >= 2) continue;
    ps[n++] = {slot.pitch_x[i], slot.pitch_y[i], t, static_cast<std::uint8_t>(slot.dets[i].class_id == 1 ? 1 : 0)};
  }
  flow_.line(dt, ps, n, dir, x0, x1, cfg.line_high_m);
}

void Pipeline::write_spadl(const char* path) const {
  if (path == nullptr || path[0] == '\0') return;
  std::FILE* f = std::fopen(path, "wb");
  if (f == nullptr) return;
  std::fputs(kSpadlHeader, f);
  const int dir = attack_dir.load(std::memory_order_relaxed) >= 0 ? 1 : -1;
  for (int i = 0; i < poss_n_; ++i) {
    char row[256];
    format_spadl_row(row, static_cast<int>(sizeof(row)), poss_events_[i], dir);
    std::fputs(row, f);
  }
  std::fclose(f);
}

void Pipeline::assign_teams(FrameSlot& slot, const Config& cfg) {
  for (std::uint32_t i = 0; i < slot.det_count; ++i) slot.det_team[i] = 0;
  Lab det_lab[kMaxDetections];
  bool det_lab_ok[kMaxDetections]{};
  // Shirt colours first, then the light: each player's grass against the
  // frame's median grass, so sun and shade do not split a kit in two.
  ShirtSample raw[kMaxDetections];
  float grass[kMaxDetections];
  int ng = 0;
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    const Detection& d = slot.dets[i];
    if (d.class_id == 3) continue;
    if (!torso_sample(slot.bgra.get(), slot.stride, slot.meta.width, slot.meta.height, d.x, d.y, d.w, d.h,
                      raw[i], cfg.green_margin, cfg.green_min, cfg.team_min_px))
      continue;
    det_lab_ok[i] = true;
    if (raw[i].grass_luma > 0.f) grass[ng++] = raw[i].grass_luma;
  }
  float frame_grass = -1.f;
  if (cfg.team_light_norm && ng >= 3) {
    std::nth_element(grass, grass + ng / 2, grass + ng);
    frame_grass = grass[ng / 2];
  }
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    if (!det_lab_ok[i]) continue;
    const Detection& d = slot.dets[i];
    const Lab sample = shirt_lab(raw[i], light_gain(frame_grass, raw[i].grass_luma));
    det_lab[i] = sample;
    if (d.track_id == 0) continue;
    for (auto& t : tracker_.tracks) {
      if (t.id != d.track_id) continue;
      if (t.lab_n == 0) t.lab = sample;
      else {
        t.lab.L = 0.8f * t.lab.L + 0.2f * sample.L;
        t.lab.a = 0.8f * t.lab.a + 0.2f * sample.a;
        t.lab.b = 0.8f * t.lab.b + 0.2f * sample.b;
      }
      if (t.lab_n < 60000) ++t.lab_n;
      break;
    }
  }
  if (seed_req_id_ != 0) {
    for (auto& t : tracker_.tracks) {
      if (t.id != seed_req_id_) continue;
      const int s = seed_req_team_ - 1;
      // A click against the found order swaps the teams instead of giving
      // both seeds the same kit.
      if (seed_ok_[0] && seed_ok_[1] && lab_dist(t.lab, seed_[1 - s]) < lab_dist(t.lab, seed_[s])) swap_teams();
      seed_[s] = t.lab;
      seed_ok_[s] = true;
      t.team = seed_req_team_;
      t.team_lock = true;
      seed_src_ = 3;
      team_source.store(3, std::memory_order_relaxed);
      break;
    }
    seed_req_id_ = 0;
  }
  auto_kits(slot, cfg);
  if (seed_ok_[0] || seed_ok_[1]) {
    for (auto& t : tracker_.tracks) {
      if (t.id == 0 || t.team_lock || t.class_id == 3) continue;
      t.team = static_cast<std::uint8_t>(nearest_team(t.lab, seed_[0], seed_ok_[0], seed_[1], seed_ok_[1], cfg.team_max_dist));
    }
  }
  // Every visible box on a team except one spare: the box the model calls a
  // referee, else the one least like both kits (if past team_max_dist).
  // Boxes not yet tracked are forced too (their team goes straight to
  // det_team); one with no torso sample takes the nearest teamed box's team.
  if (cfg.team_force && seed_ok_[0] && seed_ok_[1]) {
    auto track_of = [&](std::uint16_t id) -> Track* {
      if (id == 0) return nullptr;
      for (auto& t : tracker_.tracks)
        if (t.id == id) return &t;
      return nullptr;
    };
    int spare = -1;
    float spare_d = cfg.team_max_dist;
    bool spare_ref = false;
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      const Detection& d = slot.dets[i];
      if (d.class_id == 3) continue;
      const Track* t = track_of(d.track_id);
      if (t && t->team != 0) continue;
      const bool has = t ? true : det_lab_ok[i];
      const Lab lab = t ? t->lab : det_lab[i];
      const float dist = has ? std::fmin(lab_dist(lab, seed_[0]), lab_dist(lab, seed_[1])) : 0.f;
      const bool ref = d.class_id == 2;
      if ((ref && !spare_ref) || (ref == spare_ref && dist > spare_d)) {
        spare = static_cast<int>(i);
        spare_d = dist;
        spare_ref = ref;
      }
    }
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      const Detection& d = slot.dets[i];
      if (static_cast<int>(i) == spare || d.class_id == 3) continue;
      Track* t = track_of(d.track_id);
      if (t) {
        if (t->team == 0 && t->class_id != 3)
          t->team = static_cast<std::uint8_t>(nearest_team(t->lab, seed_[0], true, seed_[1], true));
      } else if (det_lab_ok[i]) {
        slot.det_team[i] = static_cast<std::uint8_t>(nearest_team(det_lab[i], seed_[0], true, seed_[1], true));
      }
    }
    // Untracked and no sample: nearest box (image) that has a team.
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      const Detection& d = slot.dets[i];
      if (static_cast<int>(i) == spare || d.class_id == 3 || d.track_id != 0 || det_lab_ok[i]) continue;
      float best = 1e30f;
      for (std::uint32_t j = 0; j < slot.det_count; ++j) {
        if (j == i || slot.dets[j].class_id == 3) continue;
        const Track* t = track_of(slot.dets[j].track_id);
        const std::uint8_t team = t ? t->team : slot.det_team[j];
        if (team != 1 && team != 2) continue;
        const float dx = slot.dets[j].x - d.x, dy = slot.dets[j].y - d.y;
        if (dx * dx + dy * dy < best) {
          best = dx * dx + dy * dy;
          slot.det_team[i] = team;
        }
      }
    }
  }
  for (auto& t : tracker_.tracks) {
    if (t.id == 0 || t.hits != 1 || t.team != 0) continue;
    float px = 0, py = 0;
    bool have = false;
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      if (slot.dets[i].track_id != t.id || !slot.pitch_ok[i]) continue;
      px = slot.pitch_x[i];
      py = slot.pitch_y[i];
      have = true;
      break;
    }
    if (!have) continue;
    const int inherited = inherit_team(lost_, lost_n_, px, py, t.lab, last_track_t_ns_);
    if (inherited != 0) {
      t.team = static_cast<std::uint8_t>(inherited);
      t.team_lock = true;
    }
  }
  assign_keepers(slot, cfg);
  Mem next[64]{};
  int next_n = 0;
  for (const auto& t : tracker_.tracks) {
    if (t.id == 0 || next_n >= 64) continue;
    Mem m;
    m.id = t.id;
    m.lab = t.lab;
    m.team = t.team;
    bool have = false;
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      if (slot.dets[i].track_id != t.id) continue;
      m.x = slot.pitch_x[i];
      m.y = slot.pitch_y[i];
      have = slot.pitch_ok[i] != 0;
      break;
    }
    if (!have) {
      for (int k = 0; k < prev_n_; ++k) {
        if (prev_[k].id != t.id) continue;
        m.x = prev_[k].x;
        m.y = prev_[k].y;
        break;
      }
    }
    next[next_n++] = m;
  }
  const TimeNs now = last_track_t_ns_;
  for (int k = 0; k < prev_n_; ++k) {
    if (prev_[k].team == 0) continue;
    bool alive = false;
    for (int i = 0; i < next_n; ++i)
      if (next[i].id == prev_[k].id) alive = true;
    if (alive) continue;
    if (lost_n_ < 16) {
      lost_[lost_n_++] = {prev_[k].x, prev_[k].y, prev_[k].lab, prev_[k].team, now};
    } else {
      lost_[0] = {prev_[k].x, prev_[k].y, prev_[k].lab, prev_[k].team, now};
    }
  }
  prev_n_ = next_n;
  for (int i = 0; i < next_n; ++i) prev_[i] = next[i];

  int n0 = 0, n1 = 0;
  for (const auto& t : tracker_.tracks) {
    if (t.id == 0 || t.class_id == 3) continue;
    if (t.team == 1) ++n0;
    else if (t.team == 2) ++n1;
  }
  if (n0 > 0 && n1 > 0 && slot.pitch_valid && !play_dead_ && now - last_pc_ns_ > 100000000LL) {
    PcPlayer players[kPcMaxPlayers]{};
    int n = 0;
    for (std::uint32_t i = 0; i < slot.det_count && n < kPcMaxPlayers; ++i) {
      const auto id = slot.dets[i].track_id;
      if (id == 0 || slot.dets[i].class_id == 3 || !slot.pitch_ok[i]) continue;
      std::uint8_t team = 0;
      for (const auto& t : tracker_.tracks)
        if (t.id == id) team = t.team;
      if (team != 1 && team != 2) continue;
      players[n++] = {slot.pitch_x[i], slot.pitch_y[i], 0.f, 0.f, static_cast<std::uint8_t>(team - 1)};
    }
    if (n >= 2) {
      float grid[kPcCells];
      territory_ = pitch_control(players, n, 0.f, 0.f, false, grid);
      for (int j = 0; j < 10; ++j) {
        for (int i = 0; i < 16; ++i) {
          const int si = i * kPcNx / 16;
          const int sj = j * kPcNy / 10;
          const float p = grid[sj * kPcNx + si];
          pc_ds_[j * 16 + i] = static_cast<std::uint8_t>(p < 0.f ? 0 : p > 1.f ? 255 : p * 255.f);
        }
      }
      pc_valid_ = 1;
      last_pc_ns_ = now;
    }
  }
  slot.pc_valid = pc_valid_;
  slot.territory = territory_;
  for (int i = 0; i < 160; ++i) slot.pc_ds[static_cast<std::uint32_t>(i)] = pc_ds_[i];
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    const auto id = slot.dets[i].track_id;
    if (id == 0) continue;
    for (const auto& t : tracker_.tracks)
      if (t.id == id) slot.det_team[i] = t.class_id == 3 ? 0 : t.team;
  }
  auto_attack_dir(slot, cfg);
  update_possession(slot);
}

// Keepers go by the goal they guard once the attack direction is known: the
// detector's goalkeeper class, or a player box in a third colour standing
// deepest in a penalty area (kept as a keeper for the rest of its track).
void Pipeline::assign_keepers(const FrameSlot& slot, const Config& cfg) {
  if (!slot.pitch_valid || !(dir_manual_ || dir_found.load(std::memory_order_relaxed))) return;
  const int dir = attack_dir.load(std::memory_order_relaxed);
  int deep[2] = {-1, -1};  // deepest player box at the -x and +x ends
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    if (slot.dets[i].class_id > 1 || !slot.pitch_ok[i]) continue;
    const float x = slot.pitch_x[i];
    const int end = x > 0.f ? 1 : 0;
    if (deep[end] < 0 || (end ? x > slot.pitch_x[deep[end]] : x < slot.pitch_x[deep[end]])) deep[end] = static_cast<int>(i);
  }
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    const Detection& d = slot.dets[i];
    if (d.track_id == 0 || d.class_id > 1 || !slot.pitch_ok[i]) continue;
    Track* t = nullptr;
    for (auto& tr : tracker_.tracks)
      if (tr.id == d.track_id) t = &tr;
    if (!t) continue;
    const float x = slot.pitch_x[i], y = slot.pitch_y[i];
    if (!t->keeper && d.class_id == 0 && seed_ok_[0] && seed_ok_[1] && t->lab_n >= 3) {
      const float kit_d = std::fmin(lab_dist(t->lab, seed_[0]), lab_dist(t->lab, seed_[1]));
      t->keeper = looks_like_keeper(x, y, kit_d, cfg.team_max_dist, deep[x > 0.f ? 1 : 0] == static_cast<int>(i));
    }
    if (d.class_id != 1 && !t->keeper) continue;
    const int team = keeper_team(x, dir);
    if (team == 0) continue;
    t->team = static_cast<std::uint8_t>(team);
    t->team_lock = true;
  }
}

// Kits from the shirts on screen (wide shots in play, so not the bench or a
// close-up). Refreshed as samples come in, keeping A on the same kit.
void Pipeline::auto_kits(const FrameSlot& slot, const Config& cfg) {
  if (!cfg.team_auto || seed_src_ == 3) return;
  ++kit_frames_[0];
  if (slot.scene != static_cast<std::uint8_t>(Scene::Wide) || play_dead_) {
    ++kit_frames_[1];
    return;
  }
  // Every 0.2 s, whatever the frame rate, so a slow PC fills the ring as fast.
  // Once the pitch is known, only feet on it: not the crowd on the touchline.
  if (slot.meta.t_capture - kit_sample_ns_ >= 200000000)
    for (std::uint32_t i = 0; i < slot.det_count; ++i) {
      const Detection& d = slot.dets[i];
      if (d.track_id == 0 || d.class_id != 0 || (slot.pitch_valid && !slot.pitch_ok[i])) continue;
      for (const auto& t : tracker_.tracks)
        if (t.id == d.track_id && t.lab_n >= 3) {  // three shirt reads, missed frames or not
          kits_.add(t.lab);
          kit_sample_ns_ = slot.meta.t_capture;
          break;
        }
    }
  if (kits_.added < 48) return;
  Lab a, b;
  ++kit_frames_[2];
  if (!kits_.solve(cfg.kit_auto_sep, cfg.kit_auto_share, 96, a, b, cfg.kit_avoid_green != 0)) return;
  if (seed_ok_[0] && seed_ok_[1]) {
    if (kits_crossed(a, b, seed_[0], seed_[1])) std::swap(a, b);
  } else {
    bool known = false;
    if (kits_crossed_provider(a, b, known)) std::swap(a, b);
    kit_order_done_ = known;
  }
  const bool first = seed_src_ != 1;
  seed_[0] = a;
  seed_[1] = b;
  seed_ok_[0] = seed_ok_[1] = true;
  seed_src_ = 1;
  team_source.store(1, std::memory_order_relaxed);
  if (first) {
    char s[160];
    std::snprintf(s, sizeof(s), "team colours found from the players: A Lab %.0f %.0f %.0f, B Lab %.0f %.0f %.0f", a.L,
                  a.a, a.b, b.L, b.a, b.b);
    log_line(s);
  }
}

// Which found kit is home: the provider's colour or alternate nearer each.
bool Pipeline::kits_crossed_provider(Lab a, Lab b, bool& known) const noexcept {
  known = match_.team[0].has_color && match_.team[1].has_color;
  if (!known) return false;
  auto cost = [](Lab x, const TeamInfo& t) {
    float d = 1e30f;
    for (const std::uint32_t c : {t.color, t.alt_color})
      if (c != 0)
        d = std::fmin(d, lab_dist(x, rgb_to_lab(static_cast<std::uint8_t>(c >> 16), static_cast<std::uint8_t>(c >> 8),
                                                static_cast<std::uint8_t>(c))));
    return d;
  };
  return cost(a, match_.team[1]) + cost(b, match_.team[0]) < cost(a, match_.team[0]) + cost(b, match_.team[1]);
}

void Pipeline::swap_teams() {
  std::swap(seed_[0], seed_[1]);
  std::swap(seed_ok_[0], seed_ok_[1]);
  auto flip = [](std::uint8_t& t) {
    if (t == 1 || t == 2) t = static_cast<std::uint8_t>(3 - t);
  };
  for (auto& t : tracker_.tracks) flip(t.team);
  for (int i = 0; i < prev_n_; ++i) flip(prev_[i].team);
  for (int i = 0; i < lost_n_; ++i) flip(lost_[i].team);
  events_.swap_teams();
  flow_.swap_teams();
  flow_dirty_ = true;
  dir_ema_ = -dir_ema_;
  // The kits still run the same way; A is now the other one.
  attack_dir.store(-attack_dir.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// Defenders stay goal-side whoever has the ball, so over time each team
// stands nearer its own goal. A slow mean (45 s) also follows the change of
// ends at half time.
void Pipeline::auto_attack_dir(const FrameSlot& slot, const Config& cfg) {
  const TimeNs now = slot.meta.t_capture;
  const float dt = dir_t_ns_ ? std::fmin(1.f, static_cast<float>(now - dir_t_ns_) * 1e-9f) : 0.f;
  dir_t_ns_ = now;
  if (!cfg.dir_auto || dir_manual_ || play_dead_ || !slot.pitch_valid || seed_src_ == 0 || dt <= 0.f) return;
  float sx[2]{};
  int n[2]{};
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    const std::uint8_t t = slot.det_team[i];
    if ((t != 1 && t != 2) || !slot.pitch_ok[i] || slot.dets[i].class_id >= 2) continue;
    sx[t - 1] += slot.pitch_x[i];
    ++n[t - 1];
  }
  if (n[0] < 3 || n[1] < 3) return;
  dir_w_ += dt;
  // A plain mean for the first 45 s, then the slow one.
  dir_ema_ += dt / std::fmin(45.f, dir_w_) * (sx[1] / n[1] - sx[0] / n[0] - dir_ema_);
  if (dir_w_ < 15.f || std::fabs(dir_ema_) < 2.f) return;
  const int want = dir_ema_ > 0.f ? 1 : -1;
  const bool changed = attack_dir.exchange(want, std::memory_order_relaxed) != want;
  if (!dir_found.exchange(true, std::memory_order_relaxed) || changed)
    log_line(want > 0 ? "attack direction: team A attacks right (player positions)"
                      : "attack direction: team A attacks left (player positions)");
}

// M15: pauses the mini replay for the next 10 s window when more than
// replay_budget_pct of presented frames were late or dropped (0: never).
void Pipeline::check_replay_budget() {
  const Config cfg = config_.load();
  ++frames_;
  const TimeNs now = now_ns();
  if (budget_t_ == 0) budget_t_ = now;
  if (!cfg.replay_budget_pct) replay_over_budget.store(false, std::memory_order_relaxed);
  if (now - budget_t_ >= 10000000000LL) {
    const std::uint64_t late = drops.load(std::memory_order_relaxed) + late_frames.load(std::memory_order_relaxed);
    const std::uint64_t df = frames_ - budget_frames_;
    const bool over = cfg.mini_replay && cfg.replay_budget_pct && df > 0 &&
                      (late - budget_late_) * 100 > df * cfg.replay_budget_pct;
    if (replay_over_budget.exchange(over, std::memory_order_relaxed) != over)
      log_line(over ? "mini replay paused: over the frame budget" : "mini replay resumed");
    budget_t_ = now;
    budget_frames_ = frames_;
    budget_late_ = late;
  }
}

// M15 on T1: a thumbnail of every captured frame, replay_fps a second, before
// the live mailbox drops what inference cannot keep up with. About 0.5 ms;
// the ring is preallocated. Pitch and dead ball come later, from T3's keys.
void Pipeline::write_thumb(FrameSlot& slot) {
  const std::int64_t vt = live_ ? slot.meta.t_capture : slot.meta.pts_ns;
  if (vid_t0_ < 0) vid_t0_ = vt;
  slot.vid_t_s = static_cast<float>(vt - vid_t0_) * 1e-9f;
  const Config cfg = config_.load();
  if (!cfg.mini_replay || replay_over_budget.load(std::memory_order_relaxed) || !thumb_scaler_.ready() ||
      !thumb_ring_.allocated() || !thumb_pacer_.take(slot.vid_t_s, cfg.replay_fps))
    return;
  const TimeNs t0 = now_ns();
  ThumbMeta m;
  m.t_s = slot.vid_t_s;
  m.src_w = static_cast<std::uint16_t>(slot.meta.width);
  m.src_h = static_cast<std::uint16_t>(slot.meta.height);
  thumb_scaler_.run(slot.bgra.get(), slot.stride, thumb_ring_.begin_write(m));
  thumb_ring_.end_write();
  const std::int64_t dt = now_ns() - t0;
  const std::int64_t ema = thumb_ns.load(std::memory_order_relaxed);
  thumb_ns.store(ema == 0 ? dt : ema + (dt - ema) / 16, std::memory_order_relaxed);
}

// M15 on T3: this processed frame's pitch and dead ball, for the thumbnails around it.
void Pipeline::write_key(const FrameSlot& slot, const Config& cfg) noexcept {
  if (!cfg.mini_replay) return;
  ThumbMeta m;
  m.t_s = slot.vid_t_s;
  m.src_w = static_cast<std::uint16_t>(slot.meta.width);
  m.src_h = static_cast<std::uint16_t>(slot.meta.height);
  m.pitch_valid = slot.pitch_valid;
  m.dead = slot.play_dead;
  for (int k = 0; k < 9; ++k) m.h[k] = slot.pitch_h[static_cast<std::size_t>(k)];
  key_ring_.write(m);
}

void Pipeline::request_clip(float t_s, const Event* e, std::uint8_t kind, float xg) noexcept {
  const Config cfg = config_.load();
  if (!cfg.mini_replay || replay_over_budget.load(std::memory_order_relaxed)) return;
  ClipReq r;
  r.t_s = t_s - vid_lag_s_;  // the play clock runs inference latency behind the video
  r.kind = kind;
  r.xg_pct = static_cast<std::uint8_t>(std::clamp(std::lround(xg * 100.f), 0L, 100L));
  if (e) {
    r.sx = e->sx;
    r.sy = e->sy;
    r.ex = e->ex;
    r.ey = e->ey;
    r.team = e->team;
    if (e->match_ms_end > e->match_ms_start)
      r.flight_s = std::min(3.f, static_cast<float>(e->match_ms_end - e->match_ms_start) * 1e-3f);
  }
  clip_req_.try_push(r);  // full: the clip is skipped
}

void Pipeline::set_anchor(const UiCommand& command) {
  if (command.u8a >= kPitchLandmarks) return;
  anchor_set_[command.u8a] = command.u8b == 0;
  anchor_x_[command.u8a] = command.f[0];
  anchor_y_[command.u8a] = command.f[1];
  float sx[32], sy[32], dx[32], dy[32];
  int n = 0;
  for (int i = 0; i < kPitchLandmarks; ++i) {
    if (!anchor_set_[i]) continue;
    sx[n] = anchor_x_[i];
    sy[n] = anchor_y_[i];
    pitch_landmark_m(i, dx[n], dy[n]);
    ++n;
  }
  Homography H;
  if (n >= 4 && fit_homography(sx, sy, dx, dy, n, H)) {
    calib_.set_manual(H);
    log_line("manual pitch fit: " + std::to_string(n) + " pts, error " + std::to_string(H.rms_m) + " m");
  }
}

// Image GMC moves the last good fit. Fresh keypoints give a candidate that is
// snapped to the painted lines and must sit on them; between keypoint runs the
// painted lines alone keep the fit on the pitch.
void Pipeline::update_pitch(FrameSlot& slot, const Config& cfg) {
  const float W = static_cast<float>(slot.meta.width);
  const float H = static_cast<float>(slot.meta.height);
  PitchCalibParams params;
  params.max_rms_m = cfg.h_max_rms_m;
  params.jump_m = cfg.h_jump_m;
  params.smooth = cfg.h_smooth;
  params.holdover = cfg.h_holdover;
  GmcParams gp;
  gp.max_cost = cfg.gmc_max_cost;
  LineFitParams lp;
  lp.search_px = cfg.line_search_px;
  lp.contrast = cfg.line_contrast;
  lp.min_support = cfg.line_min_support;
  lp.green_margin = cfg.green_margin;
  lp.green_min = cfg.green_min;
  const int iw = static_cast<int>(slot.meta.width), ih = static_cast<int>(slot.meta.height);
  const int stride = static_cast<int>(slot.stride);
  const bool wide = slot.scene == static_cast<std::uint8_t>(Scene::Wide);

  GmcImage& cur = gmc_img_[gmc_cur_];
  gmc_reduce_bgra(slot.bgra.get(), slot.meta.width, slot.meta.height, slot.stride, cur, cfg.green_margin, cfg.green_min);
  const GmcMotion motion = estimate_gmc(gmc_img_[gmc_cur_ ^ 1], cur, gp);
  gmc_cur_ ^= 1;
  float G[9];
  gmc_matrix(motion, W, H, G);
  calib_.predict(G, motion.ok, params);
  for (int i = 0; i < kPitchLandmarks; ++i) {
    if (!anchor_set_[i]) continue;
    if (!motion.ok) {
      anchor_set_[i] = false;
      continue;
    }
    const float x = anchor_x_[i], y = anchor_y_[i];
    anchor_x_[i] = G[0] * x + G[2];
    anchor_y_[i] = G[4] * y + G[5];
  }
  slot.gmc_cost = motion.cost;
  slot.gmc_ok = motion.ok ? 1 : 0;

  // A cut between two grass shots can still match as camera motion and carry
  // the old fit into the new shot. Its sign: the motion cost jumps well above
  // its recent level and the carried fit loses most of its painted lines. A
  // fast pan raises the cost gradually; a soft picture never had the lines.
  if (motion.ok) {
    if (gmc_cost_n_ >= 4 && calib_.valid() && !calib_.manual() && held_support_ >= 0.1f) {
      const std::uint32_t k = std::min<std::uint32_t>(gmc_cost_n_, 8u);
      float c[8];
      std::copy(gmc_costs_, gmc_costs_ + k, c);
      std::nth_element(c, c + k / 2, c + k);
      const float med = c[k / 2];
      if (motion.cost > std::max(2.5f * med, med + 5.f)) {
        const float now = line_support(slot.bgra.get(), iw, ih, stride, calib_.current(), lp).support;
        if (now < 0.5f * held_support_) {
          calib_.drop();
          held_support_ = 0.f;
          ++cut_drop_n_;
        }
      }
    }
    gmc_costs_[gmc_cost_n_++ % 8u] = motion.cost;
  }

  bool offered = false;
  const bool close = cfg.kp_close && slot.scene == static_cast<std::uint8_t>(Scene::Close);
  if ((wide || close) && slot.kp_fresh) {
    float sx[32], sy[32], dx[32], dy[32];
    const int n = slot.kp_n;
    // Pitch metres of each keypoint; mirrored: the other end (x -> -x).
    auto load = [&](bool mirror) {
      for (int i = 0; i < n; ++i) {
        sx[i] = slot.kp_x[static_cast<std::uint32_t>(i)];
        sy[i] = slot.kp_y[static_cast<std::uint32_t>(i)];
        pitch_landmark_m(slot.kp_id[static_cast<std::uint32_t>(i)], dx[i], dy[i]);
        if (mirror) dx[i] = -dx[i];
      }
    };
    load(false);
    // Top 10% of player boxes: the horizon must sit above them. Needs a few
    // boxes: with 2 to 4 the top one decides, and one spectator or false box
    // past the far touchline would veto a good fit.
    float tops[kMaxDetections];
    int nt = 0;
    for (std::uint32_t i = 0; i < slot.det_count; ++i)
      if (slot.dets[i].class_id <= 1) tops[nt++] = slot.dets[i].y;
    float head_y = -1.f;
    if (nt >= 5) {
      std::nth_element(tops, tops + nt / 10, tops + nt);
      head_y = tops[nt / 10];
    }
    Homography fitted;
    bool few = false, defer = false;
    // A jump whose new fit sits on the painted lines and whose held fit sits
    // on under half as many is a cut that camera motion carried the old fit
    // across: take it now. A wrong-end fit lands on the same symmetric lines,
    // so it still waits.
    auto take_jump = [&](FitReject r) {
      if (r != FitReject::Jump || !calib_.valid() || calib_.manual() || line_support_ <= 0.f) return r;
      const float held = line_support(slot.bgra.get(), iw, ih, stride, calib_.current(), lp).support;
      if (held >= 0.5f * line_support_) return r;
      calib_.take(fitted);
      ++jump_take_n_;
      return FitReject::None;
    };
    // Kept fits carry their line support into the cut check.
    auto kept = [&](FitReject r) {
      if (r == FitReject::None) held_support_ = line_support_;
      return r;
    };
    // Tight broadcast shots often hold only 4 or 5 landmarks. Those fit a
    // pitch exactly, so the points must not lie on one line on the pitch; the
    // pose checks and the jump hold do the rest. Line support has its own
    // floor here: on soft pictures it reads near 0 on right fits too.
    // With the camera placed, such a view goes to the camera fit instead: a
    // free fit through 4 or 5 points is right at them and often far off
    // elsewhere in the picture.
    auto fit_offer = [&]() {
      fit_homography_ransac(sx, sy, dx, dy, n, params.inlier_m, fitted, 4);
      few = false;
      if (fitted.valid) {
        int inl = 0;
        float mx = 0.f, my = 0.f, ix[32], iy[32];
        for (int i = 0; i < n; ++i) {
          float X, Y;
          if (!apply_homography(fitted, sx[i], sy[i], X, Y) || std::hypot(X - dx[i], Y - dy[i]) > params.inlier_m)
            continue;
          ix[inl] = dx[i];
          iy[inl] = dy[i];
          mx += dx[i];
          my += dy[i];
          ++inl;
        }
        few = inl < 6;
        if (few && cam_prior_.ready() && cfg.kp_min_camera < 5) {
          defer = true;
          return FitReject::Inliers;
        }
        if (few && inl > 0) {
          mx /= static_cast<float>(inl);
          my /= static_cast<float>(inl);
          float a = 0.f, b = 0.f, c = 0.f;
          for (int i = 0; i < inl; ++i) {
            a += (ix[i] - mx) * (ix[i] - mx);
            b += (ix[i] - mx) * (iy[i] - my);
            c += (iy[i] - my) * (iy[i] - my);
          }
          a /= static_cast<float>(inl);
          b /= static_cast<float>(inl);
          c /= static_cast<float>(inl);
          const float minor = 0.5f * (a + c) - std::sqrt(0.25f * (a - c) * (a - c) + b * b);
          if (minor < 2.f) return FitReject::Spread;  // under ~1.4 m off one line
        }
      }
      Homography snapped;
      LineFitStats ls;
      if (fitted.valid && line_refine(slot.bgra.get(), iw, ih, stride, fitted, lp, snapped, ls)) fitted = snapped;
      if (fitted.valid) ls = line_support(slot.bgra.get(), iw, ih, stride, fitted, lp);
      line_support_ = ls.support;
      const float need = few ? cfg.line_min_support_few : lp.min_support;
      return fitted.valid && ls.support < need
                 ? FitReject::Lines
                 : kept(take_jump(calib_.offer(fitted, sx, sy, dx, dy, n, W, H, head_y, params)));
    };
    bool mirrored = false;
    last_reject_ = FitReject::Few;
    if (n >= 4) {
      offered = true;
      last_reject_ = fit_offer();
      // Mirrored ids: one penalty area looks like the other, and a model that
      // names the wrong end gives a fit with image right as -x. The same points
      // with x -> -x are that end, correctly; offer keeps the jump hold, so a
      // wrong flip still needs a second fit that agrees.
      if (last_reject_ == FitReject::Orient && !defer) {
        load(true);
        last_reject_ = fit_offer();
        mirrored = true;
        if (last_reject_ == FitReject::None || last_reject_ == FitReject::Jump) ++mirror_n_;
      }
      // A kept fit from 6 or more points places the camera.
      CameraPose pose;
      if (last_reject_ == FitReject::None && !few && decompose_camera(fitted, W, H, pose) &&
          !on_pitch(static_cast<float>(pose.C[0]), static_cast<float>(pose.C[1]), 0.f) && pose.C[2] > 2.0 &&
          std::fabs(pose.roll_deg) < 10.0)
        cam_prior_.add(pose);
    }
    // No free fit, or too few points for one: with the camera placed, 2 or 3
    // points pin the view. Both ends are tried; the wrong one rarely fits the
    // known camera.
    cand_camera_ = false;
    if (last_reject_ != FitReject::None && last_reject_ != FitReject::Jump && cam_prior_.ready() &&
        cfg.kp_min_camera < 5 && n >= std::max(2, static_cast<int>(cfg.kp_min_camera))) {
      offered = true;
      cand_camera_ = true;
      double C[3], roll;
      cam_prior_.get(C, roll);
      const int need_inl = n >= 3 ? 3 : 2;
      Homography cf[2];
      int inl[2] = {0, 0};
      for (int m = 0; m < 2; ++m) {
        load(m == 1);
        fit_camera(C, roll, 3.f, W, H, sx, sy, dx, dy, n, params.inlier_m, cf[m], inl[m]);
      }
      const int m = inl[1] > inl[0] || (inl[1] == inl[0] && cf[1].valid && (!cf[0].valid || cf[1].rms_m < cf[0].rms_m));
      load(m == 1);
      mirrored = m == 1;
      fitted = cf[m];
      if (!fitted.valid || inl[m] < need_inl) {
        last_reject_ = FitReject::Inliers;
      } else {
        Homography snapped;
        LineFitStats ls;
        if (line_refine(slot.bgra.get(), iw, ih, stride, fitted, lp, snapped, ls)) fitted = snapped;
        ls = line_support(slot.bgra.get(), iw, ih, stride, fitted, lp);
        line_support_ = ls.support;
        last_reject_ = ls.support < cfg.line_min_support_few
                           ? FitReject::Lines
                           : kept(take_jump(calib_.offer(fitted, sx, sy, dx, dy, n, W, H, head_y, params, need_inl)));
        if (last_reject_ == FitReject::None || last_reject_ == FitReject::Jump) ++camera_fit_n_;
      }
    }
    ++reject_n_[static_cast<int>(last_reject_)];
    cand_rms_m_ = fitted.valid ? fitted.rms_m : 0.f;
    cand_kp_n_ = static_cast<std::uint8_t>(n);
    if (pitch_logs_ < 6) {
      ++pitch_logs_;
      log_line("pitch fit: " + std::to_string(n) + " pts, error " + std::to_string(fitted.rms_m) + " m, " +
               fit_reject_name(last_reject_) + (mirrored ? " (mirrored)" : "") + (cand_camera_ ? " (camera)" : ""));
    }
  }

  const std::uint32_t every = cfg.line_interval ? cfg.line_interval : 1u;
  if (!offered && (wide || close) && calib_.valid() && slot.meta.id % every == 0) {
    Homography refined;
    LineFitStats ls;
    const bool ok = line_refine(slot.bgra.get(), iw, ih, stride, calib_.current(), lp, refined, ls);
    line_support_ = ls.support;
    held_support_ = ls.support;
    if (ok && ls.support >= lp.min_support) calib_.track(refined, W, H, params);
  }

  const Homography& h = calib_.current();
  slot.line_support = line_support_;
  slot.pitch_valid = calib_.valid() ? 1 : 0;
  ++pitch_frames_;
  pitch_valid_frames_ += slot.pitch_valid;
  slot.reproj_m = h.rms_m;
  slot.pitch_age = static_cast<std::uint16_t>(calib_.age() > 65535 ? 65535 : calib_.age());
  slot.pitch_reject = static_cast<std::uint8_t>(last_reject_);
  slot.cand_rms_m = cand_rms_m_;
  slot.cand_kp_n = cand_kp_n_;
  slot.cand_camera = cand_camera_ ? 1 : 0;
  slot.pitch_manual = calib_.manual() ? 1 : 0;
  for (int k = 0; k < 9; ++k) slot.pitch_h[static_cast<std::uint32_t>(k)] = h.h[k];
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    const float fx = slot.dets[i].x + 0.5f * slot.dets[i].w;
    const float fy = slot.dets[i].y + slot.dets[i].h;
    bool ok = slot.pitch_valid && apply_homography(h, fx, fy, slot.pitch_x[i], slot.pitch_y[i]);
    ok = ok && on_pitch(slot.pitch_x[i], slot.pitch_y[i], 3.f);
    slot.pitch_ok[i] = ok ? 1 : 0;
    if (!ok) {
      slot.pitch_x[i] = 0;
      slot.pitch_y[i] = 0;
    }
  }
}

// One ball a frame. BallPicker chooses it; the other ball boxes are dropped
// here, so possession, events, play state and the overlay see at most one.
void Pipeline::pick_ball(FrameSlot& slot, const Config& cfg) {
  const float W = static_cast<float>(slot.meta.width);
  const std::int32_t* roi = manual_roi_[2] > 0 ? manual_roi_ : roi_finder_.done() ? roi_finder_.roi() : nullptr;
  int idx[BallPicker::kMaxCand];
  BallCand c[BallPicker::kMaxCand];
  int n = 0, top = -1;
  for (std::uint32_t i = 0; i < slot.det_count && n < BallPicker::kMaxCand; ++i) {
    const Detection& d = slot.dets[i];
    if (d.class_id != 3) continue;
    BallCand b;
    b.px = d.x + 0.5f * d.w;
    b.py = d.y + 0.5f * d.h;
    // On the scorebug: a graphic.
    if (roi && b.px >= static_cast<float>(roi[0]) && b.px <= static_cast<float>(roi[0] + roi[2]) &&
        b.py >= static_cast<float>(roi[1]) && b.py <= static_cast<float>(roi[1] + roi[3]))
      continue;
    b.score = d.score;
    b.pitch_ok = slot.pitch_ok[i] != 0;
    b.x = slot.pitch_x[i];
    b.y = slot.pitch_y[i];
    if (b.pitch_ok)
      for (std::uint32_t j = 0; j < slot.det_count; ++j)
        if (slot.dets[j].class_id <= 1 && slot.pitch_ok[j])
          b.near_m = std::fmin(b.near_m, std::hypot(slot.pitch_x[j] - b.x, slot.pitch_y[j] - b.y));
    if (top < 0 || b.score > c[top].score) top = n;
    idx[n] = static_cast<int>(i);
    c[n++] = b;
  }
  int keep = -1;
  if (!cfg.ball_confirm || !slot.pitch_valid) {
    // No pitch (a close-up, a replay): nothing is counted, the best box is shown.
    if (top >= 0) keep = idx[top];
  } else {
    const std::int64_t tg = live_ ? last_track_t_ns_ : slot.meta.pts_ns;
    if (ball_t0_ < 0) ball_t0_ = tg;
    BallPickParams bp;
    bp.max_px_s = cfg.ball_max_speed * W;
    bp.slack_px = 0.02f * W;
    bp.ui_px = std::fmax(4.f, W / 400.f);
    bp.park_s = cfg.ball_park_s;
    bp.confirm = cfg.ball_confirm;
    const bool cam = last_gmc_.confidence >= 0.5f;
    const int k = ball_pick_.pick(c, n, static_cast<float>(tg - ball_t0_) * 1e-9f, cam ? last_gmc_.dx : 0.f,
                                  cam ? last_gmc_.dy : 0.f, bp);
    if (k >= 0) keep = idx[k];
  }
  std::uint32_t out = 0;
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    if (slot.dets[i].class_id == 3 && static_cast<int>(i) != keep) continue;
    if (out != i) {
      slot.dets[out] = slot.dets[i];
      slot.pitch_ok[out] = slot.pitch_ok[i];
      slot.pitch_x[out] = slot.pitch_x[i];
      slot.pitch_y[out] = slot.pitch_y[i];
    }
    ++out;
  }
  slot.det_count = out;
}

void Pipeline::log_event(const Event& e) noexcept {
  if (poss_n_ >= kMaxEvents) return;
  poss_events_[poss_n_] = e;
  poss_events_[poss_n_].id = static_cast<EventId>(poss_n_ + 1);
  ++poss_n_;
}

// M11: InPlay / Dead from several signals with hysteresis. While Dead the
// tracker keeps running; possession, pitch control and events stop.
void Pipeline::update_play(FrameSlot& slot, const Config& cfg) {
  const float W = static_cast<float>(slot.meta.width);
  const float H = static_cast<float>(slot.meta.height);
  std::uint8_t avail = kSigScene, dead = 0;
  if (slot.scene != static_cast<std::uint8_t>(Scene::Wide)) dead |= kSigScene;

  float angle = 0.f;
  if (slot.pitch_valid && view_angle_deg(calib_.current(), W, H, angle)) {
    avail |= kSigAngle;
    if (angle > cfg.view_angle_max_deg) dead |= kSigAngle;
  }
  slot.view_angle_deg = angle;

  float hs[kMaxDetections];
  int nh = 0;
  int ball = -1;
  for (std::uint32_t i = 0; i < slot.det_count; ++i) {
    if (slot.dets[i].class_id <= 1) hs[nh++] = slot.dets[i].h;
    else if (slot.dets[i].class_id == 3 && (ball < 0 || slot.dets[i].score > slot.dets[ball].score))
      ball = static_cast<int>(i);
  }
  slot.player_height_frac = 0.f;
  if (nh > 0) {
    std::nth_element(hs, hs + nh / 2, hs + nh);
    slot.player_height_frac = hs[nh / 2] / H;
    avail |= kSigSize;
    if (slot.player_height_frac > cfg.player_height_max_frac) dead |= kSigSize;
  }

  // A ball in the air projects through the ground plane past its real spot,
  // so this signal fires on high balls; opt-in.
  if (cfg.ball_off_on && slot.pitch_valid && ball >= 0) {
    const Detection& b = slot.dets[static_cast<std::uint32_t>(ball)];
    float X, Y;
    if (apply_homography(calib_.current(), b.x + 0.5f * b.w, b.y + b.h, X, Y)) {
      avail |= kSigBallOff;
      if (!on_pitch(X, Y, 1.f)) dead |= kSigBallOff;
    }
  }

  // Hysteresis runs on video time in replay (inference can be slower than real
  // time) and on the track clock live. Event times stay on the track clock.
  const std::int64_t now = last_track_t_ns_;
  const std::int64_t t_gate = live_ ? now : slot.meta.pts_ns;
  if (t_gate0_ < 0) t_gate0_ = t_gate;
  play_t_s_ = static_cast<float>(t_gate - t_gate0_) * 1e-9f;
  slot.play_t_s = play_t_s_;
  vid_lag_s_ = play_t_s_ - slot.vid_t_s;
  // Half time button: stats stay off until resumed, or until the second half
  // is seen on the clock: ticking past 45' after it stood still (the break)
  // or after it came back below where it would have run on to (the local
  // clock keeps running while the scorebug is off screen).
  if (stats_paused_ && match_.clock_ms >= 0) {
    const std::int32_t c = match_.clock_ms;
    if (c != pause_last_clock_) pause_clock_change_t_ = play_t_s_;
    else if (play_t_s_ - pause_clock_change_t_ >= 5.f) pause_clock_stopped_ = true;
    const bool ticking = pause_last_clock_ >= 0 && c > pause_last_clock_;
    const float ran_on = static_cast<float>(pause_clock_ms_) + (play_t_s_ - pause_t_s_) * 1000.f;
    const bool restarted =
        pause_clock_ms_ < 0 || pause_clock_stopped_ || static_cast<float>(c) < ran_on - 30000.f;
    pause_last_clock_ = c;
    if (c > 45 * 60000 && ticking && restarted) {
      stats_paused_ = false;
      stats_paused.store(false, std::memory_order_relaxed);
      log_line("half time pause over: the second half clock is running");
    }
  }
  play_.update(t_gate, avail, dead, cfg.dead_enter_ms, cfg.live_enter_ms);
  const bool dead_now = play_.state() == PlayState::Dead || stats_paused_;
  if (dead_now != play_dead_) {
    play_dead_ = dead_now;
    if (poss_t0_ == 0) poss_t0_ = now;
    if (play_dead_) {
      // A kicked ball that goes dead is an incomplete pass, or a shot.
      Event evs[4];
      EventParams ep;
      ep.pass_min_dist_m = cfg.pass_min_dist_m;
      ep.pass_cooldown_s = cfg.pass_cooldown_s;
      ep.attack_dir = attack_dir.load(std::memory_order_relaxed);
      ep.rating_loss_k = cfg.rating_loss_k;
      ep.rating_loss_base = cfg.rating_loss_base;
      ep.rating_shot = cfg.rating_shot;
      ep.min_shot_xg = cfg.min_shot_xg;
      const int n = events_.stop(play_t_s_, evs, ep);
      for (int k = 0; k < n; ++k) {
        log_event(evs[k]);
        if (evs[k].type == EventType::Pass) {  // out of play: for the pass map
          flow_.pass(evs[k].team, evs[k].sx, evs[k].sy, evs[k].ex, evs[k].ey, false, ep.attack_dir >= 0 ? 1 : -1);
          flow_dirty_ = true;
        }
        if (evs[k].type != EventType::Shot) continue;
        const float xg = events_.last_shot_xg();
        request_clip(play_t_s_, &evs[k], 1, xg);  // shot ending in a dead ball
        flow_.set_bin(flow_bin());
        flow_.shot(evs[k].team, xg);
        flow_dirty_ = true;
        push_feed(FeedKind::Shot, evs[k].team, xg);
        ocr_fast_until_ = now + 40000000000LL;
      }
      last_event_t_s_ = -1.f;
      dead_start_ns_ = now;
    } else {
      Event e{};
      e.type = EventType::DeadBall;
      e.status = EventStatus::Confirmed;
      e.flags = play_.reasons();
      e.match_ms_start = static_cast<std::int32_t>((dead_start_ns_ - poss_t0_) / 1000000LL);
      e.match_ms_end = static_cast<std::int32_t>((now - poss_t0_) / 1000000LL);
      log_event(e);
    }
  }
  slot.play_dead = play_dead_ ? 1 : 0;
  slot.play_reasons = play_.reasons();

  // M18: the teams change ends at half time, whoever set the direction.
  if (cfg.half_gap_s && half_.step(play_t_s_, play_dead_, match_.clock_ms, static_cast<float>(cfg.half_gap_s))) {
    half_.force(false);
    set_half(true);
    push_feed(FeedKind::SecondHalf, 0);
  }
}

// The half changes (at the break, or the user's pick): the teams change ends.
void Pipeline::set_half(bool second) {
  if (half_.second_half() == second) return;
  half_.force(second);
  half.store(second ? 2 : 1, std::memory_order_relaxed);
  attack_dir.store(-attack_dir.load(std::memory_order_relaxed), std::memory_order_relaxed);
  dir_ema_ = -dir_ema_;
  flow_.set_bin(flow_bin());
  if (second) flow_.second_half();
  else flow_.first_half();
  flow_dirty_ = true;
  log_line(second ? "second half: attack direction swapped" : "first half: attack direction swapped back");
}

// Provider kit colours seed team A (home) and B (away) when no click seed is
// set, but only when each sits near a cluster of tracked players: the listed
// colour is the club colour, not necessarily the kit worn today.
void Pipeline::seed_kits(const Config& cfg) {
  if (seed_src_ == 1 && !kit_order_done_) {  // kits found from the players: the provider only names them
    bool known = false;
    if (kits_crossed_provider(seed_[0], seed_[1], known)) {
      swap_teams();
      log_line("teams swapped to the provider's home / away");
    }
    kit_order_done_ = known;
    return;
  }
  if (seed_ok_[0] || seed_ok_[1]) return;
  Lab best[2];
  for (int s = 0; s < 2; ++s) {
    const TeamInfo& t = match_.team[s];
    if (!t.has_color) return;
    int best_n = 0;
    for (const std::uint32_t c : {t.color, t.alt_color}) {
      if (c == 0) continue;
      const Lab lab = rgb_to_lab(static_cast<std::uint8_t>(c >> 16), static_cast<std::uint8_t>(c >> 8),
                                 static_cast<std::uint8_t>(c));
      int n = 0;
      for (const auto& tr : tracker_.tracks)
        if (tr.id != 0 && tr.class_id <= 1 && tr.hits > 1 && lab_dist(tr.lab, lab) <= cfg.kit_seed_max_dist) ++n;
      if (n > best_n) {
        best_n = n;
        best[s] = lab;
      }
    }
    if (best_n < 3) return;
  }
  if (lab_dist(best[0], best[1]) <= cfg.kit_seed_max_dist) return;  // too alike to split the teams
  seed_[0] = best[0];
  seed_[1] = best[1];
  seed_ok_[0] = seed_ok_[1] = true;
  seed_src_ = 2;
  team_source.store(2, std::memory_order_relaxed);
  log_line("team colours seeded from the provider");
}

// M12 on T3: find the scorebug, hand crops to T7 for OCR (1 Hz until the
// teams are known, then every 10 s), read MatchInfo back, log goals, seed kits.
void Pipeline::update_match(FrameSlot& slot, const Config& cfg) {
  if (const MatchInfo* m = match_t3_.try_read()) {
    // Names cleared: the next ones may be the other way round.
    if (match_.teams_ok && !m->teams_ok) kit_order_done_ = false;
    match_ = *m;
    // New score boxes, or a score just confirmed: a new pixel reference.
    if (match_.score_ref_seq != score_ref_seq_) {
      score_ref_seq_ = match_.score_ref_seq;
      score_watch_.set(match_.score_box);
    }
    if (match_.clock_ms != clock_ref_ms_) {
      clock_ref_ms_ = match_.clock_ms;
      clock_ref_t_ = play_t_s_;
    }
    for (int s = 0; s < 2; ++s) {
      const std::int16_t sc = match_.team[s].score;
      if (last_score_[s] >= 0 && sc > last_score_[s]) {
        // The newest goal of this side: a provider goal taken late says how
        // late (the search goes back that much further) and how it was
        // scored (the xG of a shot added for it).
        const GoalInfo* gi = nullptr;
        for (int k = static_cast<int>(match_.goal_n) - 1; k >= 0 && !gi; --k)
          if (match_.goals[k].side == s) gi = &match_.goals[k];
        const float lag = gi ? static_cast<float>(gi->lag_s) : 0.f;
        const std::uint8_t kind = gi ? gi->kind : kGoalUnknown;
        Event e{};
        e.type = EventType::Goal;
        e.status = EventStatus::Confirmed;
        e.team = static_cast<std::uint8_t>(s + 1);
        e.match_ms_start = e.match_ms_end = static_cast<std::int32_t>((play_t_s_ - lag) * 1000.f);
        // The scoring team's last shot within 45 s becomes a goal in the log
        // (the bug changes well after the ball goes in). Other event kinds
        // run on another clock, so only passes and shots end the search. An
        // own goal has no shot of the scoring team.
        bool shot = false;
        const std::int32_t now_ms = static_cast<std::int32_t>(play_t_s_ * 1000.f);
        for (int k = poss_n_ - 1; k >= 0 && !shot && kind != kGoalOwn; --k) {
          Event& sh = poss_events_[k];
          if (sh.type != EventType::Shot && sh.type != EventType::Pass) continue;
          if (lag > 0.f && sh.match_ms_end > e.match_ms_end + 5000) continue;  // after it: the restart
          if (now_ms - sh.match_ms_end > 45000 + static_cast<std::int32_t>(lag * 1000.f)) break;
          if (sh.type == EventType::Shot && sh.team == e.team) {
            sh.result = EventResult::Goal;
            shot = true;
          }
        }
        EventParams ep;
        ep.rating_goal = cfg.rating_goal;
        ep.rating_shot = cfg.rating_shot;
        ep.shot_zone_m = cfg.shot_zone_m;
        ep.key_pass_window_s = cfg.key_pass_window_s;
        ep.key_pass_cooldown_s = cfg.key_pass_cooldown_s;
        ep.attack_dir = attack_dir.load(std::memory_order_relaxed);
        flow_.set_bin(flow_bin());
        Event added{};
        if (shot) {
          events_.goal(play_t_s_, ep, lag, e.team);
        } else if (events_.goal_shot(play_t_s_, e.team, &added, ep, kind, lag)) {
          // No shot was seen: one is added where the team last had the ball.
          log_event(added);
          flow_.shot(e.team, events_.last_shot_xg());
          log_line("goal with no shot seen: shot added, xG " + std::to_string(events_.last_shot_xg()) +
                   (kind == kGoalPenalty ? " (penalty)" : kind == kGoalHeader ? " (header)"
                    : kind == kGoalFreeKick ? " (free kick)" : ""));
        }
        log_event(e);
        flow_.goal(e.team);
        flow_dirty_ = true;
        push_feed(FeedKind::Goal, e.team);
        ocr_fast_until_ = last_track_t_ns_ + 40000000000LL;  // the scorer's caption
      }
      // The score went back down (a misread, or a goal ruled out): its mark
      // leaves the momentum chart.
      if (last_score_[s] >= 0 && sc >= 0 && sc < last_score_[s]) {
        const auto team = static_cast<std::uint8_t>(s + 1);
        for (int k = sc; k < last_score_[s]; ++k) {
          flow_.undo_goal(team);
          // A shot added for it (none was seen) goes too, with its xG.
          if (events_.take_back_goal(team)) flow_.undo_shot(team);
        }
        flow_dirty_ = true;
        log_line(std::string("goal taken back: ") + match_.team[s].code + " momentum mark and added shot removed");
      }
      if (sc >= 0) last_score_[s] = sc;
    }
  }
  seed_kits(cfg);

  const int W = static_cast<int>(slot.meta.width), H = static_cast<int>(slot.meta.height);
  // Video time (as update_play): the clock model on T7 runs on it.
  const std::int64_t vt = live_ ? last_track_t_ns_ : slot.meta.pts_ns;
  video_ns_.store(vt, std::memory_order_relaxed);
  // The score digits' pixels: a change asks for a read at once.
  if (score_watch_.frame(slot.bgra.get(), W, H, static_cast<int>(slot.stride), vt, cfg.bug_px_change,
                         static_cast<std::int64_t>(cfg.bug_px_hold_ms) * 1000000LL))
    ocr_again_.store(true, std::memory_order_relaxed);
  for (int s = 0; s < 2; ++s)
    score_px_[s].store(static_cast<std::uint8_t>(score_watch_.state(s)), std::memory_order_relaxed);
  const std::int32_t* roi = manual_roi_;
  if (manual_roi_[2] <= 0) {
    if (!roi_finder_.done() && slot.scene == static_cast<std::uint8_t>(Scene::Wide))
      roi_finder_.add(slot.bgra.get(), W, H, static_cast<int>(slot.stride), cfg.roi_frames, cfg.roi_stable_max,
                      cfg.roi_contrast_min);
    roi = roi_finder_.done() ? roi_finder_.roi() : nullptr;
    if (roi && !roi_logged_) {
      roi_logged_ = true;
      log_line("scorebug at " + std::to_string(roi[0]) + "," + std::to_string(roi[1]) + " " +
               std::to_string(roi[2]) + "x" + std::to_string(roi[3]));
    }
  }
  for (int k = 0; k < 4; ++k) slot.bug_roi[k] = static_cast<std::int16_t>(roi ? roi[k] : 0);
  // Scorebugs sit top left: read that whole area, so a wrong or late box
  // never hides the score. The found box still masks the ball detector.
  std::int32_t area[4] = {0, 0, W * cfg.bug_area_w_pct / 100, H * cfg.bug_area_h_pct / 100};
  if (manual_roi_[2] <= 0 && cfg.bug_area && area[2] > 0 && area[3] > 0) roi = area;
  if (!roi || roi[2] <= 0 || roi[3] <= 0) return;

  const TimeNs now = last_track_t_ns_;
  // 5 s once the teams are known; 2 s after a shot or a goal, when the
  // broadcaster's scorer caption is up for a few seconds.
  const bool again = ocr_again_.load(std::memory_order_relaxed);
  const TimeNs every = again                 ? 400000000LL
                       : !match_.teams_ok    ? 1000000000LL
                       : now < ocr_fast_until_ ? 2000000000LL
                                               : 5000000000LL;
  if (now - last_ocr_ns_ < every) return;
  for (std::uint32_t i = 0; i < 2; ++i) {
    OcrCrop& c = crops_[i];
    if (c.busy.load(std::memory_order_acquire)) continue;
    const int x0 = std::clamp(static_cast<int>(roi[0]), 0, W - 1);
    const int y0 = std::clamp(static_cast<int>(roi[1]), 0, H - 1);
    c.w = std::min({static_cast<int>(roi[2]), W - x0, OcrCrop::kMaxW});
    c.h = std::min({static_cast<int>(roi[3]), H - y0, OcrCrop::kMaxH});
    c.x0 = x0;
    c.y0 = y0;
    c.t_ns = vt;
    for (int k = 0; k < 4; ++k) {
      c.roi[k] = roi[k];
      c.bug_roi[k] = slot.bug_roi[k];
    }
    for (int y = 0; y < c.h; ++y)
      std::memcpy(c.px.get() + static_cast<std::size_t>(y) * static_cast<std::size_t>(c.w) * 4,
                  slot.bgra.get() + static_cast<std::size_t>(y0 + y) * slot.stride + static_cast<std::size_t>(x0) * 4,
                  static_cast<std::size_t>(c.w) * 4);
    c.busy.store(true, std::memory_order_release);
    if (!ocr_req_.try_push(i)) c.busy.store(false, std::memory_order_release);
    else if (again) ocr_again_.store(false, std::memory_order_relaxed);
    last_ocr_ns_ = now;
    break;
  }
}

void Pipeline::run_t3() {
  if (pin_) pin_current_thread_to_one_ccd();
  set_pipeline_thread();
  for (;;) {
    UiCommand command;
    while (commands_.try_pop(command)) {
      if (command.type == CmdType::ApplyAttackDir) {
        attack_dir.store(command.u8a == 0 ? -1 : 1, std::memory_order_relaxed);
        dir_manual_ = true;
        dir_by_user.store(1, std::memory_order_relaxed);
        dir_found.store(false, std::memory_order_relaxed);
      } else if (command.type == CmdType::SwapTeams) {
        swap_teams();
        kit_order_done_ = true;  // the user's order wins over the provider's
      } else if (command.type == CmdType::AutoTeams) {
        seed_ok_[0] = seed_ok_[1] = false;
        seed_src_ = 0;
        kit_order_done_ = false;
        kits_.clear();
        for (auto& t : tracker_.tracks) {
          t.team = 0;
          t.team_lock = false;
        }
        dir_manual_ = false;
        dir_by_user.store(0, std::memory_order_relaxed);
        dir_ema_ = dir_w_ = 0.f;
        team_source.store(0, std::memory_order_relaxed);
        dir_found.store(false, std::memory_order_relaxed);
      } else if (command.type == CmdType::SetTeamSeed && (command.u8a == 1 || command.u8a == 2)) {
        seed_req_id_ = command.u16a;
        seed_req_team_ = command.u8a;
      } else if (command.type == CmdType::SetScorebugRoi) {
        for (int k = 0; k < 4; ++k) manual_roi_[k] = static_cast<std::int32_t>(command.f[k]);
        if (manual_roi_[2] <= 0) roi_finder_.reset();
      } else if (command.type == CmdType::SetHalf && (command.u8a == 1 || command.u8a == 2)) {
        set_half(command.u8a == 2);
      } else if (command.type == CmdType::HalfTime) {
        stats_paused_ = command.u8a != 0;
        pause_clock_ms_ = match_.clock_ms;
        pause_t_s_ = play_t_s_;
        pause_last_clock_ = match_.clock_ms;
        pause_clock_change_t_ = play_t_s_;
        pause_clock_stopped_ = false;
        stats_paused.store(stats_paused_, std::memory_order_relaxed);
        if (stats_paused_) set_half(true);
        log_line(stats_paused_ ? "half time: stats paused, second half set" : "half time pause ended by the user");
      } else if (command.type == CmdType::ResetStats) {
        events_.reset();
        flow_.reset();
        flow_dirty_ = true;
        poss_n_ = 0;  // spadl.csv starts again too
        last_event_t_s_ = -1.f;
        log_line("stats reset by the user");
      } else if (command.type == CmdType::TestReplay) {
        request_clip(play_t_s_ - kClipAfterS, nullptr, 2);
      } else if (command.type == CmdType::SetAnchor) {
        set_anchor(command);
      } else if (command.type == CmdType::ResetHomography) {
        calib_.reset();
        cam_prior_.reset();
        for (bool& a : anchor_set_) a = false;
      }
    }
    std::uint32_t index = 0;
    if (!to_track_.pop_until(index, t2_done_)) break;

    FrameSlot& slot = pool_.slot(index);
    const Config cfg = config_.load();
    Marker marker = marker_for(slot.meta.id, slot.meta.width);
    if (!cfg.show_boxes) {  // drawing only; detections still feed tracking and stats
      marker.w = 0;
      marker.h = 0;
    }
    const TimeNs now = now_ns();
    float dt = tracker_params_.dt_default;
    if (last_track_t_ns_ != 0) {
      const float measured = static_cast<float>(now - last_track_t_ns_) * 1.0e-9f;
      if (measured > 0.f && measured < 0.2f) dt = measured;
    }
    last_track_t_ns_ = now;
    if (cfg.iou_match_thresh > 0.f) tracker_params_.iou_hi = cfg.iou_match_thresh;
    tracker_params_.conf_new_track = cfg.conf_player;
    tracker_.update(slot.dets.data(), slot.det_count, dt, last_gmc_, tracker_params_);
    float pcx[64], pcy[64], ccx[64], ccy[64];
    std::uint32_t pairs = 0;
    for (std::uint32_t i = 0; i < slot.det_count && pairs < 64; ++i) {
      const auto id = slot.dets[i].track_id;
      if (id == 0) continue;
      for (std::uint32_t j = 0; j < gmc_n_; ++j) {
        if (gmc_id_[j] != id) continue;
        pcx[pairs] = gmc_px_[j];
        pcy[pairs] = gmc_py_[j];
        ccx[pairs] = slot.dets[i].x + 0.5f * slot.dets[i].w;
        ccy[pairs] = slot.dets[i].y + 0.5f * slot.dets[i].h;
        ++pairs;
        break;
      }
    }
    last_gmc_ = pairs >= 3 ? estimate_translation(pcx, pcy, ccx, ccy, pairs) : GmcTranslation{};
    gmc_n_ = 0;
    for (std::uint32_t i = 0; i < slot.det_count && gmc_n_ < 64; ++i) {
      if (slot.dets[i].track_id == 0) continue;
      gmc_id_[gmc_n_] = slot.dets[i].track_id;
      gmc_px_[gmc_n_] = slot.dets[i].x + 0.5f * slot.dets[i].w;
      gmc_py_[gmc_n_] = slot.dets[i].y + 0.5f * slot.dets[i].h;
      ++gmc_n_;
    }
    update_pitch(slot, cfg);
    pick_ball(slot, cfg);
    update_play(slot, cfg);
    update_match(slot, cfg);
    assign_teams(slot, cfg);
    write_key(slot, cfg);
    // M18: momentum and line heights to present, once a second.
    if (flow_dirty_ || play_t_s_ - flow_pub_t_ >= 1.f) {
      flow_.set_bin(flow_bin());
      flow_buf_.write_slot() = flow_.snapshot();
      flow_buf_.publish();
      flow_pub_t_ = play_t_s_;
      flow_dirty_ = false;
    }
    slot.draw.box_x = marker.x;
    slot.draw.box_y = marker.y;
    slot.draw.box_w = marker.w;
    slot.draw.box_h = marker.h;
    slot.draw.flags = slot.meta.flags;
    slot.meta.t_track_done = now_ns();
    note(2, slot.meta.id, Stage::Track, slot.meta.t_inf_done, slot.meta.t_track_done);

    OverlayState& state = overlay_.write_slot();
    state = {};
    state.frame = slot.meta.id;
    state.t_capture = slot.meta.t_capture;
    state.t_publish = slot.meta.t_track_done;
    state.box_x = marker.x;
    state.box_y = marker.y;
    state.box_w = marker.w;
    state.box_h = marker.h;
    state.width = slot.meta.width;
    state.height = slot.meta.height;
    state.flags = slot.meta.flags;
    state.drops = static_cast<std::uint32_t>(drops.load(std::memory_order_relaxed));
    state.dedupes = static_cast<std::uint32_t>(dedupes.load(std::memory_order_relaxed));
    state.black_frames = static_cast<std::uint32_t>(black_frames.load(std::memory_order_relaxed));
    overlay_.publish();

    UiSnapshot& snap = ui_.write_slot();
    snap = {};
    snap.frame = slot.meta.id;
    snap.drops = state.drops;
    snap.pending_command_warn = static_cast<std::uint32_t>(command_warns.load(std::memory_order_relaxed));
    ui_.publish();

    if (live_) {
      const std::uint32_t displaced = live_present_.publish(index);
      if (displaced != Mailbox::kEmpty) {
        pool_.release(displaced);
        drops.fetch_add(1, std::memory_order_relaxed);
        pool_wake_.notify();
      }
    } else if (!to_present_.push_wait(index, stop_)) {
      pool_.release(index);
      break;
    }
  }
  std::uint32_t leftover = 0;
  while (to_track_.try_pop(leftover)) pool_.release(leftover);
  t3_done_.store(true, std::memory_order_release);
  to_present_.wake();
}

void Pipeline::run_t6() {
  set_telemetry_thread();
  while (!stop_.load(std::memory_order_acquire)) {
    telemetry_.drain([&](const TelemetrySample& sample) { sink_->record(sample); });
    const LatencySnapshot snap = sink_->snapshot();
    const int present = static_cast<int>(Stage::Present);
    present_p50_ns.store(snap.p50_ns[present], std::memory_order_relaxed);
    present_p99_ns.store(snap.p99_ns[present], std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  telemetry_.drain([&](const TelemetrySample& sample) { sink_->record(sample); });
  const LatencySnapshot snap = sink_->snapshot();
  const int present = static_cast<int>(Stage::Present);
  present_p50_ns.store(snap.p50_ns[present], std::memory_order_relaxed);
  present_p99_ns.store(snap.p99_ns[present], std::memory_order_relaxed);
}

}  // namespace touchfc
