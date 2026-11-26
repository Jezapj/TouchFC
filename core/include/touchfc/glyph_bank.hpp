#pragma once

#include <cmath>
#include <cstdint>

namespace touchfc {

// Per-broadcast score glyphs: what each score value looks like on this
// scorebug, learned from reads the vote already confirmed. A read of the
// pixels that does not go through the OCR: a value the bank knows is read by
// correlation, and a glyph it has never seen says the digit really changed.
// Fixed storage, no allocation.
class GlyphBank {
 public:
  static constexpr int kW = 12, kH = 16, kN = kW * kH;
  static constexpr int kVals = 32;

  // Grey patch of a score box (x, y, w, h in image pixels), widened to at
  // least 0.75 h and padded by h / 8, resampled to kW x kH; zero mean, unit
  // norm. False when off the image or flat.
  static bool patch(const std::uint8_t* bgra, int w, int h, int stride, const float* box, float* out) noexcept {
    if (box[2] <= 0.f || box[3] <= 0.f) return false;
    const float bh = box[3] * 1.25f, bw = std::fmax(box[2], box[3] * 0.75f) + box[3] * 0.25f;
    const float cx = box[0] + box[2] * 0.5f, cy = box[1] + box[3] * 0.5f;
    const float x0 = cx - bw * 0.5f, y0 = cy - bh * 0.5f;
    if (x0 < 0.f || y0 < 0.f || x0 + bw > static_cast<float>(w) || y0 + bh > static_cast<float>(h)) return false;
    float mean = 0.f;
    for (int py = 0; py < kH; ++py)
      for (int px = 0; px < kW; ++px) {
        // Box filter over the cell: a digit may be several pixels per cell.
        const int ax = static_cast<int>(x0 + bw * px / kW), bx = static_cast<int>(x0 + bw * (px + 1) / kW);
        const int ay = static_cast<int>(y0 + bh * py / kH), by = static_cast<int>(y0 + bh * (py + 1) / kH);
        int sum = 0, n = 0;
        for (int y = ay; y <= by && y < h; ++y) {
          const std::uint8_t* p = bgra + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) + ax * 4;
          for (int x = ax; x <= bx && x < w; ++x, p += 4, ++n) sum += p[0] + 2 * p[1] + p[2];
        }
        const float v = n ? static_cast<float>(sum) / (4.f * n) : 0.f;
        out[py * kW + px] = v;
        mean += v;
      }
    mean /= kN;
    float norm = 0.f;
    for (int k = 0; k < kN; ++k) {
      out[k] -= mean;
      norm += out[k] * out[k];
    }
    if (norm < kN * 4.f) return false;  // flat: under 2 levels of spread
    norm = 1.f / std::sqrt(norm);
    for (int k = 0; k < kN; ++k) out[k] *= norm;
    return true;
  }

  static float ncc(const float* a, const float* b) noexcept {
    float d = 0.f;
    for (int k = 0; k < kN; ++k) d += a[k] * b[k];
    return d;
  }

  void clear() noexcept {
    for (int v = 0; v < kVals; ++v) n_[v] = miss_[v] = 0;
  }
  int count(int v) const noexcept { return v >= 0 && v < kVals ? n_[v] : 0; }
  bool empty() const noexcept {
    for (int v = 0; v < kVals; ++v)
      if (n_[v]) return false;
    return true;
  }

  // A confirmed read of value v. Blended in (a running mean, up to 20 reads);
  // a patch far from what v holds is skipped, unless that happens 5 times in
  // a row (the graphic changed): then it replaces it.
  void learn(int v, const float* p) noexcept {
    if (v < 0 || v >= kVals) return;
    float* t = t_[v];
    if (n_[v] && ncc(t, p) < 0.5f) {
      if (++miss_[v] < 5) return;
      n_[v] = 0;
    }
    miss_[v] = 0;
    const float a = 1.f / static_cast<float>(n_[v] + 1);
    float norm = 0.f;
    for (int k = 0; k < kN; ++k) {
      t[k] = n_[v] ? t[k] * (1.f - a) + p[k] * a : p[k];
      norm += t[k] * t[k];
    }
    norm = norm > 0.f ? 1.f / std::sqrt(norm) : 0.f;
    for (int k = 0; k < kN; ++k) t[k] *= norm;
    if (n_[v] < 20) ++n_[v];
  }

  // The best stored value (-1 when empty), its correlation and the next best.
  int match(const float* p, float& best, float& second) const noexcept {
    int bv = -1;
    best = second = -1.f;
    for (int v = 0; v < kVals; ++v) {
      if (!n_[v]) continue;
      const float c = ncc(t_[v], p);
      if (c > best) {
        second = best;
        best = c;
        bv = v;
      } else if (c > second) {
        second = c;
      }
    }
    return bv;
  }

 private:
  float t_[kVals][kN]{};
  std::uint8_t n_[kVals]{};
  std::uint8_t miss_[kVals]{};
};

// What the bank says of one side. value: a known value read with confidence
// (at least min_ncc, 0.04 clear of the next), else -1. novel: the glyph
// matches nothing stored while the score on show (cur) is stored: the digit
// changed to something new.
struct GlyphView {
  int value = -1;
  bool novel = false;
  float ncc = -1.f;
};

inline GlyphView glyph_view(const GlyphBank& b, const float* p, int cur, float min_ncc) noexcept {
  GlyphView g;
  float best = -1.f, second = -1.f;
  const int v = b.match(p, best, second);
  g.ncc = best;
  if (v < 0) return g;
  if (best >= min_ncc && best - second >= 0.04f) g.value = v;
  else if (best < min_ncc - 0.15f && b.count(cur) > 0) g.novel = true;
  return g;
}

}  // namespace touchfc
