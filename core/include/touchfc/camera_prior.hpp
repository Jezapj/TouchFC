#pragma once

#include "touchfc/homography.hpp"

#include <algorithm>
#include <cmath>

namespace touchfc {

// The main broadcast camera stands still: it pans, tilts and zooms. Once good
// fits have placed it, a later view of it is a rotation and a focal length, so
// 2 or 3 keypoints fit it where a free homography needs 4.
// Pinhole, square pixels, principal point at the image centre. Pitch is z = 0.
struct CameraPose {
  double f = 0.0;     // focal length, px
  double R[9]{};      // world -> camera, row-major; row 0 is the image x axis
  double C[3]{};      // camera centre, metres
  double roll_deg = 0.0;  // image x axis against the pitch plane
};

namespace camdetail {

inline bool inv3d(const double* m, double* o) noexcept {
  const double d = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
                   m[2] * (m[3] * m[7] - m[4] * m[6]);
  if (!(std::fabs(d) > 1e-300)) return false;
  const double k = 1.0 / d;
  o[0] = (m[4] * m[8] - m[5] * m[7]) * k;
  o[1] = (m[2] * m[7] - m[1] * m[8]) * k;
  o[2] = (m[1] * m[5] - m[2] * m[4]) * k;
  o[3] = (m[5] * m[6] - m[3] * m[8]) * k;
  o[4] = (m[0] * m[8] - m[2] * m[6]) * k;
  o[5] = (m[2] * m[3] - m[0] * m[5]) * k;
  o[6] = (m[3] * m[7] - m[4] * m[6]) * k;
  o[7] = (m[1] * m[6] - m[0] * m[7]) * k;
  o[8] = (m[0] * m[4] - m[1] * m[3]) * k;
  return true;
}

inline double norm3(const double* v) noexcept { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

inline void cross3(const double* a, const double* b, double* o) noexcept {
  o[0] = a[1] * b[2] - a[2] * b[1];
  o[1] = a[2] * b[0] - a[0] * b[2];
  o[2] = a[0] * b[1] - a[1] * b[0];
}

// Orthonormal frame from two directions: a, a x b, a x (a x b); columns.
inline bool triad(const double* a, const double* b, double* T) noexcept {
  double n[3], m[3];
  cross3(a, b, n);
  const double l = norm3(n);
  if (!(l > 1e-9)) return false;
  for (double& v : n) v /= l;
  cross3(a, n, m);
  for (int r = 0; r < 3; ++r) {
    T[r * 3 + 0] = a[r];
    T[r * 3 + 1] = n[r];
    T[r * 3 + 2] = m[r];
  }
  return true;
}

// Rotation of a rotation vector, row-major.
inline void rodrigues(const double* w, double* R) noexcept {
  const double t = norm3(w);
  for (int i = 0; i < 9; ++i) R[i] = (i % 4 == 0) ? 1.0 : 0.0;
  if (t < 1e-12) return;
  const double k[3] = {w[0] / t, w[1] / t, w[2] / t};
  const double K[9] = {0, -k[2], k[1], k[2], 0, -k[0], -k[1], k[0], 0};
  double K2[9];
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 3; ++c) K2[r * 3 + c] = K[r * 3] * K[c] + K[r * 3 + 1] * K[3 + c] + K[r * 3 + 2] * K[6 + c];
  const double s = std::sin(t), v = 1.0 - std::cos(t);
  for (int i = 0; i < 9; ++i) R[i] += s * K[i] + v * K2[i];
}

// Solve A x = b, n <= 7, partial pivoting. A and b are overwritten.
inline bool solve_small(double* A, double* b, int n, double* x) noexcept {
  for (int c = 0; c < n; ++c) {
    int p = c;
    for (int r = c + 1; r < n; ++r)
      if (std::fabs(A[r * n + c]) > std::fabs(A[p * n + c])) p = r;
    if (!(std::fabs(A[p * n + c]) > 1e-300)) return false;
    if (p != c) {
      for (int k = 0; k < n; ++k) std::swap(A[c * n + k], A[p * n + k]);
      std::swap(b[c], b[p]);
    }
    for (int r = c + 1; r < n; ++r) {
      const double m = A[r * n + c] / A[c * n + c];
      for (int k = c; k < n; ++k) A[r * n + k] -= m * A[c * n + k];
      b[r] -= m * b[c];
    }
  }
  for (int r = n - 1; r >= 0; --r) {
    double v = b[r];
    for (int k = r + 1; k < n; ++k) v -= A[r * n + k] * x[k];
    x[r] = v / A[r * n + r];
  }
  return true;
}

}  // namespace camdetail

// Pose -> image->pitch homography in full-frame pixels.
inline bool camera_homography(const CameraPose& p, float img_w, float img_h, Homography& out) noexcept {
  const double* R = p.R;
  const double t[3] = {-(R[0] * p.C[0] + R[1] * p.C[1] + R[2] * p.C[2]),
                       -(R[3] * p.C[0] + R[4] * p.C[1] + R[5] * p.C[2]),
                       -(R[6] * p.C[0] + R[7] * p.C[1] + R[8] * p.C[2])};
  // pitch -> image: [cx 0 0; 0 cy 0; 0 0 1] shift of K [r1 r2 t].
  const double cx = 0.5 * img_w, cy = 0.5 * img_h;
  double G[9];
  for (int c = 0; c < 3; ++c) {
    const double x = c < 2 ? R[0 * 3 + c] : t[0];
    const double y = c < 2 ? R[1 * 3 + c] : t[1];
    const double z = c < 2 ? R[2 * 3 + c] : t[2];
    G[0 * 3 + c] = p.f * x + cx * z;
    G[1 * 3 + c] = p.f * y + cy * z;
    G[2 * 3 + c] = z;
  }
  double Hi[9];
  if (!camdetail::inv3d(G, Hi)) return false;
  double s = 0.0;
  for (const double v : Hi) s += v * v;
  s = 1.0 / std::sqrt(s);
  for (int i = 0; i < 9; ++i) out.h[i] = static_cast<float>(Hi[i] * s);
  out.valid = true;
  out.rms_m = 0.f;
  return true;
}

// Polish a pose against a fit: a 5 x 4 grid of image points and their pitch
// points through the fit, reprojected through the camera (pixels, damped
// Gauss-Newton over log focal, rotation and centre). The closed form alone
// reads noisy fits badly.
inline void refine_camera(const Homography& img_to_pitch, float img_w, float img_h, CameraPose& p) noexcept {
  constexpr int kG = 20;
  double gx[kG], gy[kG], PX[kG], PY[kG];
  int m = 0;
  for (int j = 0; j < 4; ++j) {
    for (int i = 0; i < 5; ++i) {
      const float x = img_w * (0.05f + 0.225f * static_cast<float>(i));
      const float y = img_h * (0.05f + 0.3f * static_cast<float>(j));
      float X, Y;
      if (!apply_homography(img_to_pitch, x, y, X, Y) || std::fabs(X) > 200.f || std::fabs(Y) > 200.f) continue;
      gx[m] = x - 0.5 * img_w;
      gy[m] = y - 0.5 * img_h;
      PX[m] = X;
      PY[m] = Y;
      ++m;
    }
  }
  if (m < 6) return;
  const double f0 = p.f;
  double R0[9], C0[3];
  std::copy(p.R, p.R + 9, R0);
  std::copy(p.C, p.C + 3, C0);
  auto residuals = [&](const double* q, double* r) {
    double dR[9], R[9];
    camdetail::rodrigues(q + 1, dR);
    for (int a = 0; a < 3; ++a)
      for (int b = 0; b < 3; ++b) R[a * 3 + b] = dR[a * 3] * R0[b] + dR[a * 3 + 1] * R0[3 + b] + dR[a * 3 + 2] * R0[6 + b];
    const double f = f0 * std::exp(q[0]);
    const double C[3] = {C0[0] + q[4], C0[1] + q[5], C0[2] + q[6]};
    double cost = 0.0;
    for (int k = 0; k < m; ++k) {
      const double w[3] = {PX[k] - C[0], PY[k] - C[1], -C[2]};
      const double xc = R[0] * w[0] + R[1] * w[1] + R[2] * w[2];
      const double yc = R[3] * w[0] + R[4] * w[1] + R[5] * w[2];
      double zc = R[6] * w[0] + R[7] * w[1] + R[8] * w[2];
      if (zc < 1e-6) zc = 1e-6;
      r[2 * k] = f * xc / zc - gx[k];
      r[2 * k + 1] = f * yc / zc - gy[k];
      cost += r[2 * k] * r[2 * k] + r[2 * k + 1] * r[2 * k + 1];
    }
    return cost;
  };
  constexpr double kStep[7] = {1e-4, 1e-5, 1e-5, 1e-5, 1e-3, 1e-3, 1e-3};
  double q[7]{}, r[2 * kG], r2[2 * kG], J[2 * kG][7];
  double cost = residuals(q, r), lam = 1e-3;
  for (int it = 0; it < 15 && lam < 1e8; ++it) {
    for (int j = 0; j < 7; ++j) {
      double qd[7];
      std::copy(q, q + 7, qd);
      qd[j] += kStep[j];
      residuals(qd, r2);
      for (int k = 0; k < 2 * m; ++k) J[k][j] = (r2[k] - r[k]) / kStep[j];
    }
    double A[49]{}, g[7]{};
    for (int k = 0; k < 2 * m; ++k)
      for (int a = 0; a < 7; ++a) {
        g[a] += J[k][a] * r[k];
        for (int b = 0; b < 7; ++b) A[a * 7 + b] += J[k][a] * J[k][b];
      }
    while (lam < 1e8) {
      double Ad[49], bd[7], step[7];
      std::copy(A, A + 49, Ad);
      for (int a = 0; a < 7; ++a) {
        Ad[a * 7 + a] += lam * (A[a * 7 + a] + 1e-9);
        bd[a] = -g[a];
      }
      double qn[7];
      if (camdetail::solve_small(Ad, bd, 7, step)) {
        for (int a = 0; a < 7; ++a) qn[a] = q[a] + step[a];
        const double c2 = residuals(qn, r2);
        if (c2 < cost) {
          std::copy(qn, qn + 7, q);
          std::copy(r2, r2 + 2 * m, r);
          cost = c2;
          lam *= 0.3;
          break;
        }
      }
      lam *= 10.0;
    }
  }
  double dR[9];
  camdetail::rodrigues(q + 1, dR);
  for (int a = 0; a < 3; ++a)
    for (int b = 0; b < 3; ++b) p.R[a * 3 + b] = dR[a * 3] * R0[b] + dR[a * 3 + 1] * R0[3 + b] + dR[a * 3 + 2] * R0[6 + b];
  p.f = f0 * std::exp(q[0]);
  for (int c = 0; c < 3; ++c) p.C[c] = C0[c] + q[4 + c];
  p.roll_deg = std::asin(std::clamp(p.R[2], -1.0, 1.0)) * 57.29577951308232;
}

// Camera of a fit. False when the fit is not a pinhole view from above the pitch.
inline bool decompose_camera(const Homography& img_to_pitch, float img_w, float img_h, CameraPose& out) noexcept {
  if (!img_to_pitch.valid) return false;
  double Hd[9], G[9];
  for (int i = 0; i < 9; ++i) Hd[i] = img_to_pitch.h[i];
  if (!camdetail::inv3d(Hd, G)) return false;  // pitch -> image
  const double cx = 0.5 * img_w, cy = 0.5 * img_h;
  for (int c = 0; c < 3; ++c) {
    G[0 * 3 + c] -= cx * G[2 * 3 + c];
    G[1 * 3 + c] -= cy * G[2 * 3 + c];
  }
  const double h11 = G[0], h12 = G[1], h21 = G[3], h22 = G[4], h31 = G[6], h32 = G[7];
  // K^-1 h1 and K^-1 h2 are orthogonal and of equal length.
  double f2 = 0.0;
  int k = 0;
  if (std::fabs(h31 * h32) > 1e-15) {
    const double v = -(h11 * h12 + h21 * h22) / (h31 * h32);
    if (v > 0.0) f2 += v, ++k;
  }
  if (std::fabs(h32 * h32 - h31 * h31) > 1e-15) {
    const double v = (h11 * h11 + h21 * h21 - h12 * h12 - h22 * h22) / (h32 * h32 - h31 * h31);
    if (v > 0.0) f2 += v, ++k;
  }
  if (k == 0) return false;
  const double f = std::sqrt(f2 / k);
  if (!(f > 50.0 && f < 1e5)) return false;
  double B[9];
  for (int c = 0; c < 3; ++c) {
    B[0 * 3 + c] = G[0 * 3 + c] / f;
    B[1 * 3 + c] = G[1 * 3 + c] / f;
    B[2 * 3 + c] = G[2 * 3 + c];
  }
  const double b1[3] = {B[0], B[3], B[6]}, b2[3] = {B[1], B[4], B[7]};
  const double n1 = camdetail::norm3(b1), n2 = camdetail::norm3(b2);
  if (!(n1 > 0.0 && n2 > 0.0)) return false;
  double lam = 1.0 / std::sqrt(n1 * n2);
  // The image centre's pitch point is in front of the camera.
  float X, Y;
  if (!apply_homography(img_to_pitch, static_cast<float>(cx), static_cast<float>(cy), X, Y)) return false;
  if ((B[6] * X + B[7] * Y + B[8]) * lam < 0.0) lam = -lam;
  double r1[3], r2[3], r3[3], t[3];
  for (int r = 0; r < 3; ++r) {
    r1[r] = B[r * 3 + 0] * lam;
    r2[r] = B[r * 3 + 1] * lam;
    t[r] = B[r * 3 + 2] * lam;
  }
  const double l1 = camdetail::norm3(r1);
  for (double& v : r1) v /= l1;
  const double d = r1[0] * r2[0] + r1[1] * r2[1] + r1[2] * r2[2];
  for (int r = 0; r < 3; ++r) r2[r] -= d * r1[r];
  const double l2 = camdetail::norm3(r2);
  if (!(l2 > 0.0)) return false;
  for (double& v : r2) v /= l2;
  camdetail::cross3(r1, r2, r3);
  for (int r = 0; r < 3; ++r) {
    out.R[r * 3 + 0] = r1[r];
    out.R[r * 3 + 1] = r2[r];
    out.R[r * 3 + 2] = r3[r];
  }
  for (int c = 0; c < 3; ++c) out.C[c] = -(out.R[0 * 3 + c] * t[0] + out.R[1 * 3 + c] * t[1] + out.R[2 * 3 + c] * t[2]);
  out.f = f;
  out.roll_deg = std::asin(std::clamp(out.R[2], -1.0, 1.0)) * 57.29577951308232;
  refine_camera(img_to_pitch, img_w, img_h, out);
  return std::fabs(out.C[2]) > 1.0 && out.f > 50.0;
}

// Pose with the camera at C from two keypoints (image px -> pitch m): the angle
// between their rays fixes the focal length, the rays then fix the rotation.
inline bool camera_from_pair(const double* C, float img_w, float img_h, float sx0, float sy0, float dx0, float dy0,
                             float sx1, float sy1, float dx1, float dy1, CameraPose& out) noexcept {
  double w0[3] = {dx0 - C[0], dy0 - C[1], -C[2]}, w1[3] = {dx1 - C[0], dy1 - C[1], -C[2]};
  const double lw0 = camdetail::norm3(w0), lw1 = camdetail::norm3(w1);
  if (!(lw0 > 1e-6 && lw1 > 1e-6)) return false;
  for (int i = 0; i < 3; ++i) w0[i] /= lw0, w1[i] /= lw1;
  const double cw = w0[0] * w1[0] + w0[1] * w1[1] + w0[2] * w1[2];
  const double u0 = sx0 - 0.5 * img_w, v0 = sy0 - 0.5 * img_h, u1 = sx1 - 0.5 * img_w, v1 = sy1 - 0.5 * img_h;
  auto cosang = [&](double f) {
    const double a = u0 * u1 + v0 * v1 + f * f;
    return a / std::sqrt((u0 * u0 + v0 * v0 + f * f) * (u1 * u1 + v1 * v1 + f * f));
  };
  double lo = 100.0, hi = 1e5;  // the angle shrinks as f grows
  if (!(cosang(lo) <= cw && cw <= cosang(hi))) return false;
  for (int i = 0; i < 50; ++i) {
    const double m = std::sqrt(lo * hi);
    (cosang(m) < cw ? lo : hi) = m;
  }
  const double f = std::sqrt(lo * hi);
  double c0[3] = {u0, v0, f}, c1[3] = {u1, v1, f};
  const double lc0 = camdetail::norm3(c0), lc1 = camdetail::norm3(c1);
  for (int i = 0; i < 3; ++i) c0[i] /= lc0, c1[i] /= lc1;
  double Tc[9], Tw[9];
  if (!camdetail::triad(c0, c1, Tc) || !camdetail::triad(w0, w1, Tw)) return false;
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 3; ++c)
      out.R[r * 3 + c] = Tc[r * 3 + 0] * Tw[c * 3 + 0] + Tc[r * 3 + 1] * Tw[c * 3 + 1] + Tc[r * 3 + 2] * Tw[c * 3 + 2];
  for (int i = 0; i < 3; ++i) out.C[i] = C[i];
  out.f = f;
  out.roll_deg = std::asin(std::clamp(out.R[2], -1.0, 1.0)) * 57.29577951308232;
  return true;
}

