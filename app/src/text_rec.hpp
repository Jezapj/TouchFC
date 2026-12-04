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
  // at spaces, boxes shared by length). text: the words joined again. Returns
  // words replaced.
  int reread(const std::uint8_t* bgra, int w, int h, int stride, std::vector<BugWord>& words, std::string& text,
             float min_conf = 0.6f);
  // Recover score tokens missed by Windows OCR using found words as row/gap
  // anchors: reads inter-word gaps (skipping central crests) and right-hand
  // stacked score slots, plus full row strips into row_text.
  bool recover_words(const std::uint8_t* bgra, int w, int h, int stride, const std::vector<BugWord>& anchors,
                     std::vector<BugWord>& out_words, std::string& out_text, std::string& row_text,
                     float min_conf = 0.55f);
  // Read a tight scorebug ROI (in crop coords) directly via horizontal text-band
  // slicing + ppocr_rec, independent of Windows OCR.
  bool read_roi_bands(const std::uint8_t* bgra, int w, int h, int stride, const int roi[4],
                      std::vector<BugWord>& out_words, std::string& out_text, std::string& row_text,
                      float min_conf = 0.55f);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace touchfc
