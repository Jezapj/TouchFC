#include "text_rec.hpp"

#include "log.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

#if defined(TOUCHFC_HAS_ORT)
#  include "touchfc/ctc.hpp"

#  include <onnxruntime_cxx_api.h>
#endif

namespace touchfc {

namespace {

constexpr const char* kModel = "third_party/models/ppocr_rec.onnx";
constexpr const char* kDict = "third_party/models/ppocr_dict.txt";

void append_split_word(const float box[4], const std::string& s, std::vector<BugWord>& out) {
  std::size_t len = 0;
  for (const char c : s) len += c != ' ';
  if (!len) return;
  float x = box[0];
  const float per = box[2] / static_cast<float>(s.size());
  std::size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && s[i] == ' ') {
      x += per;
      ++i;
    }
    const std::size_t j = s.find(' ', i);
    const std::size_t e = j == std::string::npos ? s.size() : j;
    if (e > i) {
      BugWord b{};
      std::memcpy(b.s, s.data() + i, std::min(e - i, sizeof(b.s) - 1));
      b.x = x;
      b.y = box[1];
      b.w = per * static_cast<float>(e - i);
      b.h = box[3];
      out.push_back(b);
      x += b.w;
    }
    i = e;
  }
}

std::string join_words(const std::vector<BugWord>& words) {
  std::string t;
  for (const BugWord& wd : words) {
    if (!wd.s[0]) continue;
    if (!t.empty()) t += ' ';
    t += wd.s;
  }
  return t;
}

}  // namespace

#if defined(TOUCHFC_HAS_ORT)

struct TextRec::Impl {
  std::unique_ptr<Ort::Env> env;
  std::unique_ptr<Ort::Session> session;
  std::string in_name, out_name;
  int in_h = 48, in_w = -1;  // -1: any width
  std::vector<std::string> dict;
  std::vector<float> input;
  bool ok = false;

