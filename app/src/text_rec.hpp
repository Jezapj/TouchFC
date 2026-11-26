#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "touchfc/scorebug.hpp"

namespace touchfc {

// PaddleOCR text recognition (PP-OCR rec, CTC) through ONNX Runtime, run on
// the word boxes Windows OCR finds: the boxes stay, the text is read again by
// a model that is better on digits and stylised fonts. T7 only (allocates).
// Model files: third_party/models/ppocr_rec.onnx and ppocr_dict.txt (one
// character per line). Without them, or built without ONNX Runtime, ready()
// is false and nothing changes.
class TextRec {
 public:
  TextRec();
  ~TextRec();
  bool ready() const noexcept;
  // One line of text in box (x, y, w, h, image pixels). conf: mean
  // probability of the characters read.
  bool read(const std::uint8_t* bgra, int w, int h, int stride, const float* box, std::string& out, float& conf);
  // Each word read again; a read at least min_conf replaces the word (split
  // at spaces, boxes shared by length). Words with non-ASCII text (accented
  // names) are kept. text: the words joined again. Returns words replaced.
  int reread(const std::uint8_t* bgra, int w, int h, int stride, std::vector<BugWord>& words, std::string& text,
             float min_conf = 0.6f);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace touchfc
