"""Build the app's derived logo assets from the source PNGs in app/assets/.

  python scripts/make_logo_assets.py

gimmick.ico
  256 px from GimmickV4X.png (white sticker outline). At 64 px and under, that
  outline is under a pixel wide and blurs into grey, so those sizes are drawn
  from GimmickV4.png (same art, no outline) and given an outline at least
  1 px wide, built at the final size.

GimmickV4BallInner.png / GimmickV4BallOuter.png
  GimmickV4Ball.png split for the spinner. The five inner pentagons are not
  centred on the rim (their centre is ~6 px low on the 1080 canvas), so one
  pivot makes either the pattern or the rim wobble. Inner: the white disc, the
  inner pentagons and their holes, as a disc centred on the pattern's centre
  (the app spins it about its own centre, clipped to a fixed circle inside the
  rim). Outer: the rim and the edge pieces, spun about the rim's centre and
  drawn on top. At rest the two make the original exactly.
"""
import os
import sys
from collections import deque

import numpy as np
from PIL import Image

ASSETS = os.path.join(os.path.dirname(__file__), '..', 'app', 'assets')
CLIP = 0.92  # inner layer's clip circle, as a fraction of the rim radius; keep in step with present.cpp


def path(name):
    return os.path.join(ASSETS, name)


def label(mask, conn8=True):
    lab = np.zeros(mask.shape, np.int32)
    k = 0
    nb = [(dy, dx) for dy in (-1, 0, 1) for dx in (-1, 0, 1) if (dy or dx) and (conn8 or dy == 0 or dx == 0)]
    h, w = mask.shape
    for y, x in zip(*np.nonzero(mask)):
        if lab[y, x]:
            continue
        k += 1
        lab[y, x] = k
        q = deque([(y, x)])
        while q:
            py, px = q.popleft()
            for dy, dx in nb:
                ny, nx = py + dy, px + dx
                if 0 <= ny < h and 0 <= nx < w and mask[ny, nx] and not lab[ny, nx]:
                    lab[ny, nx] = k
                    q.append((ny, nx))
    return lab, k


def dilate(m, r):
    out = m.copy()
    for dy in range(-r, r + 1):
        for dx in range(-r, r + 1):
            if dy * dy + dx * dx <= r * r:
                out |= np.roll(np.roll(m, dy, 0), dx, 1)
    return out


# --- icon -------------------------------------------------------------------