  Impl() {
    std::ifstream f(kDict, std::ios::binary);
    if (!f) return;
    for (std::string line; std::getline(f, line);) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      dict.push_back(line);
    }
    std::ifstream m(kModel, std::ios::binary);
    if (!m || dict.empty()) return;
    m.close();
    try {
      env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "touchfc_rec");
      Ort::SessionOptions opts;
      opts.SetIntraOpNumThreads(1);  // T7: leave the cores to inference
      opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
      const std::string p = kModel;
      const std::wstring wpath(p.begin(), p.end());
      session = std::make_unique<Ort::Session>(*env, wpath.c_str(), opts);
      Ort::AllocatorWithDefaultOptions alloc;
      in_name = session->GetInputNameAllocated(0, alloc).get();
      out_name = session->GetOutputNameAllocated(0, alloc).get();
      const auto shape = session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
      if (shape.size() != 4 || (shape[1] > 0 && shape[1] != 3)) {
        log_line("paddle rec: input is not N x 3 x H x W");
        return;
      }
      if (shape[2] > 0) in_h = static_cast<int>(shape[2]);
      in_w = shape[3] > 0 ? static_cast<int>(shape[3]) : -1;
      ok = true;
      log_line("paddle rec: ready (" + std::to_string(dict.size()) + " characters, input height " +
               std::to_string(in_h) + ")");
    } catch (const Ort::Exception& ex) {
      log_line(std::string("paddle rec: ") + ex.what());
    }
  }

  // Bilinear resize of the padded box to in_h tall, BGR scaled to [-1, 1]
  // (PaddleOCR's own preprocessing), NCHW; padding past the text is 0.
  bool run(const std::uint8_t* bgra, int w, int h, int stride, const float* box, std::string& out, float& conf) {
    const float pad_y = std::max(2.f, box[3] * 0.18f), pad_x = std::max(2.f, box[3] * 0.22f);
    const float x0 = std::max(0.f, box[0] - pad_x), y0 = std::max(0.f, box[1] - pad_y);
    const float x1 = std::min(static_cast<float>(w), box[0] + box[2] + pad_x);
    const float y1 = std::min(static_cast<float>(h), box[1] + box[3] + pad_y);
    const float bw = x1 - x0, bh = y1 - y0;
    if (bw < 2.f || bh < 4.f) return false;
    int tw = static_cast<int>(std::ceil(in_h * bw / bh));
    tw = std::clamp(tw, 16, 960);
    const int W = in_w > 0 ? in_w : std::max(tw, 16);
    if (in_w > 0) tw = std::min(tw, in_w);
    const std::size_t plane = static_cast<std::size_t>(in_h) * static_cast<std::size_t>(W);
    input.assign(3 * plane, 0.f);
    for (int y = 0; y < in_h; ++y) {
      const float sy = std::clamp(y0 + (y + 0.5f) * bh / in_h - 0.5f, 0.f, static_cast<float>(h - 1));
      const int iy = static_cast<int>(sy), jy = std::min(iy + 1, h - 1);
      const float fy = sy - iy;
      for (int x = 0; x < tw; ++x) {
        const float sx = std::clamp(x0 + (x + 0.5f) * bw / tw - 0.5f, 0.f, static_cast<float>(w - 1));
        const int ix = static_cast<int>(sx), jx = std::min(ix + 1, w - 1);
        const float fx = sx - ix;
        const std::uint8_t* a = bgra + static_cast<std::size_t>(iy) * stride + ix * 4;
        const std::uint8_t* b = bgra + static_cast<std::size_t>(iy) * stride + jx * 4;
        const std::uint8_t* c = bgra + static_cast<std::size_t>(jy) * stride + ix * 4;
        const std::uint8_t* d = bgra + static_cast<std::size_t>(jy) * stride + jx * 4;
        for (int ch = 0; ch < 3; ++ch) {
          const float v = (a[ch] * (1 - fx) + b[ch] * fx) * (1 - fy) + (c[ch] * (1 - fx) + d[ch] * fx) * fy;
          input[ch * plane + static_cast<std::size_t>(y) * W + x] = v / 127.5f - 1.f;
        }
      }
    }
    try {
      const std::int64_t shape[4] = {1, 3, in_h, W};
      Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
      Ort::Value in = Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), shape, 4);
      const char* in_names[1] = {in_name.c_str()};
      const char* out_names[1] = {out_name.c_str()};
      auto outs = session->Run(Ort::RunOptions{nullptr}, in_names, &in, 1, out_names, 1);
      const auto os = outs[0].GetTensorTypeAndShapeInfo().GetShape();
      if (os.size() != 3) return false;
      ctc_greedy(outs[0].GetTensorData<float>(), static_cast<int>(os[1]), static_cast<int>(os[2]), dict, out, conf);
      return true;
    } catch (const Ort::Exception& ex) {
      log_line(std::string("paddle rec: ") + ex.what());
      ok = false;
      return false;
    }
  }
};

TextRec::TextRec() : impl_(std::make_unique<Impl>()) {}
TextRec::~TextRec() = default;
bool TextRec::ready() const noexcept { return impl_ && impl_->ok; }

bool TextRec::read(const std::uint8_t* bgra, int w, int h, int stride, const float* box, std::string& out,
                   float& conf) {
  if (!ready()) return false;
  return impl_->run(bgra, w, h, stride, box, out, conf);
}

#else

struct TextRec::Impl {};
TextRec::TextRec() = default;
TextRec::~TextRec() = default;
bool TextRec::ready() const noexcept { return false; }
bool TextRec::read(const std::uint8_t*, int, int, int, const float*, std::string&, float&) { return false; }

#endif

