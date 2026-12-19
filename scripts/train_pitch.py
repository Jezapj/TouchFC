"""Train the TouchFC pitch keypoint model (RF-DETR Keypoint Preview) and export ONNX.

Standalone: runs on Kaggle, Colab or any CUDA machine. Uses the COCO keypoint
export made by augment_pitch_coco.py (ifap football_field_detection v7, or
that merged with other sets by merge_pitch_coco.py, plus zoomed/rotated and
goal-zoom train copies): train/, valid/, test/, each with
_annotations.coco.json, one "pitch" object with 32 keypoints per image.

  pip install "rfdetr[train,augment,onnx]==1.13.2"
  python train_pitch.py --dataset-dir <dataset>            # train, then export
  python train_pitch.py --export-only                      # export the best checkpoint in --out
  python train_pitch.py --resume <dir or last.ckpt>        # continue a stopped run
  python train_pitch.py --smoke --batch 1                  # 1 epoch on 8 images, CPU is fine

Kaggle: on a 12 h session limit, run training under `timeout 11h`, then
--export-only. If training was cut short, attach that notebook version's output
as an input to a new run and pass --resume (it finds last.ckpt there).

Output in --out: checkpoint_best_ema.pth (or _total), last.ckpt, and
export/touchfc_pitch.onnx. Copy the .onnx to third_party/models/ on the TouchFC
PC and add it to "pitch_models" in config/detectors.json.

Licences: RF-DETR Keypoint Preview code and weights are Apache 2.0; the ifap
dataset is CC BY 4.0 (credit it, and every set listed in the merge's CREDITS.txt). Do not use the RF-DETR Pose models (PML-1.0).
"""
import argparse
import glob
import json
import os
import random
import shutil
import sys

# Dataset keypoint slot pairs that swap on a horizontal flip: each slot with
# its mirror across the halfway line, in the ifap order (slot -> TouchFC
# landmark via kIfapToLandmark in core/include/touchfc/pitch_landmarks.hpp).
# Checked on the train labels: flipped and swapped labels fit the pitch with
# the same error and orientation as the originals. Slots 14-17 (halfway line
# and centre circle top/bottom) map onto themselves.
FLIP_PAIRS = [0, 26, 1, 27, 2, 28, 3, 29, 4, 30, 5, 31, 6, 24, 7, 25,
              8, 23, 9, 19, 10, 20, 11, 21, 12, 22, 13, 18]

# Online augmentation on top of the offline zoom/rotate copies. Photometric
# only, plus the pair-aware flip. Broadcast footage varies in grading, light,
# compression and motion blur, not in viewpoint tricks a flip can't cover.
AUG = {
    "HorizontalFlip": {"p": 0.5},
    "RandomBrightnessContrast": {"brightness_limit": 0.2, "contrast_limit": 0.2, "p": 0.5},
    "HueSaturationValue": {"hue_shift_limit": 8, "sat_shift_limit": 25, "val_shift_limit": 15, "p": 0.4},
    "MotionBlur": {"blur_limit": [3, 7], "p": 0.15},
    "GaussNoise": {"std_range": [0.01, 0.04], "p": 0.15},
}
NUM_KEYPOINTS = 32
SPLITS = ("train", "valid", "test")


def find_dataset(given):
    if given:
        roots = [given]
    else:
        roots = ["/kaggle/input", "."]
    for root in roots:
        hits = sorted(glob.glob(os.path.join(root, "**", "train", "_annotations.coco.json"), recursive=True))
        if hits:
            return os.path.abspath(os.path.dirname(os.path.dirname(hits[0])))
    sys.exit(f"no train/_annotations.coco.json under {roots}; pass --dataset-dir")


def check_dataset(ds):
    for split in SPLITS:
        ann = os.path.join(ds, split, "_annotations.coco.json")
        if not os.path.isfile(ann):
            if split == "test":
                continue
            sys.exit(f"missing {ann}")
        with open(ann) as f:
            coco = json.load(f)
        kp = [c for c in coco["categories"] if c.get("keypoints")]
        if len(kp) != 1 or len(kp[0]["keypoints"]) != NUM_KEYPOINTS:
            sys.exit(f"{ann}: expected one category with {NUM_KEYPOINTS} keypoints, got {kp}")
        print(f"{split}: {len(coco['images'])} images, {len(coco['annotations'])} pitch objects", flush=True)


def stage_dataset(src, dst, smoke):
    """Copy the dataset somewhere writable (Kaggle inputs are read-only). --smoke keeps 8/4/4 images."""
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    if not smoke:
        shutil.copytree(src, dst)
        return dst
    keep = {"train": 8, "valid": 4, "test": 4}
    rng = random.Random(0)
    for split, n in keep.items():
        ann = os.path.join(src, split, "_annotations.coco.json")
        if not os.path.isfile(ann):
            continue
        with open(ann) as f:
            coco = json.load(f)
        with_kp = {a["image_id"] for a in coco["annotations"]}
        imgs = rng.sample([i for i in coco["images"] if i["id"] in with_kp], n)
        ids = {i["id"] for i in imgs}
        coco["images"] = imgs
        coco["annotations"] = [a for a in coco["annotations"] if a["image_id"] in ids]
        os.makedirs(os.path.join(dst, split))
        for i in imgs:
            shutil.copy2(os.path.join(src, split, i["file_name"]), os.path.join(dst, split, i["file_name"]))
        with open(os.path.join(dst, split, "_annotations.coco.json"), "w") as f:
            json.dump(coco, f)
    return dst


