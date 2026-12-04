#include "text_det.hpp"

#include "log.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <vector>

#if defined(TOUCHFC_HAS_ORT)
#  include <onnxruntime_cxx_api.h>
#endif

namespace touchfc {

namespace {
constexpr const char* kDetModel = "third_party/models/ppocr_det.onnx";
}  // namespace

#if defined(TOUCHFC_HAS_ORT)

struct TextDet::Impl {
  std::unique_ptr<Ort::Env> env;
  std::unique_ptr<Ort::Session> session;
  std::string in_name, out_name;
  std::vector<float> input;
  bool ok = false;

  Impl() {
    std::ifstream m(kDetModel, std::ios::binary);
    if (!m) return;
    m.close();
    try {
      env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "touchfc_det");
      Ort::SessionOptions opts;
      opts.SetIntraOpNumThreads(1);
      opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
      const std::string p = kDetModel;
      const std::wstring wpath(p.begin(), p.end());
      session = std::make_unique<Ort::Session>(*env, wpath.c_str(), opts);
      Ort::AllocatorWithDefaultOptions alloc;
      in_name = session->GetInputNameAllocated(0, alloc).get();
      out_name = session->GetOutputNameAllocated(0, alloc).get();
      const auto shape = session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
      if (shape.size() != 4 || (shape[1] > 0 && shape[1] != 3)) {
        log_line("paddle det: input is not N x 3 x H x W");
        return;
      }
      ok = true;
      log_line("paddle det: ready");
    } catch (const Ort::Exception& ex) {
      log_line(std::string("paddle det: ") + ex.what());
    }
  }

