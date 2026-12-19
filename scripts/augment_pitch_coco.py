"""Offline zoom / rotate / shear copies of a COCO keypoint pitch dataset.

Roboflow keypoint projects cannot use offline augmentations, and its online ones
only change colour and blur, so a model trained there only ever sees the views
in the set. This writes N extra copies of each train image, zoomed into a random
part of the frame (like a broadcast camera following play), slightly rotated and
sheared, with the keypoints moved to match. Landmarks that leave the frame get
v=0. valid/ and test/ are copied unchanged, so their scores stay comparable.

  pip install pillow numpy
  python augment_pitch_coco.py <export_dir> <out_dir> [--copies 3] [--zoom 1.0 2.0]

Upload <out_dir> to a NEW Roboflow keypoint-detection project (COCO format,
keep the splits), so the originals are not in twice.
"""
import argparse
import json
import math
import os
import random
import shutil

import numpy as np
from PIL import Image


# ifap keypoint indices in or on a penalty area (|x| >= 36 m): goal line,
# goal area, penalty spot and penalty-box corners at both ends.
GOAL_IDS = list(range(0, 13)) + list(range(19, 32))


def forward_matrix(W, H, zoom, angle_deg, shear_deg, cx, cy):
    """Output <- input: move (cx, cy) to the centre, zoom, rotate and shear about it."""
    a, s = math.radians(angle_deg), math.tan(math.radians(shear_deg))
    T1 = np.array([[1, 0, -cx], [0, 1, -cy], [0, 0, 1]], float)
    Z = np.diag([zoom, zoom, 1.0])
    R = np.array([[math.cos(a), -math.sin(a), 0], [math.sin(a), math.cos(a), 0], [0, 0, 1]], float)
    S = np.array([[1, s, 0], [0, 1, 0], [0, 0, 1]], float)
    T2 = np.array([[1, 0, W / 2], [0, 1, H / 2], [0, 0, 1]], float)
    return T2 @ S @ R @ Z @ T1


