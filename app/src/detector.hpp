#pragma once

#include "frame_pool.hpp"

#include "touchfc/detection.hpp"
#include "touchfc/detector_presets.hpp"

#include <memory>
#include <string>

namespace touchfc {

// Detector runs on T2. It owns the per-thread scratch (letterbox tensor,
// decode scratch). Every method is called on T2 only.
class Detector {
 public:
  virtual ~Detector() = default;

  // Called once from T2 before the first run. May allocate; returns false on
  // failure with a human-readable message in `error`.
  virtual bool prepare(std::string& error) = 0;

  // Fill slot.dets / slot.det_count using slot.bgra and slot.meta.
  // Must not allocate and must not throw.
  virtual void run(FrameSlot& slot) noexcept = 0;
  // Live thresholds from Config, set on T2 before each run.
  virtual void configure(float score_min, float nms_iou) noexcept {
    (void)score_min;
    (void)nms_iou;
  }

  // Short label for the HUD, e.g. "stub" or "ort-cpu".
  virtual const char* label() const noexcept = 0;
};

// Deterministic stub: paints boxes along a horizontal line driven by frame id.
// Used when no model is supplied so M2's "boxes on screen" works out of the
// box. Replaced by OrtDetector when TOUCHFC_HAS_ORT is defined and a model
// path is given.
std::unique_ptr<Detector> make_stub_detector();

// Optional ORT detector. Reads YOLOv8 heads and DETR-family heads (RT-DETR,
// D-FINE, DEIM, RF-DETR), told apart by the output shapes. Returns nullptr
// with `error` set when ORT is not compiled in or the model cannot be loaded.
std::unique_ptr<Detector> make_ort_detector(const DetectorPreset& preset, std::string& error);

// ORT models run on the GPU (DirectML) when the build has it and a DX12 GPU is
// present, else on the CPU. On: CPU only (--cpu). Call before making models.
void set_inference_cpu_only(bool on) noexcept;

}  // namespace touchfc
