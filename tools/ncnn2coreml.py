"""Rebuild the RIFE v4.x ncnn graph (flownet.param/.bin) in PyTorch, check it, and export to Core ML.

    tools/.venv/bin/python tools/ncnn2coreml.py models/rife-v4.6 --size 1280x720 --out build/coreml
    tools/.venv/bin/python tools/ncnn2coreml.py models/rife-v4.6 --check f0.png f1.png ncnn_mid.png

Inputs of the exported model: img0, img1 (1x3xHxW, RGB in 0..1), timestep (1x1x1x1).
Output: out (1x3xHxW, RGB in 0..1). H and W must be multiples of 32.
"""
import argparse
import os
import struct
import sys

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

FP16_TAG = 0x01306B47


def parse_params(tokens):
    params = {}
    for tok in tokens:
        k, v = tok.split("=", 1)
        k = int(k)
        if k <= -23300:  # array: -23300-id = count,v1,v2...
            vals = v.split(",")[1:]
            params[-23300 - k] = [float(x) if ("." in x or "e" in x) else int(x) for x in vals]
        else:
            params[k] = float(v) if ("." in v or "e" in v) else int(v)
    return params


class BinReader:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        self.pos = 0

    def weights(self, count):
        """Weight blob with a 4-byte storage tag (ncnn ModelBinFromDataReader, type 0)."""
        (tag,) = struct.unpack_from("<I", self.data, self.pos)
        self.pos += 4
        if tag == FP16_TAG:
            arr = np.frombuffer(self.data, np.float16, count, self.pos).astype(np.float32)
            self.pos += count * 2
            self.pos = (self.pos + 3) & ~3  # 4-byte alignment
        elif tag == 0:
            arr = np.frombuffer(self.data, np.float32, count, self.pos).copy()
            self.pos += count * 4
        else:
            raise ValueError(f"unsupported weight tag {tag:#x}")
        return arr

    def raw(self, count):
        arr = np.frombuffer(self.data, np.float32, count, self.pos).copy()
        self.pos += count * 4
        return arr


def make_grid(h, w):
    """Identity sampling grid in grid_sample's [-1, 1] space (align_corners=True), shape 1xHxWx2."""
    ys, xs = np.meshgrid(np.linspace(-1, 1, h, dtype=np.float32), np.linspace(-1, 1, w, dtype=np.float32), indexing="ij")
    return torch.from_numpy(np.stack([xs, ys], axis=-1)[None])


def warp(img, flow, grid, h, w):
    """rife.Warp: backward warp by a pixel-space flow, bilinear, clamp-to-edge.

    h, w, grid are fixed per export (all warps in RIFE v4 run at full input resolution),
    so no shape-dependent ops end up in the traced graph.
    """
    scale = torch.tensor([2.0 / (w - 1), 2.0 / (h - 1)]).view(1, 1, 1, 2)
    g = grid + flow.permute(0, 2, 3, 1) * scale
    return F.grid_sample(img, g, mode="bilinear", padding_mode="border", align_corners=True)


class NcnnGraph(nn.Module):
    def __init__(self, model_dir):
        super().__init__()
        lines = open(os.path.join(model_dir, "flownet.param")).read().split("\n")
        assert lines[0].strip() == "7767517"
        reader = BinReader(os.path.join(model_dir, "flownet.bin"))
        self.layers = []
        self.mods = nn.ModuleDict()
        for line in lines[2:]:
            if not line.strip():
                continue
            parts = line.split()
            typ, name, nin, nout = parts[0], parts[1], int(parts[2]), int(parts[3])
            ins = parts[4 : 4 + nin]
            outs = parts[4 + nin : 4 + nin + nout]
            p = parse_params(parts[4 + nin + nout :])
            self.layers.append((typ, name, ins, outs, p))
            if typ in ("Convolution", "Deconvolution"):
                outc, k = p[0], p.get(1, 1)
                stride, pad, bias, wsize = p.get(3, 1), p.get(4, 0), p.get(5, 0), p[6]
                inc = wsize // (outc * k * k)
                if typ == "Convolution":
                    m = nn.Conv2d(inc, outc, k, stride, pad, bias=bool(bias))
                    m.weight.data = torch.from_numpy(reader.weights(wsize).reshape(outc, inc, k, k))
                else:
                    m = nn.ConvTranspose2d(inc, outc, k, stride, pad, bias=bool(bias))
                    # ncnn stores deconv weights as [outc][inc][kh][kw]; torch wants [inc][outc][kh][kw]
                    wt = reader.weights(wsize).reshape(outc, inc, k, k)
                    m.weight.data = torch.from_numpy(np.ascontiguousarray(wt.transpose(1, 0, 2, 3)))
                if bias:
                    m.bias.data = torch.from_numpy(reader.raw(outc))
                self.mods[name] = m
        assert reader.pos == len(reader.data), f"unused weight bytes: {len(reader.data) - reader.pos}"

    flow_only = False

    def set_size(self, h, w):
        self.hw = (h, w)
        self.grid = make_grid(h, w)

    def forward(self, in0, in1, in2):
        blobs = {"in0": in0, "in1": in1, "in2": in2}
        for typ, name, ins, outs, p in self.layers:
            x = [blobs[i] for i in ins]
            if typ == "Input":
                continue
            elif typ == "Split":
                for o in outs:
                    blobs[o] = x[0]
                continue
            elif typ in ("Convolution", "Deconvolution"):
                y = self.mods[name](x[0])
                if p.get(9, 0) == 2:
                    y = F.leaky_relu(y, p[10][0] if 10 in p else 0.0)
                elif p.get(9, 0) == 1:
                    y = F.relu(y)
            elif typ == "ReLU":
                y = F.leaky_relu(x[0], p.get(0, 0.0))
            elif typ == "Sigmoid":
                y = torch.sigmoid(x[0])
            elif typ == "Concat":
                assert p.get(0, 0) == 0
                y = torch.cat(x, dim=1)
            elif typ == "Interp":
                assert p.get(0) == 2  # bilinear
                y = F.interpolate(x[0], scale_factor=(p[1], p[2]), mode="bilinear", align_corners=False)
            elif typ == "PixelShuffle":
                y = F.pixel_shuffle(x[0], p[0])
            elif typ == "Crop":
                assert p[11] == [0]
                y = x[0][:, p[9][0] : p[10][0]]
            elif typ == "Eltwise":
                assert p[0] == 1
                c = p[1]
                y = x[0] * c[0] + x[1] * c[1]
            elif typ == "BinaryOp":
                op = p.get(0, 0)
                a = x[0]
                b = x[1] if len(x) == 2 else p.get(2, 0.0)
                if op == 0:
                    y = a + b
                elif op == 1:
                    y = a - b
                elif op == 2:
                    y = a * b
                elif op == 3:
                    y = a / b
                elif op == 7:  # RSUB
                    y = b - a
                else:
                    raise NotImplementedError(f"BinaryOp {op}")
            elif typ == "rife.Warp":
                y = warp(x[0], x[1], self.grid, *self.hw)
            else:
                raise NotImplementedError(typ)
            blobs[outs[0]] = y
            if self.flow_only and outs[0] == "332":
                # 327: flow (ch 0-1 -> img0, ch 2-3 -> img1, pixels), 332: blend mask for img0
                return blobs["327"], blobs["332"]
        return blobs["out0"]