def find_resume(given):
    if os.path.isfile(given):
        return os.path.abspath(given)
    hits = glob.glob(os.path.join(given, "**", "last.ckpt"), recursive=True)
    if not hits:
        sys.exit(f"no last.ckpt under {given}")
    return os.path.abspath(max(hits, key=os.path.getmtime))


def best_checkpoint(out):
    for name in ("checkpoint_best_total.pth", "checkpoint_best_ema.pth", "checkpoint_best_regular.pth"):
        p = os.path.join(out, name)
        if os.path.isfile(p):
            return p
    return None


def export(out, ckpt):
    from rfdetr import RFDETRKeypointPreview

    ckpt = ckpt or best_checkpoint(out)
    if not ckpt:
        sys.exit(f"no checkpoint_best_*.pth in {out}")
    print(f"exporting {ckpt}", flush=True)
    model = RFDETRKeypointPreview(pretrain_weights=ckpt, device="cpu")
    exp_dir = os.path.join(out, "export")
    model.export(output_dir=exp_dir, opset_version=17)
    onnx = sorted(glob.glob(os.path.join(exp_dir, "*.onnx")), key=os.path.getmtime)
    if not onnx:
        sys.exit(f"export wrote no .onnx under {exp_dir}")
    final = os.path.join(exp_dir, "touchfc_pitch.onnx")
    if onnx[-1] != final:
        shutil.move(onnx[-1], final)
    check_onnx(final)
    return final


def check_onnx(path):
    """Print the IO shapes TouchFC's OrtPitch expects: input [1,3,R,R], logits [1,Q,C], keypoints [1,Q,C*32,8]."""
    import onnxruntime as ort

    s = ort.InferenceSession(path, providers=["CPUExecutionProvider"])
    for i in s.get_inputs():
        print("input ", i.name, i.shape)
    for o in s.get_outputs():
        print("output", o.name, o.shape)
    kp = [o for o in s.get_outputs() if len(o.shape) == 4]
    if not kp or kp[0].shape[2] % NUM_KEYPOINTS:
        sys.exit("no [1,Q,C*32,D] keypoints output: TouchFC will not read this model")
    print(f"ok: {path} ({os.path.getsize(path) / 1e6:.0f} MB)", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--dataset-dir", help="COCO keypoint dataset root (default: search /kaggle/input, then .)")
    p.add_argument("--out", default="/kaggle/working/pitch_run" if os.path.isdir("/kaggle/working") else "pitch_run")
    p.add_argument("--stage", default="/tmp/touchfc_pitch_ds" if os.name != "nt" else "pitch_ds",
                   help="writable copy of the dataset")
    # 60 x 1896 images is ~2x the image passes of the Roboflow v2 run (100 x 517).
    p.add_argument("--epochs", type=int, default=60)
    p.add_argument("--resolution", type=int, default=576, help="square input, divisible by 24 (576, 768)")
    # Not "auto": rfdetr 1.13.2 probes memory on the 17-keypoint pretrained
    # layout before switching to 32 and crashes ("shape [N, 32, 2] is invalid").
    p.add_argument("--batch", type=int, default=2, help="images per step (2 fits a 16 GB T4/P100)")
    p.add_argument("--grad-accum", type=int, default=None, help="default makes 16 images per update")
    p.add_argument("--lr", type=float, default=1e-4)
    p.add_argument("--resume", help="last.ckpt, or a directory to search for one")
    p.add_argument("--export-only", nargs="?", const="", help="export a checkpoint (default: best in --out)")
    p.add_argument("--no-flip", action="store_true", help="drop the horizontal flip augmentation")
    p.add_argument("--smoke", action="store_true", help="tiny subset, 1 epoch: checks the pipeline end to end")
    a = p.parse_args()

    if a.export_only is not None:
        export(a.out, a.export_only or None)
        return

    import torch
    from rfdetr import RFDETRKeypointPreview

    cuda = torch.cuda.is_available()
    print(f"torch {torch.__version__}, cuda {cuda}" + (f" ({torch.cuda.get_device_name(0)})" if cuda else ""))
    src = find_dataset(a.dataset_dir)
    print(f"dataset {src}")
    check_dataset(src)
    ds = stage_dataset(src, a.stage, a.smoke)

    batch = a.batch
    accum = a.grad_accum or max(1, 16 // batch)
    if a.smoke:
        accum = 1
    aug = dict(AUG)
    if a.no_flip:
        aug.pop("HorizontalFlip")
    os.makedirs(a.out, exist_ok=True)

    kw = dict(
        dataset_dir=ds,
        output_dir=a.out,
        epochs=1 if a.smoke else a.epochs,
        resolution=a.resolution,
        batch_size=batch,
        grad_accum_steps=accum,
        lr=a.lr,
        keypoint_flip_pairs=FLIP_PAIRS,
        aug_config=aug,
        augmentation_backend="albumentations",
        early_stopping=False,          # Roboflow's early stop saved a barely trained "best"
        checkpoint_interval=50,        # checkpoint_<epoch>.ckpt is ~0.5 GB; last.ckpt is kept every epoch
        device="cuda:0" if cuda else "cpu",
        num_workers=0 if a.smoke else 4,
        run_test=True,
        tensorboard=False,
        progress_bar="tqdm",
    )
    if a.resume:
        kw["resume"] = find_resume(a.resume)
        print(f"resuming from {kw['resume']}")
    print("train:", {k: v for k, v in kw.items() if k != "aug_config"}, flush=True)

    # Build with the dataset's layout (superclass with none, pitch with 32), not COCO's 17.
    model = RFDETRKeypointPreview(num_keypoints_per_class=[0, NUM_KEYPOINTS])
    model.train(**kw)
    export(a.out, None)


if __name__ == "__main__":
    main()
