"""Time the exported Core ML RIFE models on each compute unit.

    tools/.venv/bin/python tools/bench_coreml.py build/coreml/*.mlpackage
"""
import re
import sys
import time

import coremltools as ct
import numpy as np

UNITS = {
    "ALL (auto)": ct.ComputeUnit.ALL,
    "CPU+GPU": ct.ComputeUnit.CPU_AND_GPU,
    "CPU+NeuralEngine": ct.ComputeUnit.CPU_AND_NE,
}

print(f"{'model':<26} {'compute units':<18} {'avg ms':>7} {'min ms':>7} {'p95 ms':>7}   24->60  30->60")
for path in sys.argv[1:]:
    w, h = map(int, re.search(r"(\d+)x(\d+)", path).groups())
    feeds = {
        "img0": np.random.rand(1, 3, h, w).astype(np.float32),
        "img1": np.random.rand(1, 3, h, w).astype(np.float32),
        "timestep": np.full((1, 1, 1, 1), 0.5, np.float32),
    }
    for name, unit in UNITS.items():
        model = ct.models.MLModel(path, compute_units=unit)
        for _ in range(3):
            model.predict(feeds)
        ms = []
        for i in range(20):
            feeds["timestep"][...] = 0.2 + 0.6 * i / 20
            t0 = time.perf_counter()
            model.predict(feeds)
            ms.append((time.perf_counter() - t0) * 1000)
        ms.sort()
        p95 = ms[int(len(ms) * 0.95)]
        ok = lambda budget: "OK" if p95 <= budget else "slow"
        print(f"{path.split('/')[-1]:<26} {name:<18} {np.mean(ms):7.1f} {ms[0]:7.1f} {p95:7.1f}   {ok(1000/48):<7} {ok(1000/30)}",
              flush=True)
