#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "touchfc/scorebug.hpp"

namespace touchfc {

// Optional PaddleOCR DBNet scene-text detector (third_party/models/ppocr_det.onnx)
// through ONNX Runtime. Finds text boxes regardless of pill colours, gradients,
// or adjacent logos. T7 only (allocates). Without the model or ORT, ready() is false.
class TextDet {
 public:
  TextDet();
  ~TextDet();
  bool ready() const noexcept;
  // Detect text boxes in BGRA image (crop coordinates, reading order).
  bool detect(const std::uint8_t* bgra, int w, int h, int stride, std::vector<BugWord>& boxes);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace touchfc
