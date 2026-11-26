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

bool ascii(const char* s) {
  for (; *s; ++s)
    if (static_cast<unsigned char>(*s) >= 0x80) return false;
  return true;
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
    const float pad_y = box[3] * 0.15f, pad_x = box[3] * 0.1f;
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
    if (!ascii(wd.s) || !read(bgra, w, h, stride, box, s, conf) || conf < min_conf) {
      out.push_back(wd);
      continue;
    }
    // Split at spaces; each part gets the share of the box its length takes.
    std::size_t len = 0;
    for (const char c : s) len += c != ' ';
    if (!len) {
      out.push_back(wd);
      continue;
    }
    if (std::strcmp(s.c_str(), wd.s) != 0) ++n;
    float x = wd.x;
    const float per = wd.w / static_cast<float>(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
      while (i < s.size() && s[i] == ' ') {
        x += per;
        ++i;
      }
      const std::size_t j = s.find(' ', i);
      const std::size_t e = j == std::string::npos ? s.size() : j;
      if (e > i) {
        BugWord b = wd;
        std::memset(b.s, 0, sizeof(b.s));
        std::memcpy(b.s, s.data() + i, std::min(e - i, sizeof(b.s) - 1));
        b.x = x;
        b.w = per * static_cast<float>(e - i);
        out.push_back(b);
        x += b.w;
      }
      i = e;
    }
  }
  words.swap(out);
  text.clear();
  for (const BugWord& wd : words) {
    if (!text.empty()) text += ' ';
    text += wd.s;
  }
  return n;
}

}  // namespace touchfc