int TextRec::reread(const std::uint8_t* bgra, int w, int h, int stride, std::vector<BugWord>& words, std::string& text,
                    float min_conf) {
  if (!ready()) return 0;
  std::vector<BugWord> out;
  out.reserve(words.size() + 4);
  int n = 0;
  std::string s;
  for (const BugWord& wd : words) {
    const float box[4] = {wd.x, wd.y, wd.w, wd.h};
    float conf = 0.f;
    if (!read(bgra, w, h, stride, box, s, conf) || conf < min_conf) {
      out.push_back(wd);
      continue;
    }
    const std::size_t before = out.size();
    append_split_word(box, s, out);
    if (out.size() == before) {
      out.push_back(wd);
      continue;
    }
    if (std::strcmp(s.c_str(), wd.s) != 0) ++n;
  }
  words.swap(out);
  text = join_words(words);
  return n;
}

bool TextRec::recover_words(const std::uint8_t* bgra, int w, int h, int stride, const std::vector<BugWord>& anchors,
                            std::vector<BugWord>& out_words, std::string& out_text, std::string& row_text,
                            float min_conf) {
  out_words.clear();
  out_text.clear();
  row_text.clear();
  if (!ready() || anchors.empty()) return false;

  std::vector<BugWord> sorted = anchors;
  std::sort(sorted.begin(), sorted.end(),
            [](const BugWord& a, const BugWord& b) { return a.y + 0.5f * a.h < b.y + 0.5f * b.h; });

  struct Row {
    std::vector<BugWord> ws;
    float cy = 0.f, max_h = 0.f;
  };
  std::vector<Row> rows;
  for (const BugWord& wd : sorted) {
    if (wd.h <= 0.f || wd.w <= 0.f) continue;
    const float cy = wd.y + 0.5f * wd.h;
    bool placed = false;
    for (Row& r : rows) {
      if (std::fabs(cy - r.cy) <= 0.7f * std::max(wd.h, r.max_h)) {
        r.ws.push_back(wd);
        r.max_h = std::max(r.max_h, wd.h);
        float sum = 0.f;
        for (const BugWord& q : r.ws) sum += q.y + 0.5f * q.h;
        r.cy = sum / static_cast<float>(r.ws.size());
        placed = true;
        break;
      }
    }
    if (!placed) rows.push_back({{wd}, cy, wd.h});
  }

  auto try_box = [&](const float b[4], std::vector<BugWord>& dst) -> bool {
    if (b[2] < 4.f || b[3] < 6.f) return false;
    std::string s;
    float conf = 0.f;
    if (!read(bgra, w, h, stride, b, s, conf) || conf < min_conf) return false;
    const std::size_t before = dst.size();
    append_split_word(b, s, dst);
    return dst.size() > before;
  };

  for (Row& r : rows) {
    std::sort(r.ws.begin(), r.ws.end(), [](const BugWord& a, const BugWord& b) { return a.x < b.x; });
    float x0 = r.ws.front().x, y0 = r.ws.front().y;
    float x1 = r.ws.front().x + r.ws.front().w, y1 = r.ws.front().y + r.ws.front().h;
    for (const BugWord& wd : r.ws) {
      x0 = std::min(x0, wd.x);
      y0 = std::min(y0, wd.y);
      x1 = std::max(x1, wd.x + wd.w);
      y1 = std::max(y1, wd.y + wd.h);
    }
    const float rh = y1 - y0;
    const float py0 = std::max(0.f, y0 - 0.35f * rh);
    const float py1 = std::min(static_cast<float>(h), y1 + 0.35f * rh);
    const float ph = py1 - py0;

    for (std::size_t i = 0; i < r.ws.size(); ++i) {
      out_words.push_back(r.ws[i]);
      if (i + 1 < r.ws.size()) {
        const float gx0 = r.ws[i].x + r.ws[i].w;
        const float gx1 = r.ws[i + 1].x;
        const float gw = gx1 - gx0;
        if (gw >= 1.2f * rh) {
          // Wide gap (e.g. PL lion crest between scores): sample outer 42% on each side.
          const float span = 0.42f * gw;
          const float lb[4] = {std::max(0.f, gx0 - 0.1f * rh), py0, span + 0.1f * rh, ph};
          const float rb[4] = {std::max(0.f, gx1 - span), py0, std::min(static_cast<float>(w) - (gx1 - span), span + 0.1f * rh), ph};
          try_box(lb, out_words);
          try_box(rb, out_words);
        } else if (gw >= 0.75f * rh) {
          const float gb[4] = {gx0, py0, gw, ph};
          try_box(gb, out_words);
        }
      }
    }
    // Right-hand extension for stacked scorebugs where scores sit right of team codes.
    // Also try skipping 0.85*rh past any vertical accent stripe (pad_x expands left ~0.35*rh).
    const float rx1 = std::min(static_cast<float>(w), x1 + 3.4f * rh);
    if (rx1 - x1 >= 0.6f * rh) {
      const float rb0[4] = {x1, py0, rx1 - x1, ph};
      const float sx_skip = std::min(static_cast<float>(w), x1 + 0.85f * rh);
      const float rb1[4] = {sx_skip, py0, std::max(0.f, rx1 - sx_skip), ph};
      std::string s0, s1;
      float c0 = 0.f, c1 = 0.f;
      const bool ok0 = rb0[2] >= 4.f && read(bgra, w, h, stride, rb0, s0, c0) && c0 >= min_conf;
      const bool ok1 = rb1[2] >= 4.f && read(bgra, w, h, stride, rb1, s1, c1) && c1 >= min_conf;
      if (ok1 && (!ok0 || c1 >= c0)) append_split_word(rb1, s1, out_words);
      else if (ok0) append_split_word(rb0, s0, out_words);
    }
    // Full row strip read for row_text fallback (e.g. "00:34 RMA0-0 GIR", "LIV2-1TOT", "90:00 BAR5").
    const float sx0 = std::max(0.f, x0 - 0.3f * rh);
    const float sx1 = std::min(static_cast<float>(w), x1 + 3.2f * rh);
    const float sb[4] = {sx0, py0, sx1 - sx0, ph};
    std::string rs;
    float rc = 0.f;
    if (read(bgra, w, h, stride, sb, rs, rc) && rc >= min_conf && !rs.empty()) {
      if (!row_text.empty()) row_text += ' ';
      row_text += rs;
    }
  }
  out_text = join_words(out_words);
  return !out_words.empty() || !row_text.empty();
}

