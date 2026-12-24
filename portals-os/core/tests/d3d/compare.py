#!/usr/bin/env python3
"""compare.py LABEL OURS_DIR REF_DIR OUT_DIR [NAME...] - compare the Direct3D scene images (our d3d9.dll /
d3d11.dll) with the OpenGL references of the same scenes (Portals GL or Mesa). Per scene: the share of pixels
whose largest channel difference exceeds the scene's tolerance must stay under the scene's limit, and neither
image may be blank. Writes OUT_DIR/NAME.png (Direct3D | reference | difference x8). Exit 1 on failure."""
import sys, os
import numpy as np
from PIL import Image

# name: (channel tolerance, max % of pixels beyond it)
LIMITS = {
    "ff_cube": (10, 1.0), "ff_states": (8, 1.0), "ff_multitex": (10, 1.0), "shader_sm3": (10, 1.0), "shader_sm2": (10, 1.0), "rt": (12, 1.5), "ff_dxt": (8, 1.0),
    "d11_triangle": (6, 0.5), "d11_cube": (10, 1.0), "d11_instanced": (10, 1.0), "d11_blend": (8, 1.0), "d11_rt": (12, 1.5), "d11_bc": (8, 1.0),
}
label, ours, ref, out = sys.argv[1:5]
only = sys.argv[5:]
fail = 0
names = sorted(f[:-4] for f in os.listdir(ours) if f.endswith(".ppm"))
if only: names = [n for n in names if n in only]
if not names:
    print("FAIL d3d scenes vs %s: no images in %s" % (label, ours)); sys.exit(1)
for n in names:
    tol, lim = LIMITS.get(n, (8, 1.0))
    pb = os.path.join(ref, n + ".ppm")
    if not os.path.exists(pb):
        print("FAIL d3d scene %s vs %s: no reference image" % (n, label)); fail = 1; continue
    a = np.asarray(Image.open(os.path.join(ours, n + ".ppm")).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(pb).convert("RGB")).astype(np.int16)
    d = np.abs(a - b).max(axis=2)
    bad = 100.0 * float((d > tol).sum()) / d.size
    flat = lambda im: len(np.unique(im.reshape(-1, 3), axis=0)) < 8
    blank = flat(a) or flat(b)
    ok = bad <= lim and not blank
    print("%s d3d scene %-13s vs %-10s %6.3f%% of pixels differ by more than %d (limit %.2f%%), mean %.2f, max %d%s"
          % ("PASS" if ok else "FAIL", n, label + ":", bad, tol, lim, float(d.mean()), int(d.max()), " [an image is blank]" if blank else ""))
    if not ok: fail = 1
    os.makedirs(out, exist_ok=True)
    diff = np.clip(np.abs(a - b) * 8, 0, 255).astype(np.uint8)
    Image.fromarray(np.concatenate([a.astype(np.uint8), b.astype(np.uint8), diff], axis=1)).save(os.path.join(out, n + ".png"))
sys.exit(fail)