def square_crop(im, bbox, pad_frac=0.0):
    x0, y0, x1, y1 = bbox
    s = max(x1 - x0, y1 - y0)
    s += 2 * int(s * pad_frac)
    sq = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    sq.paste(im.crop(bbox), ((s - (x1 - x0)) // 2, (s - (y1 - y0)) // 2))
    return sq


def premul_resize(im, size):
    a = np.array(im).astype(np.float64)
    a[..., :3] *= a[..., 3:4] / 255.0
    ch = [Image.fromarray(a[..., i].astype(np.float32), 'F').resize(size, Image.LANCZOS) for i in range(4)]
    r = np.stack([np.array(c) for c in ch], -1)
    al = np.clip(r[..., 3], 0, 255)
    rgb = np.where(al[..., None] > 0, r[..., :3] * 255.0 / np.maximum(al[..., None], 1e-6), 0)
    return Image.fromarray(np.clip(np.dstack([rgb, al]) + 0.5, 0, 255).astype(np.uint8), 'RGBA')


def small_icon(plain, bbox, n):
    """n px icon: the plain logo with a crisp white outline >= 1 px, built at
    the final size (a supersampled outline blurs to grey at 16 px)."""
    ow = max(1, int(round(n / 40.0)))  # outline width in px
    inner = n - 2 * ow
    logo = premul_resize(square_crop(plain, bbox), (inner, inner))
    canvas = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    canvas.alpha_composite(logo, (ow, ow))
    a = np.array(canvas)[..., 3].astype(np.float64)
    halo = a.copy()  # grey dilation: keeps the edge's anti-aliasing
    for dy in range(-ow, ow + 1):
        for dx in range(-ow, ow + 1):
            if dy * dy + dx * dx <= ow * ow + ow:
                halo = np.maximum(halo, np.roll(np.roll(a, dy, 0), dx, 1))
    out = np.zeros((n, n, 4))
    out[..., :3] = 255.0
    out[..., 3] = halo
    out = Image.fromarray(out.astype(np.uint8), 'RGBA')
    out.alpha_composite(canvas)
    return out


def write_ico(dst, images):
    """ICO with a PNG per size (read by LoadImage since Vista)."""
    import io
    import struct
    blobs = []
    for im in images:
        b = io.BytesIO()
        im.save(b, 'PNG')
        blobs.append(b.getvalue())
    out = struct.pack('<HHH', 0, 1, len(images))
    off = 6 + 16 * len(images)
    for im, data in zip(images, blobs):
        w, h = im.size
        out += struct.pack('<BBBBHHII', w % 256, h % 256, 0, 0, 1, 32, len(data), off)
        off += len(data)
    with open(dst, 'wb') as f:
        f.write(out + b''.join(blobs))


def make_icon():
    x = Image.open(path('GimmickV4X.png')).convert('RGBA')
    plain = Image.open(path('GimmickV4.png')).convert('RGBA')
    big = square_crop(x, x.getchannel('A').getbbox()).resize((256, 256), Image.LANCZOS)
    sizes = [16, 20, 24, 32, 40, 48, 64]
    imgs = [small_icon(plain, plain.getchannel('A').getbbox(), n) for n in sizes]
    write_ico(path('gimmick.ico'), imgs + [big])
    ico = Image.open(path('gimmick.ico'))
    print('gimmick.ico sizes', sorted(ico.info['sizes']))


# --- ball split -------------------------------------------------------------

def make_ball_layers():
    im = np.array(Image.open(path('GimmickV4Ball.png')).convert('RGBA')).astype(np.float64)
    alpha = im[..., 3] / 255.0
    ys, xs = np.nonzero(alpha > 0.03)
    dcx, dcy = (xs.min() + xs.max()) / 2.0, (ys.min() + ys.max()) / 2.0
    rim_r = (xs.max() - xs.min()) / 2.0
    H, W = alpha.shape
    yy, xx = np.mgrid[:H, :W]
    rd = np.hypot(xx - dcx, yy - dcy)

    ink = np.where(alpha > 0.03, 1.0 - im[..., :3].mean(-1) / 255.0, 0.0) * (rd < rim_r - 1.5)
    hole = (1.0 - alpha) * (rd < rim_r - 1.5)
    lab, k = label(ink > 0.05)
    hlab, hk = label(hole > 0.5, conn8=False)
    pents, others = [], []
    for i in range(1, k + 1):
        m = lab == i
        if m.sum() < 100:
            continue
        py, px = np.nonzero(m)
        r = np.hypot(px.mean() - dcx, py.mean() - dcy)
        (pents if 0.3 * rim_r < r < 0.65 * rim_r and m.sum() > 1000 else others).append((m, px.mean(), py.mean()))
    if len(pents) != 5:
        sys.exit(f'expected 5 inner pentagons, found {len(pents)}')

    inner_reg = np.zeros_like(alpha, bool)
    for m, mx, my in pents:
        inner_reg |= m
        for j in range(1, hk + 1):
            hy, hx = np.nonzero(hlab == j)
            if np.hypot(hx.mean() - mx, hy.mean() - my) < 40:
                inner_reg |= hlab == j
    ink_other = np.zeros_like(alpha, bool)
    for m, *_ in others:
        ink_other |= m
    inner_reg = dilate(inner_reg, 2) & ~dilate(ink_other, 1)

    # Pattern centre: the point equally far from the five pentagons' inner edges
    # (the centre of the white pentagon they frame).
    dark = ink > 0.6
    dys, dxs = np.nonzero(dark & inner_reg)
    cents = [(mx, my) for _, mx, my in pents]
    best = None
    for cy in np.arange(dcy - 15, dcy + 15.01, 0.5):
        for cx in np.arange(dcx - 8, dcx + 8.01, 0.5):
            d = np.hypot(dxs - cx, dys - cy)
            ang = np.arctan2(dys - cy, dxs - cx)
            mins = []
            for hx, hy in cents:
                a0 = np.arctan2(hy - cy, hx - cx)
                da = np.abs((ang - a0 + np.pi) % (2 * np.pi) - np.pi)
                mins.append(d[da < 0.45].min())
            s = np.std(mins)
            if best is None or s < best[0]:
                best = (s, cx, cy)
    _, pcx, pcy = best
    print(f'rim centre ({dcx:.1f},{dcy:.1f}) r {rim_r:.1f}; pattern centre ({pcx:.1f},{pcy:.1f})')

    # Inner: white disc about the pattern centre, big enough to fill the clip
    # circle at any turn, with the inner pentagons and holes as drawn.
    off = np.hypot(pcx - dcx, pcy - dcy)
    rp = np.hypot(xx - pcx, yy - pcy)
    disc_r = CLIP * rim_r + off + 4
    inner = np.zeros_like(im)
    inner[rp <= disc_r] = (255, 255, 255, 255)
    inner[inner_reg] = im[inner_reg]
    Image.fromarray(inner.astype(np.uint8), 'RGBA').save(path('GimmickV4BallInner.png'))

    # Outer: everything else as ink over clear, and the rim band as drawn
    # (opaque from just inside the clip circle out).
    outer = np.zeros_like(im)
    band = rd >= CLIP * rim_r - 2
    outer[band] = im[band]
    pieces = dilate(ink_other, 1) & ~band
    outer[pieces, :3] = 0
    outer[pieces, 3] = 255.0 * ink[pieces]
    Image.fromarray(outer.astype(np.uint8), 'RGBA').save(path('GimmickV4BallOuter.png'))

    # Check: at rest, inner then outer over the hand's place must give the original.
    a_in = inner[..., 3:4] / 255.0
    a_out = outer[..., 3:4] / 255.0
    clip = (rd <= CLIP * rim_r)[..., None]
    a_in = a_in * clip
    rgb = outer[..., :3] * a_out + inner[..., :3] * a_in * (1 - a_out)
    a = a_out + a_in * (1 - a_out)
    orig_a = alpha[..., None]
    err_a = np.abs(a - orig_a).max()
    vis = (orig_a[..., 0] > 0.9) & (a[..., 0] > 0.9)
    err_c = np.abs(rgb[vis] / a[vis] - im[..., :3][vis]).max()
    print(f'rebuild check: max alpha error {err_a:.3f}, max colour error {err_c:.1f}/255')


if __name__ == '__main__':
    make_icon()
    make_ball_layers()
