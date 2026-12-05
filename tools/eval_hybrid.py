"""Quality check for the hybrid path: RIFE flow at reduced resolution + full-res warp/blend.

Takes a high-frame-rate clip, feeds frames i and i+2 to the interpolator and scores the result
against the real frame i+1 (PSNR, higher is better).

    tools/.venv/bin/python tools/eval_hybrid.py clip_frames_dir
"""
import glob
import os
import sys

import numpy as np
import torch
import torch.nn.functional as F

sys.path.insert(0, os.path.dirname(__file__))
from ncnn2coreml import RIFEModel, load_rgb, make_grid, pad32, warp  # noqa: E402

MODEL = os.path.join(os.path.dirname(__file__), "..", "models", "rife-v4.6")
_cache = {}


def flow_model(h, w):
    if (h, w) not in _cache:
        _cache[(h, w)] = RIFEModel(MODEL, h, w, flow_only=True).eval()
    return _cache[(h, w)]


def hybrid(a, b, t, scale):
    """a, b: 1x3xHxW padded to 32. Runs flow at `scale`, warps at full res."""
    H, W = a.shape[2:]
    h, w = max(32, round(H * scale / 32) * 32), max(32, round(W * scale / 32) * 32)
    sa = F.interpolate(a, size=(h, w), mode="bilinear", align_corners=False)
    sb = F.interpolate(b, size=(h, w), mode="bilinear", align_corners=False)
    flow, mask = flow_model(h, w)(sa, sb, torch.full((1, 1, 1, 1), t))
    flow = F.interpolate(flow, size=(H, W), mode="bilinear", align_corners=False)
    flow = flow * torch.tensor([W / w, H / h, W / w, H / h]).view(1, 4, 1, 1)
    mask = F.interpolate(mask, size=(H, W), mode="bilinear", align_corners=False)
    grid = make_grid(H, W)
    return warp(a, flow[:, 0:2], grid, H, W) * mask + warp(b, flow[:, 2:4], grid, H, W) * (1 - mask)


def psnr(x, y):
    mse = ((x.clamp(0, 1) - y) ** 2).mean().item()
    return 10 * np.log10(1.0 / max(mse, 1e-10))


def main():
    frames = sorted(glob.glob(os.path.join(sys.argv[1], "*.png")))
    methods = {
        "crossfade (no motion)": lambda a, b: (a + b) / 2,
        "RIFE full-res": lambda a, b: hybrid(a, b, 0.5, 1.0),
        "hybrid, flow at 1/2": lambda a, b: hybrid(a, b, 0.5, 0.5),
        "hybrid, flow at 1/4": lambda a, b: hybrid(a, b, 0.5, 0.25),
    }
    scores = {k: [] for k in methods}
    with torch.no_grad():
        for i in range(0, len(frames) - 2, 2):
            a, h, w = pad32(load_rgb(frames[i]))
            b, _, _ = pad32(load_rgb(frames[i + 2]))
            gt = load_rgb(frames[i + 1])
            for name, fn in methods.items():
                scores[name].append(psnr(fn(a, b)[:, :, :h, :w], gt))
    for name, s in scores.items():
        print(f"{name:<24} PSNR {np.mean(s):5.2f} dB  (worst {np.min(s):5.2f})")


if __name__ == "__main__":
    main()
