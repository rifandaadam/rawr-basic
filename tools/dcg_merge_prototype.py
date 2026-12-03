#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = [
#   "numpy",
#   "scipy",
#   "rawpy",
#   "opencv-contrib-python-headless",
# ]
# ///
"""Prototype A: 50 MP base binned into a 12.5 MP merge with DCG support frames.

Input: one 50 MP DNG (base) and N 12.5 MP DCG DNGs of the same scene.
Pipeline: normalize black/white per CFA phase -> bin the base 2x2 same colour ->
align every DCG frame to the binned base (phase correlation on green) ->
normalize gains -> robust weighted merge at 12.5 MP -> guided upsample of the
merge with the full-resolution base as guide -> inject the base's high-frequency
detail -> write a 50 MP JPEG for visual comparison.

Usage: dcg_merge_prototype.py <base-50mp.dng> <dcg-12mp.dng>... [--out DIR]
"""
import argparse
import os
import sys

import cv2
import numpy as np
import rawpy
from scipy import ndimage


def load_bayer(path):
    with rawpy.imread(path) as raw:
        top = int(raw.sizes.top_margin)
        left = int(raw.sizes.left_margin)
        h = int(raw.sizes.iheight)
        w = int(raw.sizes.iwidth)
        bayer = raw.raw_image[top:top + h, left:left + w].astype(np.float32)
        black = np.asarray(raw.black_level_per_channel, np.float32)
        white = float(raw.white_level)
        pattern = np.asarray(raw.raw_pattern)
        desc = raw.color_desc.decode()
        # The pattern is anchored at the full image origin; cropping moves it when a margin is odd.
        pat = np.array([[int(pattern[(top + y) % 2, (left + x) % 2]) for x in (0, 1)] for y in (0, 1)])
        cfa = "".join(desc[int(v)] for v in pat.reshape(-1))
    return bayer, black, white, pat, cfa


def normalize(bayer, black, white, pat):
    out = np.empty_like(bayer, dtype=np.float32)
    for dy in (0, 1):
        for dx in (0, 1):
            channel = pat[dy, dx]
            scale = max(1.0, white - float(black[channel]))
            out[dy::2, dx::2] = (bayer[dy::2, dx::2] - float(black[channel])) / scale
    return np.clip(out, 0.0, 1.0)


