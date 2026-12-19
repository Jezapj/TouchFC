"""Merge Roboflow COCO keypoint pitch exports into one dataset in ifap keypoint order.

Our RF-DETR pitch model, the app's decoder (kIfapToLandmark) and the flip pairs
in train_pitch.py all use the ifap football_field_detection order. Sets made
from Roboflow's sports template (roboflow-jvuqo/football-field-detection and its
forks) label the same 32 landmarks in SoccerPitchConfiguration order, which
differs only in where the centre-circle points sit. This script remaps each
source, prefixes file names so they cannot collide, keeps each source's
train/valid/test split, and writes CREDITS.txt for the CC BY notices.

  python merge_pitch_coco.py <out_dir> --src <ifap_export> ifap --src <broadcast_export> sports

Each order is checked by a homography fit on images with >= 6 landmarks: the
script stops if a source fits the other order better (wrong order given, or a
set with a different layout). Run augment_pitch_coco.py on the merged output,
not before, so every source gets the zoom and goal copies.
"""
import argparse
import json
import os
import shutil

import numpy as np

# ifap slot -> landmark id in SoccerPitchConfiguration ("sports") order.
# Same table as kIfapToLandmark in core/include/touchfc/pitch_landmarks.hpp.
IFAP_TO_SPORTS = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 30, 13, 14,
                  15, 16, 31, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29]

# Landmark positions in metres, sports order (pitch_landmarks.hpp kPitchLandmarkM).
_HX, _HY, _PBX, _PBY, _GBX, _GBY, _SPOT, _CC = 52.5, 34.0, 36.0, 20.16, 47.0, 9.16, 41.5, 9.15
SPORTS_M = np.array([
    (-_HX, _HY), (-_HX, _PBY), (-_HX, _GBY), (-_HX, -_GBY), (-_HX, -_PBY), (-_HX, -_HY),
    (-_GBX, _GBY), (-_GBX, -_GBY), (-_SPOT, 0), (-_PBX, _PBY), (-_PBX, _GBY), (-_PBX, -_GBY),
    (-_PBX, -_PBY), (0, _HY), (0, _CC), (0, -_CC), (0, -_HY), (_PBX, _PBY),
    (_PBX, _GBY), (_PBX, -_GBY), (_PBX, -_PBY), (_SPOT, 0), (_GBX, _GBY), (_GBX, -_GBY),
    (_HX, _HY), (_HX, _PBY), (_HX, _GBY), (_HX, -_GBY), (_HX, -_PBY), (_HX, -_HY),
    (-_CC, 0), (_CC, 0)], float)
IFAP_M = SPORTS_M[IFAP_TO_SPORTS]
# Source slot -> ifap slot.
TO_IFAP = {"ifap": list(range(32)), "sports": [IFAP_TO_SPORTS.index(s) for s in range(32)]}
POS = {"ifap": IFAP_M, "sports": SPORTS_M}


def fit_homography(src_m, img_px):
    """DLT homography pitch -> image and its median reprojection error (px)."""
    def norm(p):
        c, s = p.mean(0), np.sqrt(2) / max(np.linalg.norm(p - p.mean(0), axis=1).mean(), 1e-9)
        return np.array([[s, 0, -s * c[0]], [0, s, -s * c[1]], [0, 0, 1]])
    Ta, Tb = norm(src_m), norm(img_px)
    a = (Ta @ np.c_[src_m, np.ones(len(src_m))].T).T
    b = (Tb @ np.c_[img_px, np.ones(len(img_px))].T).T
    rows = []
    for (x, y, _), (u, v, _) in zip(a, b):
        rows.append([-x, -y, -1, 0, 0, 0, u * x, u * y, u])
        rows.append([0, 0, 0, -x, -y, -1, v * x, v * y, v])
    H = np.linalg.inv(Tb) @ np.linalg.svd(np.array(rows))[2][-1].reshape(3, 3) @ Ta
    p = (H @ np.c_[src_m, np.ones(len(src_m))].T).T
    with np.errstate(divide="ignore", invalid="ignore"):
        err = np.linalg.norm(p[:, :2] / p[:, 2:3] - img_px, axis=1)
    return H, float(np.nanmedian(err))