class RIFEModel(nn.Module):
    """Core ML-friendly wrapper: scalar timestep input, broadcast to a plane."""

    def __init__(self, model_dir, h, w, flow_only=False):
        super().__init__()
        self.net = NcnnGraph(model_dir)
        self.net.set_size(h, w)
        self.net.flow_only = flow_only
        self.ones = torch.ones(1, 1, h, w)

    def forward(self, img0, img1, timestep):
        return self.net(img0, img1, self.ones * timestep)


def load_rgb(path):
    from PIL import Image

    return torch.from_numpy(np.asarray(Image.open(path).convert("RGB"), np.float32) / 255.0).permute(2, 0, 1)[None]


def pad32(x):
    h, w = x.shape[2:]
    return F.pad(x, (0, (32 - w % 32) % 32, 0, (32 - h % 32) % 32), mode="replicate"), h, w


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("model_dir")
    ap.add_argument("--check", nargs=3, metavar=("F0", "F1", "NCNN_MID"))
    ap.add_argument("--size", default="1280x720", help="WxH (padded up to multiples of 32)")
    ap.add_argument("--out", default="build/coreml")
    ap.add_argument("--flow-only", action="store_true",
                    help="output flow (1x4) + mask (1x1) instead of the image; warp/blend done by the app")
    args = ap.parse_args()

    if args.check:
        a, h, w = pad32(load_rgb(args.check[0]))
        b, _, _ = pad32(load_rgb(args.check[1]))
        ref = load_rgb(args.check[2])
        model = RIFEModel(args.model_dir, a.shape[2], a.shape[3]).eval()
        with torch.no_grad():
            out = model(a, b, torch.full((1, 1, 1, 1), 0.5))[:, :, :h, :w].clamp(0, 1)
        err = (out - ref).abs() * 255
        print(f"vs ncnn: mean abs err {err.mean():.2f}/255, max {err.max():.0f}/255")
        return

    import coremltools as ct

    w, h = (int(v) for v in args.size.split("x"))
    W, H = (w + 31) // 32 * 32, (h + 31) // 32 * 32
    model = RIFEModel(args.model_dir, H, W, flow_only=args.flow_only).eval()
    ex = (torch.rand(1, 3, H, W), torch.rand(1, 3, H, W), torch.full((1, 1, 1, 1), 0.5))
    with torch.no_grad():
        traced = torch.jit.trace(model, ex)
    outputs = [ct.TensorType("flow"), ct.TensorType("mask")] if args.flow_only else [ct.TensorType("out")]
    mlmodel = ct.convert(
        traced,
        inputs=[
            ct.TensorType("img0", shape=(1, 3, H, W)),
            ct.TensorType("img1", shape=(1, 3, H, W)),
            ct.TensorType("timestep", shape=(1, 1, 1, 1)),
        ],
        outputs=outputs,
        convert_to="mlprogram",
        compute_precision=ct.precision.FLOAT16,
        minimum_deployment_target=ct.target.macOS12,
    )
    os.makedirs(args.out, exist_ok=True)
    path = os.path.join(args.out, f"rife46{'_flow' if args.flow_only else ''}_{W}x{H}.mlpackage")
    mlmodel.save(path)
    print("saved", path)


if __name__ == "__main__":
    sys.exit(main())