bool TextRec::read_roi_bands(const std::uint8_t* bgra, int w, int h, int stride, const int roi[4],
                             std::vector<BugWord>& out_words, std::string& out_text, std::string& row_text,
                             float min_conf) {
  out_words.clear();
  out_text.clear();
  row_text.clear();
  if (!ready() || !roi || roi[2] < 16 || roi[3] < 10) return false;
  const int rx0 = std::clamp(roi[0], 0, w - 1);
  const int ry0 = std::clamp(roi[1], 0, h - 1);
  const int rw = std::min(roi[2], w - rx0);
  const int rh = std::min(roi[3], h - ry0);
  if (rw < 16 || rh < 10) return false;

  // Per-row count of strong colour-gradient pixels (ignores 2 px outer border).
  const int bx = rw > 8 ? 2 : 0;
  std::vector<int> row_cnt(static_cast<std::size_t>(rh), 0);
  for (int y = 1; y < rh; ++y) {
    const std::uint8_t* cur = bgra + static_cast<std::size_t>(ry0 + y) * stride + rx0 * 4;
    const std::uint8_t* prv = bgra + static_cast<std::size_t>(ry0 + y - 1) * stride + rx0 * 4;
    int cnt = 0;
    for (int x = std::max(1, bx); x < rw - bx; ++x) {
      const std::uint8_t* p = cur + x * 4;
      const std::uint8_t* l = p - 4;
      const std::uint8_t* u = prv + x * 4;
      int g = 0;
      for (int c = 0; c < 3; ++c) {
        const int gx = std::abs(static_cast<int>(p[c]) - static_cast<int>(l[c]));
        const int gy = std::abs(static_cast<int>(p[c]) - static_cast<int>(u[c]));
        g = std::max(g, gx + gy);
      }
      if (g > 35) ++cnt;
    }
    row_cnt[static_cast<std::size_t>(y)] = cnt;
  }

  const int thr = std::max(4, rw * 35 / 1000);
  const int gap_allow = std::max(2, rh * 3 / 100);
  std::vector<std::pair<int, int>> bands;
  bool in_b = false;
  int b0 = 0;
  for (int y = 0; y < rh; ++y) {
    const bool act = row_cnt[static_cast<std::size_t>(y)] >= thr;
    if (act && !in_b) {
      in_b = true;
      b0 = y;
    } else if (!act && in_b) {
      if (!bands.empty() && b0 - bands.back().second <= gap_allow) bands.back().second = y;
      else bands.push_back({b0, y});
      in_b = false;
    }
  }
  if (in_b) {
    if (!bands.empty() && b0 - bands.back().second <= gap_allow) bands.back().second = rh;
    else bands.push_back({b0, rh});
  }

  std::vector<std::pair<int, int>> clean;
  for (const auto& b : bands) {
    const int bh = b.second - b.first;
    if (bh < 8) continue;
    if (bh > rh * 48 / 100 && rh >= 60) {
      const int ma = b.first + bh / 4, mb = b.second - bh / 4;
      int best_y = ma, best_v = row_cnt[static_cast<std::size_t>(ma)];
      for (int y = ma + 1; y < mb; ++y)
        if (row_cnt[static_cast<std::size_t>(y)] < best_v) best_v = row_cnt[static_cast<std::size_t>(y)], best_y = y;
      clean.push_back({b.first, best_y});
      clean.push_back({best_y, b.second});
    } else {
      clean.push_back(b);
    }
  }
  if (clean.empty()) {
    clean.push_back({0, rh});
    if (rh >= 60) {
      clean.push_back({0, rh / 2});
      clean.push_back({rh / 2, rh});
    }
  }

  for (const auto& b : clean) {
    const int bh = b.second - b.first;
    if (bh < 6) continue;
    const int pad = std::max(2, bh * 22 / 100);
    const int py0 = std::max(0, ry0 + b.first - pad);
    const int py1 = std::min(h, ry0 + b.second + pad);
    const float full_box[4] = {static_cast<float>(rx0), static_cast<float>(py0), static_cast<float>(rw),
                               static_cast<float>(py1 - py0)};
    std::string fs;
    float fc = 0.f;
    if (read(bgra, w, h, stride, full_box, fs, fc) && fc >= min_conf && !fs.empty()) {
      if (!row_text.empty()) row_text += ' ';
      row_text += fs;
    }
    if (rw > 2.5f * static_cast<float>(bh)) {
      const float lb[4] = {static_cast<float>(rx0), static_cast<float>(py0), static_cast<float>(rw) * 0.46f,
                           static_cast<float>(py1 - py0)};
      const float rb[4] = {static_cast<float>(rx0) + static_cast<float>(rw) * 0.54f, static_cast<float>(py0),
                           static_cast<float>(rw) * 0.46f, static_cast<float>(py1 - py0)};
      const float rt[4] = {static_cast<float>(rx0) + static_cast<float>(rw) * 0.72f, static_cast<float>(py0),
                           static_cast<float>(rw) * 0.28f, static_cast<float>(py1 - py0)};
      for (const float* sub : {lb, rb}) {
        std::string ss;
        float sc = 0.f;
        if (read(bgra, w, h, stride, sub, ss, sc) && sc >= min_conf) append_split_word(sub, ss, out_words);
      }
      // Also check right-hand score column for stacked scorebugs when rb split a middle code.
      std::string rts;
      float rtc = 0.f;
      if (read(bgra, w, h, stride, rt, rts, rtc) && rtc >= min_conf) append_split_word(rt, rts, out_words);
    } else {
      if (fc >= min_conf) append_split_word(full_box, fs, out_words);
    }
  }
  out_text = join_words(out_words);
  return !out_words.empty() || !row_text.empty();
}

}  // namespace touchfc