  bool run(const std::uint8_t* bgra, int w, int h, int stride, std::vector<BugWord>& out) {
    out.clear();
    if (w < 8 || h < 8) return false;
    // DBNet expects multiples of 32; upscale small crops so small text is resolved.
    const float up = h < 96 ? 2.0f : 1.0f;
    const int rw = std::min(960, std::max(32, (static_cast<int>(std::ceil(w * up)) + 31) & ~31));
    const int rh = std::min(960, std::max(32, (static_cast<int>(std::ceil(h * up)) + 31) & ~31));
    const std::size_t plane = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh);
    input.resize(3 * plane);
    // PaddleOCR DBNet standard normalization: BGR/RGB / 255 with ImageNet mean/std.
    static constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
    static constexpr float kStd[3] = {0.229f, 0.224f, 0.225f};
    for (int y = 0; y < rh; ++y) {
      const float sy = std::clamp((y + 0.5f) * h / static_cast<float>(rh) - 0.5f, 0.f, static_cast<float>(h - 1));
      const int iy = static_cast<int>(sy), jy = std::min(iy + 1, h - 1);
      const float fy = sy - iy;
      for (int x = 0; x < rw; ++x) {
        const float sx = std::clamp((x + 0.5f) * w / static_cast<float>(rw) - 0.5f, 0.f, static_cast<float>(w - 1));
        const int ix = static_cast<int>(sx), jx = std::min(ix + 1, w - 1);
        const float fx = sx - ix;
        const std::uint8_t* a = bgra + static_cast<std::size_t>(iy) * stride + ix * 4;
        const std::uint8_t* b = bgra + static_cast<std::size_t>(iy) * stride + jx * 4;
        const std::uint8_t* c = bgra + static_cast<std::size_t>(jy) * stride + ix * 4;
        const std::uint8_t* d = bgra + static_cast<std::size_t>(jy) * stride + jx * 4;
        for (int ch = 0; ch < 3; ++ch) {
          const int bgr = 2 - ch;  // RGB order
          const float v = (a[bgr] * (1 - fx) + b[bgr] * fx) * (1 - fy) + (c[bgr] * (1 - fx) + d[bgr] * fx) * fy;
          input[ch * plane + static_cast<std::size_t>(y) * rw + x] = (v / 255.f - kMean[ch]) / kStd[ch];
        }
      }
    }
    try {
      const std::int64_t shape[4] = {1, 3, rh, rw};
      Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
      Ort::Value in = Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), shape, 4);
      const char* in_names[1] = {in_name.c_str()};
      const char* out_names[1] = {out_name.c_str()};
      auto outs = session->Run(Ort::RunOptions{nullptr}, in_names, &in, 1, out_names, 1);
      const auto os = outs[0].GetTensorTypeAndShapeInfo().GetShape();
      if (os.size() != 4 || os[2] != rh || os[3] != rw) return false;
      const float* prob = outs[0].GetTensorData<float>();
      std::vector<std::uint8_t> vis(plane, 0);
      std::vector<int> stack;
      stack.reserve(256);
      const float sx_inv = static_cast<float>(w) / static_cast<float>(rw);
      const float sy_inv = static_cast<float>(h) / static_cast<float>(rh);
      for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
          const std::size_t idx = static_cast<std::size_t>(y) * rw + x;
          if (vis[idx] || prob[idx] <= 0.3f) continue;
          vis[idx] = 1;
          stack.clear();
          stack.push_back(static_cast<int>(idx));
          int x0 = x, x1 = x, y0 = y, y1 = y, cnt = 0;
          float sum_p = 0.f;
          while (!stack.empty()) {
            const int cur = stack.back();
            stack.pop_back();
            const int cy = cur / rw, cx = cur % rw;
            ++cnt;
            sum_p += prob[cur];
            x0 = std::min(x0, cx);
            x1 = std::max(x1, cx);
            y0 = std::min(y0, cy);
            y1 = std::max(y1, cy);
            const int nb[4][2] = {{cx - 1, cy}, {cx + 1, cy}, {cx, cy - 1}, {cx, cy + 1}};
            for (const auto& q : nb) {
              if (q[0] < 0 || q[1] < 0 || q[0] >= rw || q[1] >= rh) continue;
              const std::size_t ni = static_cast<std::size_t>(q[1]) * rw + q[0];
              if (!vis[ni] && prob[ni] > 0.3f) {
                vis[ni] = 1;
                stack.push_back(static_cast<int>(ni));
              }
            }
          }
          if (cnt < 6 || sum_p / static_cast<float>(cnt) < 0.5f) continue;
          // Unclip DBNet shrunk text core back to full character height/width.
          const float bw = (x1 - x0 + 1) * sx_inv;
          const float bh = (y1 - y0 + 1) * sy_inv;
          const float unclip = 0.25f * std::min(bw, bh);
          const float fx0 = std::max(0.f, x0 * sx_inv - unclip);
          const float fy0 = std::max(0.f, y0 * sy_inv - unclip);
          const float fx1 = std::min(static_cast<float>(w), (x1 + 1) * sx_inv + unclip);
          const float fy1 = std::min(static_cast<float>(h), (y1 + 1) * sy_inv + unclip);
          if (fx1 - fx0 < 4.f || fy1 - fy0 < 6.f) continue;
          BugWord bw_out;
          bw_out.x = fx0;
          bw_out.y = fy0;
          bw_out.w = fx1 - fx0;
          bw_out.h = fy1 - fy0;
          bw_out.s[0] = '?';
          bw_out.s[1] = '\0';
          out.push_back(bw_out);
        }
      }
      // Sort in reading order (rows top to bottom, each left to right).
      std::sort(out.begin(), out.end(),
                [](const BugWord& a, const BugWord& b) { return a.y + 0.5f * a.h < b.y + 0.5f * b.h; });
      for (std::size_t i = 0; i < out.size();) {
        std::size_t j = i + 1;
        while (j < out.size() &&
               (out[j].y + 0.5f * out[j].h) - (out[i].y + 0.5f * out[i].h) <= 0.6f * std::max(out[i].h, out[j].h))
          ++j;
        std::sort(out.begin() + static_cast<std::ptrdiff_t>(i), out.begin() + static_cast<std::ptrdiff_t>(j),
                  [](const BugWord& a, const BugWord& b) { return a.x < b.x; });
        i = j;
      }
      return !out.empty();
    } catch (const Ort::Exception& ex) {
      log_line(std::string("paddle det: ") + ex.what());
      ok = false;
      return false;
    }
  }
};

TextDet::TextDet() : impl_(std::make_unique<Impl>()) {}
TextDet::~TextDet() = default;
bool TextDet::ready() const noexcept { return impl_ && impl_->ok; }

bool TextDet::detect(const std::uint8_t* bgra, int w, int h, int stride, std::vector<BugWord>& boxes) {
  if (!ready()) return false;
  return impl_->run(bgra, w, h, stride, boxes);
}

#else

struct TextDet::Impl {};
TextDet::TextDet() = default;
TextDet::~TextDet() = default;
bool TextDet::ready() const noexcept { return false; }
bool TextDet::detect(const std::uint8_t*, int, int, int, std::vector<BugWord>&) { return false; }

#endif

}  // namespace touchfc