def bin_bayer(img):
    """2x2 same-colour binning: the half-size image keeps the CFA phase."""
    out = np.empty((img.shape[0] // 2, img.shape[1] // 2), np.float32)
    for dy in (0, 1):
        for dx in (0, 1):
            sub = img[dy::2, dx::2]
            h = sub.shape[0] // 2 * 2
            w = sub.shape[1] // 2 * 2
            sub = sub[:h, :w]
            out[dy::2, dx::2] = 0.25 * (
                sub[0::2, 0::2] + sub[0::2, 1::2] + sub[1::2, 0::2] + sub[1::2, 1::2]
            )
    return out


def green_planes(img, pat):
    greens = [(dy, dx) for dy in (0, 1) for dx in (0, 1) if pat[dy, dx] in (1, 3)]
    if len(greens) < 2:
        greens = [(0, 1), (1, 0)]
    a = img[greens[0][0]::2, greens[0][1]::2]
    b = img[greens[1][0]::2, greens[1][1]::2]
    h = min(a.shape[0], b.shape[0])
    w = min(a.shape[1], b.shape[1])
    return 0.5 * (a[:h, :w] + b[:h, :w])


def estimate_shift(ref, img):
    a = ref - ref.mean()
    b = img - img.mean()
    cross = np.fft.rfft2(a) * np.conj(np.fft.rfft2(b))
    cross /= np.maximum(np.abs(cross), 1e-9)
    corr = np.fft.irfft2(cross, s=a.shape)
    peak = np.unravel_index(int(np.argmax(corr)), corr.shape)
    dy, dx = peak
    ratio = float(corr[peak] / max(np.median(np.abs(corr)), 1e-9))
    if dy > a.shape[0] // 2:
        dy -= a.shape[0]
    if dx > a.shape[1] // 2:
        dx -= a.shape[1]
    return dy, dx, ratio


def align(img, ref_green, img_green):
    dy, dx, ratio = estimate_shift(ref_green, img_green)
    if dy == 0 and dx == 0:
        return img, (0.0, 0.0, ratio)
    shifted = ndimage.shift(img, (dy, dx), order=1, mode="mirror")
    return shifted, (float(dy), float(dx), ratio)


def noise_sigma(img, pat):
    g = green_planes(img, pat)
    h, w = g.shape
    crop = g[h // 4:3 * h // 4, w // 4:3 * w // 4]
    lap = cv2.Laplacian(crop, cv2.CV_32F, ksize=3)
    return float(1.4826 * np.median(np.abs(lap - np.median(lap))))


def robust_merge(frames, weights):
    stack = np.stack(frames, axis=0)
    w = np.asarray(weights, np.float32)[:, None, None]
    out = np.sum(stack * w, axis=0) / np.sum(w)
    for _ in range(2):
        residual = stack - out[None]
        sigma = 1.4826 * np.median(np.abs(residual.reshape(residual.shape[0], -1)), axis=1)
        sigma = np.maximum(sigma, 1e-4)
        keep = (np.abs(residual) < (3.0 * sigma)[:, None, None]).astype(np.float32)
        w2 = w * keep
        denom = np.maximum(np.sum(w2, axis=0), 1e-6)
        out = np.sum(stack * w2, axis=0) / denom
    return out


def guided_upsample(src_low, guide):
    h, w = guide.shape
    src = cv2.resize(src_low, (w, h), interpolation=cv2.INTER_LINEAR)
    if hasattr(cv2, "ximgproc"):
        return cv2.ximgproc.guidedFilter(guide.astype(np.float32), src.astype(np.float32), 8, 1e-4)
    return src


def demosaic(bayer, cfa):
    code = {
        "RGGB": cv2.COLOR_BayerRG2BGR,
        "BGGR": cv2.COLOR_BayerBG2BGR,
        "GRBG": cv2.COLOR_BayerGR2BGR,
        "GBRG": cv2.COLOR_BayerGB2BGR,
    }[cfa]
    return cv2.cvtColor(np.clip(bayer * 65535.0, 0, 65535).astype(np.uint16), code).astype(np.float32) / 65535.0


def view(bgr):
    """Same simple display transform for every output so they can be compared."""
    b, g, r = bgr[..., 0], bgr[..., 1], bgr[..., 2]
    gains = np.array([g.mean() / max(b.mean(), 1e-6), 1.0, g.mean() / max(r.mean(), 1e-6)], np.float32)
    out = bgr * gains[None, None, :]
    out = np.clip(out, 0.0, 1.0) ** (1.0 / 2.2)
    return (out * 255.0 + 0.5).astype(np.uint8)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("frames", nargs="+")
    ap.add_argument("--out", default="tmp/dcg_merge/out")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    base_raw, base_black, base_white, base_pat, base_cfa = load_bayer(args.base)
    base_norm = normalize(base_raw, base_black, base_white, base_pat)
    base_binned = bin_bayer(base_norm)
    print("base", base_norm.shape, "binned", base_binned.shape, "pattern", base_pat.tolist(), base_cfa)

    ref_green = green_planes(base_binned, base_pat)
    frames = [base_binned]
    shifts = [(0.0, 0.0)]
    for path in args.frames:
        raw, black, white, pat, cfa = load_bayer(path)
        if cfa != base_cfa:
            raise SystemExit(f"CFA mismatch for {path}: {cfa} != {base_cfa}")
        img = normalize(raw, black, white, pat)
        if img.shape != base_binned.shape:
            h = min(img.shape[0], base_binned.shape[0])
            w = min(img.shape[1], base_binned.shape[1])
            img = img[:h, :w]
        g = green_planes(img, pat)
        aligned, shift = align(img, ref_green[:g.shape[0], :g.shape[1]], g)
        frames.append(aligned)
        shifts.append(shift)
        print(os.path.basename(path), "shift", shift[:2], "peak", round(shift[2], 1))

    # Normalise gains to the base by matching medians on the overlap, then weight by noise.
    weights = []
    normalized = []
    for frame in frames:
        med = float(np.median(frame[frame > 1e-4])) if np.any(frame > 1e-4) else 1.0
        ref = float(np.median(base_binned[base_binned > 1e-4])) if np.any(base_binned > 1e-4) else 1.0
        scale = ref / max(med, 1e-6)
        normalized.append(frame * scale)
        sigma = noise_sigma(frame, base_pat)
        weights.append(1.0 / max(sigma, 1e-4) ** 2)
        print("frame gain", round(scale, 3), "sigma", round(sigma, 5), "weight", round(weights[-1], 1))

    merged = robust_merge(normalized, weights)
    print("merged", merged.shape)

    # Full-resolution base for the guide and the detail layer.
    base_bgr = demosaic(base_norm, base_cfa)
    base_ycc = cv2.cvtColor(base_bgr, cv2.COLOR_BGR2YCrCb)
    base_y = base_ycc[..., 0]

    merged_bgr = demosaic(merged, base_cfa)
    merged_ycc = cv2.cvtColor(merged_bgr, cv2.COLOR_BGR2YCrCb)
    merged_y, merged_cr, merged_cb = merged_ycc[..., 0], merged_ycc[..., 1], merged_ycc[..., 2]

    merged_y_up = guided_upsample(merged_y, base_y)
    # Low-pass of the base luma: 2x box down, guided back up with the full-res luma as guide.
    h, w = base_y.shape
    base_small = cv2.resize(base_y, (w // 2, h // 2), interpolation=cv2.INTER_AREA)
    base_low = guided_upsample(base_small, base_y)
    detail = base_y - base_low
    out_y = np.clip(merged_y_up + detail, 0.0, 1.0)
    cr_up = cv2.resize(merged_cr, (base_y.shape[1], base_y.shape[0]), interpolation=cv2.INTER_LINEAR)
    cb_up = cv2.resize(merged_cb, (base_y.shape[1], base_y.shape[0]), interpolation=cv2.INTER_LINEAR)
    out = cv2.cvtColor(cv2.merge([out_y, cr_up, cb_up]), cv2.COLOR_YCrCb2BGR)

    cv2.imwrite(os.path.join(args.out, "base_50mp.jpg"), view(base_bgr), [cv2.IMWRITE_JPEG_QUALITY, 92])
    cv2.imwrite(os.path.join(args.out, "merged_12mp.jpg"), view(merged_bgr), [cv2.IMWRITE_JPEG_QUALITY, 92])
    cv2.imwrite(os.path.join(args.out, "result_50mp.jpg"), view(out), [cv2.IMWRITE_JPEG_QUALITY, 92])
    print("wrote", args.out)


if __name__ == "__main__":
    main()
