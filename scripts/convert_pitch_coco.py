"""Turn a "one class per landmark" Roboflow COCO export into a keypoint dataset.

The football-matchs-kpd_pitch export labels each pitch landmark as its own class
(cul, pbl1, gl1, ...) with one keypoint and a near-zero box. Keypoint trainers
(RF-DETR Keypoint, Roboflow keypoint projects) want one object per image, here
"pitch", carrying every landmark as a keypoint in a fixed order, with v=0 for
landmarks not visible. This script writes that.

  python convert_pitch_coco.py <export_dir> <out_dir> [--drop-touchline-quarters]

<export_dir> holds train/ valid/ test/ with _annotations.coco.json and the images.
Images are copied, not changed. Visible keypoints outside the image are clamped
by at most 2 px, or dropped (set to v=0) if further out. Images with fewer than
4 visible landmarks keep their pitch object but are listed, since no homography
can be fitted from them.
"""
import argparse
import json
import os
import shutil

# Landmark order of the output. Names are the export's class names.
# L/R = left/right goal, u/l = far (upper) / near (lower) touchline.
ORDER = [
    "cul", "pbl1", "gl1", "gl2", "pbl2", "cll",          # left goal line, far to near
    "gl4", "gl3", "pl",                                  # left goal area corners, penalty spot
    "pbl6", "pbl5", "pbl4", "pbl3",                      # left box: corner, D arc x2, corner
    "hlu", "cu", "cd", "hll",                            # halfway line, far to near
    "cl", "cr",                                          # centre circle left / right
    "pbr6", "pbr5", "pbr4", "pbr3",                      # right box: corner, D arc x2, corner
    "pr", "gr4", "gr3",                                  # right penalty spot, goal area corners
    "cur", "pbr1", "gr1", "gr2", "pbr2", "clr",          # right goal line, far to near
    "qlul", "qlur", "qlll", "qllr",                      # touchline points (not painted marks)
]
QUARTERS = {"qlul", "qlur", "qlll", "qllr"}


def convert_split(src, dst, order, report):
    with open(os.path.join(src, "_annotations.coco.json"), encoding="utf-8") as f:
        d = json.load(f)
    name_of = {c["id"]: c["name"] for c in d["categories"]}
    unknown = sorted({n for n in name_of.values() if n not in ORDER and n != "pitch-kpd"})
    if unknown:
        raise SystemExit(f"{src}: classes not in ORDER: {unknown}")
    index = {n: i for i, n in enumerate(order)}
    K = len(order)

    per_image = {i["id"]: {} for i in d["images"]}
    for a in d["annotations"]:
        n = name_of[a["category_id"]]
        if n not in index or not a.get("keypoints"):
            continue
        x, y, v = a["keypoints"][:3]
        if v > 0:
            per_image[a["image_id"]][n] = (x, y)

    os.makedirs(dst, exist_ok=True)
    images, anns = [], []
    for img in d["images"]:
        W, H = img["width"], img["height"]
        kps = [0] * (3 * K)
        xs, ys = [], []
        for n, (x, y) in per_image[img["id"]].items():
            if x < -2 or y < -2 or x > W + 2 or y > H + 2:
                report["dropped out-of-image points"] += 1
                continue
            x = min(max(x, 0.0), W - 1.0)
            y = min(max(y, 0.0), H - 1.0)
            k = index[n]
            kps[3 * k: 3 * k + 3] = [round(x, 2), round(y, 2), 2]
            xs.append(x)
            ys.append(y)
        shutil.copy2(os.path.join(src, img["file_name"]), os.path.join(dst, img["file_name"]))
        images.append(img)
        if not xs:
            report["images with no landmark (kept as negatives)"] += 1
            continue
        if len(xs) < 4:
            report["images with 1-3 landmarks"] += 1
        # Box around the visible landmarks, padded 5% of the image, kept inside it.
        px, py = 0.05 * W, 0.05 * H
        x0, y0 = max(min(xs) - px, 0.0), max(min(ys) - py, 0.0)
        x1, y1 = min(max(xs) + px, W - 1.0), min(max(ys) + py, H - 1.0)
        anns.append({
            "id": len(anns) + 1, "image_id": img["id"], "category_id": 1,
            "bbox": [round(x0, 2), round(y0, 2), round(x1 - x0, 2), round(y1 - y0, 2)],
            "area": round((x1 - x0) * (y1 - y0), 2), "iscrowd": 0,
            "keypoints": kps, "num_keypoints": len(xs), "segmentation": [],
        })

    out = {
        "info": d.get("info", {}), "licenses": d.get("licenses", []), "images": images,
        "categories": [
            {"id": 0, "name": "pitch-kpd", "supercategory": "none"},
            {"id": 1, "name": "pitch", "supercategory": "pitch-kpd", "keypoints": order, "skeleton": []},
        ],
        "annotations": anns,
    }
    with open(os.path.join(dst, "_annotations.coco.json"), "w", encoding="utf-8") as f:
        json.dump(out, f)
    return len(images), len(anns)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("export_dir")
    p.add_argument("out_dir")
    p.add_argument("--drop-touchline-quarters", action="store_true",
                   help="leave out qlul/qlur/qlll/qllr, which are not painted markings")
    a = p.parse_args()
    if os.path.exists(a.out_dir) and os.listdir(a.out_dir):
        raise SystemExit(f"{a.out_dir} is not empty")
    order = [n for n in ORDER if not (a.drop_touchline_quarters and n in QUARTERS)]
    report = {"dropped out-of-image points": 0, "images with no landmark (kept as negatives)": 0,
              "images with 1-3 landmarks": 0}
    for split in ("train", "valid", "test"):
        src = os.path.join(a.export_dir, split)
        if os.path.isdir(src):
            n_img, n_ann = convert_split(src, os.path.join(a.out_dir, split), order, report)
            print(f"{split}: {n_img} images, {n_ann} pitch objects")
    print(f"keypoints per pitch: {len(order)}")
    for k, v in report.items():
        print(f"{k}: {v}")


if __name__ == "__main__":
    main()