def mirrored(src_m, img_px):
    """True if pitch -> image is a reflection. A camera above the pitch never
    sees one, wherever it stands; a flip augmentation that moved the points
    without swapping left and right labels does."""
    H, _ = fit_homography(src_m, img_px)
    x, y = src_m.mean(0)
    w = H[2] @ [x, y, 1]
    J = (H[:2, :2] * w - np.outer(H[:2] @ [x, y, 1], H[2, :2])) / w ** 2
    return np.linalg.det(J) > 0  # pitch y points up, image y down: a true view has det < 0


def check_order(anns_by_split, images_by_id, order):
    """Median fit error (% of image width) in the given order vs the other one."""
    other = "sports" if order == "ifap" else "ifap"
    got, alt, n = [], [], 0
    for anns in anns_by_split.values():
        for a in anns:
            k = np.array(a["keypoints"], float).reshape(-1, 3)
            vis = k[:, 2] > 0
            # Only images that hold a centre-circle point tell the orders apart.
            if vis.sum() < 6 or not np.any(vis & (POS[order] != POS[other]).any(1)):
                continue
            W = images_by_id[a["image_id"]]["width"]
            got.append(100 * fit_homography(POS[order][vis], k[vis, :2])[1] / W)
            alt.append(100 * fit_homography(POS[other][vis], k[vis, :2])[1] / W)
            n += 1
    if not n:
        return None
    return n, float(np.median(got)), float(np.median(alt)), other


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out_dir")
    ap.add_argument("--src", nargs=2, action="append", metavar=("EXPORT_DIR", "ORDER"), required=True,
                    help="a Roboflow COCO export and its keypoint order: ifap or sports (repeat per source)")
    ap.add_argument("--no-check", action="store_true", help="skip the keypoint-order check")
    a = ap.parse_args()
    if os.path.exists(a.out_dir) and os.listdir(a.out_dir):
        raise SystemExit(f"{a.out_dir} is not empty")

    out = {s: {"images": [], "annotations": []} for s in ("train", "valid", "test")}
    credits, next_img, next_ann = [], 0, 1
    categories = None
    for n_src, (src_dir, order) in enumerate(a.src):
        if order not in TO_IFAP:
            raise SystemExit(f"order must be ifap or sports, not {order!r}")
        tag = f"s{n_src}_"
        coco = {}
        for split in out:
            path = os.path.join(src_dir, split, "_annotations.coco.json")
            if os.path.isfile(path):
                with open(path, encoding="utf-8") as f:
                    coco[split] = json.load(f)
        if not coco:
            raise SystemExit(f"{src_dir}: no train/valid/test _annotations.coco.json")

        anns_by_split, images_by_id = {}, {}
        for split, d in coco.items():
            kp_cats = [c for c in d["categories"] if c.get("keypoints")]
            if len(kp_cats) != 1 or len(kp_cats[0]["keypoints"]) != 32:
                raise SystemExit(f"{src_dir}/{split}: need one keypoint class with 32 keypoints, got "
                                 f"{[(c['name'], len(c['keypoints'])) for c in kp_cats]}")
            cat = kp_cats[0]["id"]
            anns_by_split[split] = [x for x in d["annotations"] if x["category_id"] == cat and x.get("keypoints")]
            images_by_id.update({(split, i["id"]): i for i in d["images"]})
            for x in anns_by_split[split]:
                x["image_id"] = (split, x["image_id"])
            if categories is None and order == "ifap":
                categories = d["categories"]

        if not a.no_check:
            r = check_order(anns_by_split, images_by_id, order)
            if r is None:
                print(f"{src_dir}: no image with >= 6 landmarks incl. a centre-circle point; order not checked")
            else:
                n, got, alt, other = r
                print(f"{src_dir}: order {order} fits {got:.2f}% of width (median, {n} images), {other} {alt:.2f}%")
                if got > alt:
                    raise SystemExit(f"{src_dir} fits order {other} better than {order}: fix --src, "
                                     f"or pass --no-check if you are sure")

        # Mirrored labels teach left/right wrong: drop the pitch object, keep the image.
        flip = set()
        for anns in anns_by_split.values():
            for x in anns:
                k = np.array(x["keypoints"], float).reshape(-1, 3)
                vis = k[:, 2] > 0
                if vis.sum() >= 5 and mirrored(POS[order][vis], k[vis, :2]):
                    flip.add(x["image_id"])
        if flip:
            print(f"{src_dir}: {len(flip)} images with mirrored labels, kept without a pitch object")

        remap = TO_IFAP[order]
        n_img = 0
        for split, d in coco.items():
            dst = os.path.join(a.out_dir, split)
            os.makedirs(dst, exist_ok=True)
            by_img = {}
            for x in anns_by_split[split]:
                by_img.setdefault(x["image_id"][1], []).append(x)
            for im in d["images"]:
                W, H = im["width"], im["height"]
                name = tag + im["file_name"]
                shutil.copy2(os.path.join(src_dir, split, im["file_name"]), os.path.join(dst, name))
                out[split]["images"].append({**im, "id": next_img, "file_name": name})
                for x in [x for x in by_img.get(im["id"], []) if x["image_id"] not in flip][:1]:  # one pitch
                    k = np.array(x["keypoints"], float).reshape(-1, 3)
                    kp = [0] * 96
                    xs, ys = [], []
                    for s in range(32):
                        u, v, vis = k[s]
                        if vis <= 0 or u < -2 or v < -2 or u > W + 2 or v > H + 2:
                            continue
                        u, v = min(max(u, 0.0), W - 1.0), min(max(v, 0.0), H - 1.0)
                        kp[3 * remap[s]: 3 * remap[s] + 3] = [round(u, 2), round(v, 2), 2]
                        xs.append(u)
                        ys.append(v)
                    if not xs:
                        continue
                    px, py = 0.05 * W, 0.05 * H
                    x0, y0 = max(min(xs) - px, 0.0), max(min(ys) - py, 0.0)
                    x1, y1 = min(max(xs) + px, W - 1.0), min(max(ys) + py, H - 1.0)
                    out[split]["annotations"].append({
                        "id": next_ann, "image_id": next_img, "category_id": 1,
                        "bbox": [round(x0, 2), round(y0, 2), round(x1 - x0, 2), round(y1 - y0, 2)],
                        "area": round((x1 - x0) * (y1 - y0), 2), "iscrowd": 0, "segmentation": [],
                        "keypoints": kp, "num_keypoints": len(xs)})
                    next_ann += 1
                next_img += 1
                n_img += 1
        lic = next((l for d in coco.values() for l in d.get("licenses", [])), {})
        # Roboflow's info.url is a placeholder; README.dataset.txt names the Universe page.
        page = ""
        readme = os.path.join(src_dir, "README.dataset.txt")
        if os.path.isfile(readme):
            with open(readme, encoding="utf-8", errors="replace") as f:
                page = next((w for line in f for w in line.split() if w.startswith("https://universe.")), "")
        credits.append(f"{tag}*  {os.path.basename(os.path.normpath(src_dir))}  ({order} order, {n_img} images)  "
                       f"licence: {lic.get('name', 'not stated')} {lic.get('url', '')}  {page}")
        print(f"{src_dir}: {n_img} images as {tag}*")

    if categories is None:  # no ifap source: write the ifap layout ourselves
        categories = [{"id": 0, "name": "pitch-g8II", "supercategory": "none"},
                      {"id": 1, "name": "pitch", "supercategory": "pitch-g8II",
                       "keypoints": [str(i + 1) for i in range(32)], "skeleton": []}]
    for split, d in out.items():
        if d["images"]:
            with open(os.path.join(a.out_dir, split, "_annotations.coco.json"), "w", encoding="utf-8") as f:
                json.dump({"info": {"description": "merged by merge_pitch_coco.py"}, "licenses": [],
                           "categories": categories, **d}, f)
            print(f"{split}: {len(d['images'])} images, {len(d['annotations'])} pitch objects")
    with open(os.path.join(a.out_dir, "CREDITS.txt"), "w", encoding="utf-8") as f:
        f.write("Sources (credit each CC BY set in the app and docs):\n" + "\n".join(credits) + "\n")


if __name__ == "__main__":
    main()
