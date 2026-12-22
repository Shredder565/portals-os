#!/usr/bin/env python3
"""compare.py OURS_DIR REF_DIR [OUT_DIR] - compare the conformance images of
Portals GL with Mesa's. Per scene: the share of pixels whose largest channel
difference exceeds the scene's tolerance must stay under the scene's limit.
Writes OUT_DIR/NAME.png (ours | reference | difference x8). Exit 1 on failure."""
import sys, os
import numpy as np
from PIL import Image

# name: (channel tolerance, max % of pixels beyond it)
LIMITS = {
    "fill_mesh": (2, 0.0), "fill_edges": (2, 0.05), "depth": (6, 0.3), "stencil": (2, 0.05), "blend": (3, 0.1),
    "tex_filter": (6, 0.5), "tex_mipmap": (24, 3.0), "lighting": (8, 1.0), "fog": (6, 0.5), "texenv": (6, 0.5),
    "multitex": (6, 0.5), "arrays": (6, 0.5), "misc": (6, 0.6), "lines_points": (8, 3.0), "glsl120": (10, 1.0),
    "glsl_builtin": (10, 1.0), "glsl330": (10, 1.0), "fbo": (6, 0.6), "texgen_clip": (16, 2.0), "clip": (6, 0.5),
}
ours, ref = sys.argv[1], sys.argv[2]
out = sys.argv[3] if len(sys.argv) > 3 else None
fail = 0
names = sorted(f[:-4] for f in os.listdir(ref) if f.endswith(".ppm"))
for n in names:
    tol, lim = LIMITS.get(n, (8, 1.0))
    pa = os.path.join(ours, n + ".ppm")
    if not os.path.exists(pa):
        print("FAIL opengl conformance %s: no image from Portals GL" % n); fail = 1; continue
    a = np.asarray(Image.open(pa).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(os.path.join(ref, n + ".ppm")).convert("RGB")).astype(np.int16)
    d = np.abs(a - b).max(axis=2)
    bad = 100.0 * float((d > tol).sum()) / d.size
    blank = float((b.max(axis=2) > 0).mean()) < 0.01
    ok = bad <= lim and not blank
    print("%s opengl conformance %-13s %6.3f%% of pixels differ by more than %d (limit %.2f%%), mean %.2f, max %d%s"
          % ("PASS" if ok else "FAIL", n + ":", bad, tol, lim, float(d.mean()), int(d.max()), " [reference is blank]" if blank else ""))
    if not ok: fail = 1
    if out:
        os.makedirs(out, exist_ok=True)
        diff = np.clip(np.abs(a - b) * 8, 0, 255).astype(np.uint8)
        Image.fromarray(np.concatenate([a.astype(np.uint8), b.astype(np.uint8), diff], axis=1)).save(os.path.join(out, n + ".png"))
sys.exit(fail)
