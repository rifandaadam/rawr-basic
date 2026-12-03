#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "scipy", "rawpy", "opencv-contrib-python-headless"]
# ///
"""Stage-3 prototype on real device output: alpha-gated detail injection.

Input: the 50 MP hybrid base DNG and the 12.5 MP merged (_MF18) DNG written by the
same capture. The merged luma is guided-upsampled with the base, and the base's
high frequencies are added back with an alpha map that drops where the base moves
relative to the merge (motion) or carries mostly noise.

Usage: hybrid_detail_prototype.py <base.dng> <merged.dng> [--out DIR]
"""
import argparse
import os
import sys

import cv2
import numpy as np
from scipy import ndimage

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dcg_merge_prototype import (  # noqa: E402
    bin_bayer, demosaic, estimate_shift, green_planes, guided_upsample, load_bayer, noise_sigma, normalize, view,
)


def box_mean(img, k):
    return cv2.boxFilter(img, -1, (k, k), normalize=True, borderType=cv2.BORDER_REFLECT)


def box_var(img, k):
    m = box_mean(img, k)
    return np.maximum(box_mean(img * img, k) - m * m, 0.0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("merged")
    ap.add_argument("--out", default="tmp/stage3/out")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    base_raw, bb, bw, base_pat, base_cfa = load_bayer(args.base)
    base_norm = normalize(base_raw, bb, bw, base_pat)
    base_bin = bin_bayer(base_norm)
    base_bgr = demosaic(base_norm, base_cfa)
    base_y = cv2.cvtColor(base_bgr, cv2.COLOR_BGR2YCrCb)[..., 0]

    m_raw, mb, mw, m_pat, m_cfa = load_bayer(args.merged)
    merged = normalize(m_raw, mb, mw, m_pat)
    if merged.shape[1] != base_bin.shape[1] or merged.shape[0] != base_bin.shape[0]:
        h = min(merged.shape[0], base_bin.shape[0])
        w = min(merged.shape[1], base_bin.shape[1])
        merged = merged[:h, :w]
        base_bin = base_bin[:h, :w]
    base_bin_g = green_planes(base_bin, base_pat)
    merged_g = green_planes(merged, base_pat)
    dy, dx, ratio = estimate_shift(base_bin_g, merged_g)
    # The device merge is aligned to the reference frame, which is this base, so a large peak is a texture repeat,
    # not a real offset.
    if abs(dy) > 16 or abs(dx) > 16:
        print(f"ignoring shift {dy},{dx} peak={ratio:.1f}: device merge is already aligned")
        dy = dx = 0
    if dy or dx:
        merged = ndimage.shift(merged, (dy, dx), order=1, mode="mirror")
    print(f"align dy={dy} dx={dx} peak={ratio:.1f}")

    merged_bgr = demosaic(merged, base_cfa)
    m_ycc = cv2.cvtColor(merged_bgr, cv2.COLOR_BGR2YCrCb)
    m_y, m_cr, m_cb = m_ycc[..., 0], m_ycc[..., 1], m_ycc[..., 2]

    guide = base_y
    merged_up = cv2.resize(m_y, (guide.shape[1], guide.shape[0]), interpolation=cv2.INTER_LINEAR)
    h, w = guide.shape
    # High-pass of the guide: a Gaussian low-pass, not a guided filter (which is near-identity at small eps).
    base_low = cv2.GaussianBlur(guide, (0, 0), 2.0)
    detail = guide - base_low

    # Motion: how far the merge (12.5 MP) luma sits from the base itself.
    base_bin_y = green_planes(base_bin, base_pat)
    m_y_small = cv2.resize(m_y, (base_bin_y.shape[1], base_bin_y.shape[0]), interpolation=cv2.INTER_AREA)
    diff = np.abs(cv2.GaussianBlur(m_y_small - base_bin_y, (0, 0), 2.0))
    diff_up = cv2.resize(diff, (w, h), interpolation=cv2.INTER_LINEAR)
    tau = float(np.percentile(diff_up, 75)) + 1e-4
    w_motion = np.exp(-(diff_up / tau) ** 2)

    # Detail confidence relative to the typical high-pass energy: the Laplacian noise estimator counts texture as
    # noise on a sharp 50 MP base, so a fixed noise floor would reject everything.
    hp_var = box_var(detail, 5)
    floor = 0.1 * float(np.median(hp_var)) + 1e-12
    w_detail = hp_var / (hp_var + floor)
    alpha = (w_motion * w_detail).astype(np.float32)
    print(f"diff p50={np.percentile(diff_up, 50):.4f} tau={tau:.4f} w_motion mean={w_motion.mean():.3f}")
    print(f"hp_var p50={np.percentile(hp_var, 50):.2e} floor={floor:.2e} w_detail mean={w_detail.mean():.3f}")
    print(f"alpha mean={alpha.mean():.3f} p10={np.percentile(alpha, 10):.3f} p90={np.percentile(alpha, 90):.3f}")

    out_y = np.clip(merged_up + alpha * detail, 0.0, 1.0)
    cr = cv2.resize(m_cr, (w, h), interpolation=cv2.INTER_LINEAR)
    cb = cv2.resize(m_cb, (w, h), interpolation=cv2.INTER_LINEAR)
    out = cv2.cvtColor(cv2.merge([out_y, cr, cb]), cv2.COLOR_YCrCb2BGR)

    flat = (slice(h // 3, h // 3 + 128), slice(w // 3, w // 3 + 128))
    lap = lambda y: float(cv2.Laplacian(y[flat], cv2.CV_32F, ksize=3).var())
    psnr = lambda a, b: float(10 * np.log10(1.0 / max(np.mean((a - b) ** 2), 1e-9)))
    print(f"sharp base={lap(guide):.2e} merged_up={lap(merged_up):.2e} result={lap(out_y):.2e}")
    print(f"psnr result~base={psnr(out_y, guide):.2f} merged_up~base={psnr(merged_up, guide):.2f}")

    cv2.imwrite(os.path.join(args.out, "base_50mp.jpg"), view(base_bgr), [cv2.IMWRITE_JPEG_QUALITY, 92])
    cv2.imwrite(os.path.join(args.out, "merged_12mp.jpg"), view(merged_bgr), [cv2.IMWRITE_JPEG_QUALITY, 92])
    cv2.imwrite(os.path.join(args.out, "result_50mp.jpg"), view(out), [cv2.IMWRITE_JPEG_QUALITY, 92])
    cv2.imwrite(os.path.join(args.out, "alpha.jpg"), (np.clip(alpha, 0, 1) * 255).astype(np.uint8))
    print("wrote", args.out)


if __name__ == "__main__":
    main()