// Keypoint fit with the camera at C: every pair is tried, the pose that keeps
// the most points within inlier_m (then the lowest error) wins. Roll must stay
// within max_roll_deg of roll_deg: a 2-point pose has nothing else to check it.
inline bool fit_camera(const double* C, double roll_deg, float max_roll_deg, float img_w, float img_h,
                       const float* sx, const float* sy, const float* dx, const float* dy, int n, float inlier_m,
                       Homography& out, int& inliers) noexcept {
  inliers = 0;
  out.valid = false;
  float best_rms = 0.f;
  for (int a = 0; a < n; ++a) {
    for (int b = a + 1; b < n; ++b) {
      CameraPose p;
      if (!camera_from_pair(C, img_w, img_h, sx[a], sy[a], dx[a], dy[a], sx[b], sy[b], dx[b], dy[b], p)) continue;
      if (std::fabs(p.roll_deg - roll_deg) > max_roll_deg) continue;
      Homography h;
      if (!camera_homography(p, img_w, img_h, h)) continue;
      int inl = 0;
      float se = 0.f;
      for (int i = 0; i < n; ++i) {
        float X, Y;
        if (!apply_homography(h, sx[i], sy[i], X, Y)) continue;
        const float e = std::hypot(X - dx[i], Y - dy[i]);
        if (e > inlier_m) continue;
        ++inl;
        se += e * e;
      }
      if (inl < 2) continue;
      const float rms = std::sqrt(se / static_cast<float>(inl));
      if (inl > inliers || (inl == inliers && rms < best_rms)) {
        inliers = inl;
        best_rms = rms;
        out = h;
        out.rms_m = rms;
      }
    }
  }
  return out.valid;
}

