#pragma once

#include "touchfc/preprocess.hpp"

#include <cmath>
#include <cstdint>

namespace touchfc {

struct PitchKeypoint {
  float x = 0.f;
  float y = 0.f;
  std::uint8_t id = 0;
};

// YOLOv8-pose, channel-major [1, 5 + 3*K, anchors]: cx, cy, w, h, class
// score, then K triples of (x, y, visibility) in letterbox pixels. One pitch
// fills the frame, so the highest-scoring anchor is the detection.
inline std::uint32_t decode_pitch_pose(const float* output, std::uint32_t num_keypoints,
                                       std::uint32_t num_anchors, float instance_conf,
                                       float keypoint_conf, const LetterboxParams& letterbox,
                                       PitchKeypoint* out, std::uint32_t out_capacity) noexcept {
  if (output == nullptr || num_keypoints == 0 || num_anchors == 0 || out_capacity == 0) return 0;
  const std::size_t stride = num_anchors;
  const float* score = output + 4 * stride;
  std::uint32_t best = 0;
  float best_s = score[0];
  for (std::uint32_t a = 1; a < num_anchors; ++a) {
    if (score[a] > best_s) {
      best_s = score[a];
      best = a;
    }
  }
  if (best_s < instance_conf) return 0;
  const float inv = letterbox.scale > 0.f ? 1.f / letterbox.scale : 1.f;
  const float inv_y = letterbox.scale_y > 0.f ? 1.f / letterbox.scale_y : 1.f;
  std::uint32_t n = 0;
  for (std::uint32_t k = 0; k < num_keypoints && n < out_capacity; ++k) {
    const std::size_t base = static_cast<std::size_t>(5 + 3 * k) * stride;
    const float vis = output[base + 2 * stride + best];
    if (vis < keypoint_conf) continue;
    PitchKeypoint& kp = out[n++];
    kp.x = (output[base + best] - letterbox.pad_x) * inv;
    kp.y = (output[base + stride + best] - letterbox.pad_y) * inv_y;
    kp.id = static_cast<std::uint8_t>(k);
  }
  return n;
}

// RF-DETR keypoint head: logits [Q, logit_stride], keypoints [Q, C*K, D] with K
// slots per class and D >= 3 (x, y in [0,1] of the model input, findable logit,
// ...). Logit columns past C (rfdetr's spare class) are ignored.
// The best (query, class) is the pitch; class 0 is skipped when C > 1, as a
// Roboflow export puts its keypoint-less superclass there. order maps model
// slot -> landmark id, or is null for the same order.
inline std::uint32_t decode_pitch_rfdetr(const float* logits, const float* keypoints, std::uint32_t num_queries,
                                         std::uint32_t num_classes, std::uint32_t logit_stride,
                                         std::uint32_t slots_per_class,
                                         std::uint32_t dim, float instance_conf, float keypoint_conf,
                                         const LetterboxParams& letterbox, const std::uint8_t* order,
                                         PitchKeypoint* out, std::uint32_t out_capacity) noexcept {
  if (logits == nullptr || keypoints == nullptr || num_queries == 0 || num_classes == 0 ||
      logit_stride < num_classes || slots_per_class == 0 || dim < 3 || out_capacity == 0)
    return 0;
  const std::uint32_t c0 = num_classes > 1 ? 1u : 0u;
  std::uint32_t bq = 0, bc = c0;
  float bl = logits[c0];
  for (std::uint32_t q = 0; q < num_queries; ++q) {
    for (std::uint32_t c = c0; c < num_classes; ++c) {
      const float l = logits[static_cast<std::size_t>(q) * logit_stride + c];
      if (l > bl) {
        bl = l;
        bq = q;
        bc = c;
      }
    }
  }
  if (1.f / (1.f + std::exp(-bl)) < instance_conf) return 0;
  // Findable probability >= keypoint_conf, as a logit compare.
  const float kc = std::fmin(std::fmax(keypoint_conf, 1e-4f), 1.f - 1e-4f);
  const float kl = std::log(kc / (1.f - kc));
  const float* kp = keypoints + (static_cast<std::size_t>(bq) * num_classes * slots_per_class +
                                 static_cast<std::size_t>(bc) * slots_per_class) * dim;
  const float inv = letterbox.scale > 0.f ? 1.f / letterbox.scale : 1.f;
  const float inv_y = letterbox.scale_y > 0.f ? 1.f / letterbox.scale_y : 1.f;
  const float sw = static_cast<float>(letterbox.src_w), sh = static_cast<float>(letterbox.src_h);
  std::uint32_t n = 0;
  for (std::uint32_t k = 0; k < slots_per_class && n < out_capacity; ++k) {
    const float* p = kp + static_cast<std::size_t>(k) * dim;
    if (p[2] < kl) continue;
    const float x = (p[0] * static_cast<float>(letterbox.dst_w) - letterbox.pad_x) * inv;
    const float y = (p[1] * static_cast<float>(letterbox.dst_h) - letterbox.pad_y) * inv_y;
    if (x < 0.f || y < 0.f || x >= sw || y >= sh) continue;  // off-frame guesses
    PitchKeypoint& o = out[n++];
    o.x = x;
    o.y = y;
    o.id = order ? order[k] : static_cast<std::uint8_t>(k);
  }
  return n;
}

}  // namespace touchfc
