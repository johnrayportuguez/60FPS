# Interpolation benchmarks (Apple M1, macOS 15.7, 2026-12-05)

Budget at a 60 Hz display: one motion estimate per *source* frame (see "flow reuse" below),
so 41.7 ms for 24 fps sources and 33.3 ms for 30 fps sources.

## 1. Full RIFE v4.6 per output frame — too slow

| Backend | 480p | 720p | 1080p |
|---|---|---|---|
| ncnn + Vulkan (MoltenVK 1.2.9), fp16 | 55 ms | 95 ms | 190 ms |
| Core ML, GPU | 36 ms | 76 ms | 163 ms |
| Core ML, Neural Engine | 81 ms | 182 ms | 494 ms (grid_sample falls back to CPU) |

## 2. Hybrid: RIFE flow + mask at reduced resolution, full-res warp/blend in a shader

Core ML on the GPU, flow-only model (`tools/ncnn2coreml.py --flow-only`), p95:

| Source | Flow at | Flow res | p95 | 24→60 | 30→60 |
|---|---|---|---|---|---|
| 720p | 1/2 | 640×384 | 23.7 ms | OK | OK |
| 720p | 1/4 | 320×192 | 7.3 ms | OK | OK |
| 1080p | 1/2 | 960×544 | 47.6 ms | too slow | too slow |
| 1080p | 1/4 | 480×288 | 14.4 ms | OK | OK |

The Neural Engine is 1.5–1.7× slower than the GPU here.

## 3. Quality (PSNR against real in-between frames from 48/96 fps renders)

| Method | Test pattern | Fast fractal pan |
|---|---|---|
| Crossfade (no motion) | 24.2 dB | 17.5 dB |
| RIFE full-res | 27.5 dB | 26.7 dB |
| Hybrid, flow at 1/2 | 28.1 dB | 25.6 dB |
| Hybrid, flow at 1/4 | 27.3 dB | 24.3 dB |
| Hybrid 1/2, t=0.5 flow reused for t=.25/.5/.75 | 28.2 dB (vs 28.6 per-t) | 25.5 dB (vs 24.9 per-t) |

## Decision

- macOS 12+: Core ML (GPU) flow-only model at about 640×384 maximum flow resolution (≈1/2 for 720p, ≈1/3 for 1080p),
  computed **once per source frame pair** at t=0.5. Every display frame is a Metal warp+blend with the flow
  scaled by t (`F0 *= 2t`, `F1 *= 2(1-t)`, mask reweighted toward the nearer frame).
- macOS 10.15–11 (Intel; mlprogram needs 12+): the same hybrid on ncnn/Vulkan, extracting blobs `327` (flow)
  and `332` (mask) from the ncnn graph, with the flow resolution picked by the first-run self-benchmark.
- Windows: ncnn/Vulkan hybrid. Discrete GPUs are expected to manage 1/2 or full flow resolution. Not measured yet.
- Not measured yet: contention with capture + present running at the same time, and Core ML via IOSurface
  instead of Python numpy I/O (should be faster).