// Where the camera stands: the per-axis median of the last kSize good fits, so
// a fit from another camera or a bad decomposition does not move it.
class CameraPrior {
 public:
  static constexpr int kSize = 16;
  static constexpr int kReady = 3;

  void reset() noexcept { *this = CameraPrior{}; }
  bool ready() const noexcept { return n_ >= kReady; }
  int samples() const noexcept { return n_; }

  void add(const CameraPose& p) noexcept {
    x_[head_] = static_cast<float>(p.C[0]);
    y_[head_] = static_cast<float>(p.C[1]);
    z_[head_] = static_cast<float>(p.C[2]);
    roll_[head_] = static_cast<float>(p.roll_deg);
    head_ = (head_ + 1) % kSize;
    if (n_ < kSize) ++n_;
  }

  void get(double* C, double& roll_deg) const noexcept {
    C[0] = median(x_);
    C[1] = median(y_);
    C[2] = median(z_);
    roll_deg = median(roll_);
  }

 private:
  float median(const float* v) const noexcept {
    float t[kSize];
    std::copy(v, v + n_, t);
    std::nth_element(t, t + n_ / 2, t + n_);
    return t[n_ / 2];
  }

  float x_[kSize]{}, y_[kSize]{}, z_[kSize]{}, roll_[kSize]{};
  int n_ = 0, head_ = 0;
};

}  // namespace touchfc