def augment_one(img, kps, rng, zoom_range, max_angle, max_shear, centre=None):
    W, H = img.size
    zoom = rng.uniform(*zoom_range)
    # Centre the zoom anywhere that keeps the crop inside the picture, or near
    # `centre` (jittered by a third of the crop), clamped the same way.
    hw, hh = W / (2 * zoom), H / (2 * zoom)
    if centre is None:
        cx = rng.uniform(hw, W - hw) if W - hw > hw else W / 2
        cy = rng.uniform(hh, H - hh) if H - hh > hh else H / 2
    else:
        cx = min(max(centre[0] + rng.uniform(-hw, hw) * 0.66, hw), W - hw)
        cy = min(max(centre[1] + rng.uniform(-hh, hh) * 0.66, hh), H - hh)
    M = forward_matrix(W, H, zoom, rng.uniform(-max_angle, max_angle), rng.uniform(-max_shear, max_shear), cx, cy)
    inv = np.linalg.inv(M)
    out = img.transform((W, H), Image.AFFINE, data=tuple(inv[:2].ravel()), resample=Image.BILINEAR)
    k = np.array(kps, float).reshape(-1, 3).copy()
    vis = k[:, 2] > 0
    p = (M @ np.c_[k[:, :2], np.ones(len(k))].T).T
    inside = (p[:, 0] >= 0) & (p[:, 0] < W) & (p[:, 1] >= 0) & (p[:, 1] < H)
    keep = vis & inside
    k[keep, :2] = p[keep, :2]
    k[~keep] = 0
    return out, k


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("export_dir")
    ap.add_argument("out_dir")
    ap.add_argument("--copies", type=int, default=3, help="extra copies per train image")
    ap.add_argument("--zoom", type=float, nargs=2, default=(1.0, 2.0), help="zoom range; 2.0 shows half the width")
    ap.add_argument("--angle", type=float, default=5.0, help="max rotation, degrees")
    ap.add_argument("--shear", type=float, default=4.0, help="max horizontal shear, degrees")
    ap.add_argument("--min-visible", type=int, default=4, help="drop copies with fewer visible landmarks")
    ap.add_argument("--goal-copies", type=int, default=2,
                    help="extra tight copies per train image centred on a penalty-area landmark (set pieces, goal views)")
    ap.add_argument("--goal-zoom", type=float, nargs=2, default=(2.0, 4.0), help="zoom range of the goal copies")
    ap.add_argument("--goal-min-visible", type=int, default=3, help="drop goal copies with fewer visible landmarks")
    ap.add_argument("--seed", type=int, default=0)
    a = ap.parse_args()
    if os.path.exists(a.out_dir) and os.listdir(a.out_dir):
        raise SystemExit(f"{a.out_dir} is not empty")
    rng = random.Random(a.seed)

    for split in ("valid", "test"):
        src = os.path.join(a.export_dir, split)
        if os.path.isdir(src):
            shutil.copytree(src, os.path.join(a.out_dir, split))

    src = os.path.join(a.export_dir, "train")
    dst = os.path.join(a.out_dir, "train")
    os.makedirs(dst)
    with open(os.path.join(src, "_annotations.coco.json"), encoding="utf-8") as f:
        d = json.load(f)
    by_img = {}
    for ann in d["annotations"]:
        by_img.setdefault(ann["image_id"], []).append(ann)
    images, anns = [], []
    next_img = max(i["id"] for i in d["images"]) + 1
    next_ann = max((x["id"] for x in d["annotations"]), default=0) + 1
    dropped = 0
    for im in d["images"]:
        shutil.copy2(os.path.join(src, im["file_name"]), os.path.join(dst, im["file_name"]))
        images.append(im)
        anns.extend(by_img.get(im["id"], []))
        pitch = [x for x in by_img.get(im["id"], []) if x.get("keypoints")]
        if not pitch:
            continue
        base = Image.open(os.path.join(src, im["file_name"])).convert("RGB")
        W, H = base.size
        stem, _ = os.path.splitext(im["file_name"])
        k0 = np.array(pitch[0]["keypoints"], float).reshape(-1, 3)
        goal = [i for i in GOAL_IDS if i < len(k0) and k0[i, 2] > 0]
        jobs = [(f"aug{c}", a.zoom, None, a.min_visible) for c in range(a.copies)]
        if goal:
            jobs += [(f"goal{c}", a.goal_zoom, k0[rng.choice(goal), :2], a.goal_min_visible) for c in range(a.goal_copies)]
        for tag, zoom, centre, min_vis in jobs:
            out, k = augment_one(base, pitch[0]["keypoints"], rng, zoom, a.angle, a.shear, centre)
            nvis = int((k[:, 2] > 0).sum())
            if nvis < min_vis:
                dropped += 1
                continue
            name = f"{stem}_{tag}.jpg"
            out.save(os.path.join(dst, name), quality=92)
            xs, ys = k[k[:, 2] > 0, 0], k[k[:, 2] > 0, 1]
            px, py = 0.05 * W, 0.05 * H
            x0, y0 = max(xs.min() - px, 0.0), max(ys.min() - py, 0.0)
            x1, y1 = min(xs.max() + px, W - 1.0), min(ys.max() + py, H - 1.0)
            images.append({**im, "id": next_img, "file_name": name})
            kp = [round(float(v), 2) if j % 3 < 2 else int(v) for j, v in enumerate(k.ravel())]
            anns.append({**pitch[0], "id": next_ann, "image_id": next_img, "keypoints": kp, "num_keypoints": nvis,
                         "bbox": [round(x0, 2), round(y0, 2), round(x1 - x0, 2), round(y1 - y0, 2)],
                         "area": round((x1 - x0) * (y1 - y0), 2), "segmentation": []})
            next_img += 1
            next_ann += 1
    with open(os.path.join(dst, "_annotations.coco.json"), "w", encoding="utf-8") as f:
        json.dump({**d, "images": images, "annotations": anns}, f)
    print(f"train: {len(d['images'])} originals -> {len(images)} images ({dropped} copies dropped, "
          f"too few landmarks left in view)")


if __name__ == "__main__":
    main()
