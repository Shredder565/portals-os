#!/usr/bin/env python3
"""randstream.py SEED OUT.264 [FRAMES] - writes a random but legal H.264 stream
(CAVLC, Main/High profile, no residual data) with the syntax x264 never uses,
to compare Portals' decoder with ffmpeg's:

  * long-term references and every memory_management_control_operation
    (1-6), adaptive and sliding-window marking, reference list modification
    with short- and long-term pictures
  * explicit weighted prediction in P and B slices (all kinds of weights and
    offsets), implicit weights, temporal and spatial direct prediction with
    direct_8x8_inference_flag 0 and 1
  * picture order count types 0, 1 and 2, small frame_num and POC ranges that
    wrap around, non-reference pictures, frame_num gaps
  * every P and B macroblock and sub-macroblock type with random references
    and vectors (far outside the picture too), I_PCM and Intra 16x16 DC
    macroblocks, several slices per picture with their own type, reference
    counts and deblocking parameters
"""
import random, sys

seed, out = int(sys.argv[1]), sys.argv[2]
R = random.Random(seed)
FRAMES = int(sys.argv[3]) if len(sys.argv) > 3 else 24


class Bits:
    def __init__(self): self.b = []
    def u(self, n, v): self.b += [v >> (n - 1 - i) & 1 for i in range(n)]
    def ue(self, v):
        v += 1
        n = v.bit_length()
        self.u(n - 1, 0); self.u(n, v)
    def se(self, v): self.ue(2 * v - 1 if v > 0 else -2 * v)
    def align(self, bit=0):
        while len(self.b) % 8: self.b.append(bit)
    def nal(self, ref, typ):
        self.b.append(1); self.align()
        raw = bytes(int("".join(map(str, self.b[i:i + 8])), 2) for i in range(0, len(self.b), 8))
        o, z = bytearray([ref << 5 | typ]), 0
        for c in raw:
            if z >= 2 and c <= 3: o.append(3); z = 0
            o.append(c); z = z + 1 if c == 0 else 0
        return b"\0\0\0\1" + bytes(o)


W, H = R.choice([(4, 3), (5, 2), (3, 4), (2, 2)])
MBS = W * H
LFN = R.choice([4, 4, 5, 8])                    # log2_max_frame_num
POCT = R.choice([0, 0, 0, 1, 2])
LPOC = R.choice([5, 6, 8])
NREF = R.randint(1, 6)
INFER = R.randint(0, 1)
WP, WB = R.randint(0, 1), R.randint(0, 2)
HIGH = R.randint(0, 1)
CQP = R.randint(-4, 4)
CIP = R.randint(0, 1)
GAPS = POCT == 0 and R.random() < 0.3
DZ = R.randint(0, 1)
MAXFN = 1 << LFN
data = b""

s = Bits()
s.u(8, 100 if HIGH else 77); s.u(8, 0); s.u(8, 51); s.ue(0)
if HIGH: s.ue(1); s.ue(0); s.ue(0); s.u(1, 0); s.u(1, 0)
s.ue(LFN - 4); s.ue(POCT)
OFFR = [4, 2] if POCT == 1 else []
if POCT == 0: s.ue(LPOC - 4)
elif POCT == 1:
    s.u(1, DZ); s.se(-1); s.se(1); s.ue(len(OFFR))
    for o in OFFR: s.se(o)
s.ue(NREF); s.u(1, int(GAPS)); s.ue(W - 1); s.ue(H - 1); s.u(1, 1); s.u(1, INFER)
crop = R.random() < 0.3
s.u(1, int(crop))
if crop: s.ue(0); s.ue(R.randint(0, 6)); s.ue(R.randint(0, 3)); s.ue(R.randint(0, 3))
s.u(1, 1)                                         # VUI: only the bitstream restriction (reordering depth)
for _ in range(4): s.u(1, 0)                      # aspect, overscan, video signal, chroma loc
s.u(1, 0); s.u(1, 0); s.u(1, 0); s.u(1, 0)        # timing, nal hrd, vcl hrd, pic_struct
s.u(1, 1); s.u(1, 1); s.ue(0); s.ue(0); s.ue(16); s.ue(16); s.ue(0 if POCT == 2 else min(2, 16)); s.ue(max(NREF, 2) + 2)
data += s.nal(3, 7)
p = Bits()
p.ue(0); p.ue(0); p.u(1, 0); p.u(1, 0); p.ue(0); p.ue(0); p.ue(0); p.u(1, WP); p.u(2, WB); p.se(0); p.se(0); p.se(CQP); p.u(1, 1); p.u(1, CIP); p.u(1, 0)
data += p.nal(3, 8)

# our picture of the decoded picture buffer: dicts with fn, poc, lt (None: short-term)
dpb = []
fn = 0; prev_ref_fn = 0; max_lt = -1


def pcm(b):
    b.align()
    k = R.randint(0, 3)
    base = [R.randint(16, 235) for _ in range(6)]
    for plane, n in ((0, 16), (1, 8), (2, 8)):
        for y in range(n):
            for x in range(n):
                v = base[plane] + (x * R.randint(0, 3) if k & 1 else 0) + (R.randint(-20, 20) if k & 2 else 0) + y * (plane + 1)
                b.u(8, max(1, min(254, v)))


def mvd(b):
    r = R.random()
    m = 3 if r < 0.4 else 24 if r < 0.9 else 400
    b.se(R.randint(-m, m)); b.se(R.randint(-m, m))


def te(b, n, v):
    if n == 2: b.u(1, 1 - v)
    elif n > 2: b.ue(v)


BT = [None, (0, 1), (0, 2), (0, 3)] + [(1 + (i & 1), l) for i, l in enumerate([(1, 1)] * 2 + [(2, 2)] * 2 + [(1, 2)] * 2 + [(2, 1)] * 2 + [(1, 3)] * 2 +
                                                                                 [(2, 3)] * 2 + [(3, 1)] * 2 + [(3, 2)] * 2 + [(3, 3)] * 2)]
BSUB = [(0, 0), (0, 1), (0, 2), (0, 3), (1, 1), (2, 1), (1, 2), (2, 2), (1, 3), (2, 3), (3, 1), (3, 2), (3, 3)]
SUBN = [1, 2, 2, 4]


def dc_none(b, i):
    """coeff_token of an empty Intra16x16DCLevel: nC comes from the neighbours' counts, 16 for I_PCM, else 0"""
    a = cur_nnz.get(i - 1) if i % W else None
    t = cur_nnz.get(i - W)
    nc = (a + t + 1) >> 1 if a is not None and t is not None else a if a is not None else t if t is not None else 0
    if nc < 2: b.u(1, 1)
    elif nc < 4: b.u(2, 3)
    elif nc < 8: b.u(4, 15)
    else: b.u(6, 3)


def slice_mbs(b, typ, first, count, nref):
    global cur_nnz
    cur_nnz = {}
    skip = 0
    i = first
    end = first + count
    while i < end:
        if typ != 2 and R.random() < (0.3 if typ == 0 else 0.4):
            skip += 1; cur_nnz[i] = 0; i += 1; continue
        if typ != 2: b.ue(skip); skip = 0
        if typ == 2 or R.random() < 0.12:
            off = {2: 0, 0: 5, 1: 23}[typ]
            if R.random() < (0.75 if typ == 2 else 0.4): b.ue(off + 25); pcm(b); cur_nnz[i] = 16
            else: b.ue(off + 3); b.ue(0); b.se(R.randint(-3, 3)); dc_none(b, i); cur_nnz[i] = 0
        else:
            one_inter(b, typ, nref); cur_nnz[i] = 0
        i += 1
    if skip: b.ue(skip)


def one_inter(b, typ, nref):
    if typ == 0:
        t = R.randint(0, 3)
        b.ue(t)
        if t == 3:
            sub = [R.randint(0, 3) for _ in range(4)]
            for x in sub: b.ue(x)
            for x in sub: te(b, nref[0], R.randrange(nref[0]))
            for x in sub:
                for _ in range(SUBN[x]): mvd(b)
        else:
            n = 1 if t == 0 else 2
            for _ in range(n): te(b, nref[0], R.randrange(nref[0]))
            for _ in range(n): mvd(b)
    else:
        t = R.choice([0, 22, 22, R.randint(0, 22), R.randint(1, 21)])
        b.ue(t)
        if t == 22: uses = [BSUB[x] for x in (R.randint(0, 12) for _ in range(4))]
        if t == 22:
            for x in uses: b.ue(BSUB.index(x))
            for l in (0, 1):
                for x in uses:
                    if x[1] >> l & 1: te(b, nref[l], R.randrange(nref[l]))
            for l in (0, 1):
                for x in uses:
                    if x[1] >> l & 1:
                        for _ in range(SUBN[x[0]]): mvd(b)
        elif t:
            use = [BT[t][1]] if t < 4 else BT[t][1]
            for l in (0, 1):
                for x in use:
                    if x >> l & 1: te(b, nref[l], R.randrange(nref[l]))
            for l in (0, 1):
                for x in use:
                    if x >> l & 1: mvd(b)
    b.ue(0)


def picnum(f, cur): return f["fn"] - MAXFN if f["fn"] > cur else f["fn"]


def initial_list(l, typ, poc):
    """8.2.4.2: short-term pictures by PicNum or by picture order count, then the long-term ones"""
    sh, lg = [f for f in dpb if f["lt"] is None], sorted((f for f in dpb if f["lt"] is not None), key=lambda f: f["lt"])
    if typ == 0: return sorted(sh, key=lambda f: -picnum(f, fn)) + lg
    before, after = sorted((f for f in sh if f["poc"] <= poc), key=lambda f: -f["poc"]), sorted((f for f in sh if f["poc"] > poc), key=lambda f: f["poc"])
    return (after + before if l else before + after) + lg


def write_picture(idr, ref, typ, poc, idr_id):
    global data, dpb, max_lt
    # marking is decided once per picture and repeated in every slice
    mm = []
    adaptive = 0
    lt_idr = R.randint(0, 1) if idr else 0
    after = [dict(f) for f in dpb]
    me = {"fn": fn, "poc": poc, "lt": None, "id": object(), "refs": set()}
    nmax = max_lt
    mm5 = False
    if ref and not idr:
        adaptive = int(R.random() < 0.5)
        if adaptive:
            if NREF > 1 and R.random() < 0.5:
                nmax = R.randint(0, 2); mm.append((4, nmax + 1))
                after = [f for f in after if f["lt"] is None or f["lt"] <= nmax]
            for _ in range(R.randint(0, 3)):
                sh = [f for f in after if f["lt"] is None and not f.get("gap")]
                lg = [f for f in after if f["lt"] is not None]
                op = R.choice([1, 2, 3, 3])
                if op == 1 and sh: f = R.choice(sh); mm.append((1, fn - picnum(f, fn) - 1)); after.remove(f)
                elif op == 2 and lg: f = R.choice(lg); mm.append((2, f["lt"])); after.remove(f)
                elif op == 3 and sh and nmax >= 0:
                    f = R.choice(sh); k = R.randint(0, nmax)
                    mm.append((3, fn - picnum(f, fn) - 1, k))
                    after = [g for g in after if g["lt"] != k or g is f]
                    f["lt"] = k
            if POCT != 1 and R.random() < 0.08: mm.append((5,)); after = []; nmax = -1; mm5 = True
            if nmax >= 0 and R.random() < 0.3 and not mm5:
                k = R.randint(0, nmax); mm.append((6, k)); after = [g for g in after if g["lt"] != k]; me["lt"] = k
            while len(after) + 1 > NREF:                  # make room, as a legal stream must
                f = after[0]
                if f["lt"] is None: mm.append((1, fn - picnum(f, fn) - 1))
                else: mm.append((2, f["lt"]))
                after.remove(f)
            # op 6 and op 4 order does not matter to the result; 5 must not mix with 1 or 3
            if mm5: mm = [m for m in mm if m[0] not in (1, 3)]
        else:
            while len(after) >= NREF:
                sh = [f for f in after if f["lt"] is None]
                if not sh: adaptive = 1; f = after[0]; mm.append((2, f["lt"]))
                else: f = min(sh, key=lambda g: picnum(g, fn))
                after.remove(f)
    parts = sorted(R.sample(range(1, MBS), R.randint(0, min(2, MBS - 1)))) if R.random() < 0.5 else []
    parts = [0] + parts + [MBS]
    me["one"] = len(parts) == 2
    for a, e in zip(parts, parts[1:]):
        t = typ if R.random() < 0.8 else 2                  # (P and B in one picture: ffmpeg's filter then looks at list 0 only)
        b = Bits()
        b.ue(a); b.ue(t); b.ue(0); b.u(LFN, fn)
        if idr: b.ue(idr_id)
        if POCT == 0: b.u(LPOC, poc & ((1 << LPOC) - 1))
        elif POCT == 1 and not DZ: b.se(0)
        hdr = len(b.b)                                # direct_spatial_mv_pred_flag goes here, once the lists are known
        lists = [[], []]
        nref = [1, 1]
        if t != 2:
            avail = len(dpb)
            nref = [R.randint(1, min(8, avail + 1)), R.randint(1, min(8, avail + 1))]
            nref = [min(n, avail) for n in nref]
            b.u(1, 1); b.ue(nref[0] - 1)
            if t == 1: b.ue(nref[1] - 1)
            for l in range(2 if t == 1 else 1):
                usable = [f for f in dpb if not f.get("gap")]
                gapped = len(usable) != len(dpb)
                mod = gapped or R.random() < 0.4
                b.u(1, int(mod))
                cur = initial_list(l, t, poc)
                if l and len(cur) > 1 and [f["id"] for f in cur] == [f["id"] for f in initial_list(0, t, poc)]: cur[0], cur[1] = cur[1], cur[0]
                cur = cur[:nref[l]]
                at = 0
                if mod:
                    pred = fn
                    for _ in range(nref[l] if gapped else R.randint(1, nref[l])):
                        f = R.choice(usable)
                        if f["lt"] is not None: b.ue(2); b.ue(f["lt"])
                        else:
                            d = (f["fn"] - pred) % MAXFN
                            if d == 0: d = MAXFN
                            if R.random() < 0.5 and d < MAXFN: b.ue(1); b.ue(d - 1)
                            else:
                                d = (pred - f["fn"]) % MAXFN or MAXFN
                                b.ue(0); b.ue(d - 1)
                            pred = f["fn"]
                        tail = [g for g in cur[at:] if g["id"] is not f["id"]]
                        cur = (cur[:at] + [f] + tail)[:nref[l]]; at += 1
                    b.ue(3)
                lists[l] = cur
            for x in lists: me["refs"] |= {f["id"] for f in x}
            if t == 1:                              # temporal: list 0 must hold every picture the co-located one refers to
                # (and ffmpeg keeps the lists of one slice per picture only: no co-located pictures of several slices)
                temporal = R.random() < 0.7 and lists[1][0].get("one") and lists[1][0]["refs"] <= {f["id"] for f in lists[0]}
                b.b.insert(hdr, int(not temporal))
            if (t == 0 and WP) or (t == 1 and WB == 1):
                ld, lc = (R.randint(0, 7 - t), R.randint(0, 7 - t))      # B: the sum of two weights must stay within -128..128
                b.ue(ld); b.ue(lc)
                for l in range(2 if t == 1 else 1):
                    for _ in range(nref[l]):
                        for n, k in ((1, ld), (2, lc)):
                            f = R.randint(0, 1)
                            b.u(1, f)
                            for _ in range(n * f):
                                b.se(max(-60, min(60, (1 << k) + R.randint(-20, 20)))); b.se(R.randint(-30, 30))
        if ref:
            if idr: b.u(1, 0); b.u(1, lt_idr)
            else:
                b.u(1, adaptive)
                if adaptive:
                    for m in mm:
                        for v in m: b.ue(v)
                    b.ue(0)
        b.se(R.randint(-8, 12))
        idc = R.choice([0, 0, 0, 1, 2])
        b.ue(idc)
        if idc != 1: b.se(R.randint(-6, 6)); b.se(R.randint(-6, 6))
        slice_mbs(b, t, a, e - a, nref)
        data += b.nal(2 if ref else 0, 5 if idr else 1)
    if idr: dpb = [dict(me, fn=0, poc=0, lt=0 if lt_idr else None)]; max_lt = 0 if lt_idr else -1
    elif ref: dpb = after + [me]; max_lt = nmax
    if mm5: me["fn"] = 0; me["poc"] = 0
    return mm5


poc = 0; idr_id = 0
n = 0
base = 0                      # POC of the last IDR / operation 5
last_was_nonref = False
no_b = False
while n < FRAMES:
    if n == 0 or R.random() < 0.04:
        fn = 0; idr_id = (idr_id + 1) % 4
        write_picture(True, True, 2, 0, idr_id)
        prev_ref_fn = 0; poc = 0; n += 1; last_was_nonref = no_b = False
        continue
    # a group: an anchor, then up to two pictures before it in output order
    nb = 0 if POCT else R.choice([0, 0, 1, 2])
    anchor = poc + 2 * (nb + 1)
    plan = [(anchor, R.choice([0, 0, 0, 1, 2]), True if nb else R.random() < 0.8)] + [(poc + 2 * (k + 1), 1, R.random() < 0.4) for k in range(nb)]
    poc = anchor
    for k, (pc, typ, isref) in enumerate(plan):
        if POCT and last_was_nonref: isref = True         # types 1 and 2: no two non-reference pictures in a row
        if GAPS and k == 0 and R.random() < 0.15 and not last_was_nonref:
            g = R.randint(1, 3)
            for _ in range(g):
                prev_ref_fn = (prev_ref_fn + 1) % MAXFN
                while len(dpb) >= NREF:
                    sh = [f for f in dpb if f["lt"] is None]
                    if not sh: break
                    dpb.remove(min(sh, key=lambda f: picnum(f, prev_ref_fn)))
                if len(dpb) < NREF: dpb.append({"fn": prev_ref_fn, "poc": 0, "lt": None, "gap": 1, "id": object(), "refs": set()})
        fn = (prev_ref_fn + 1) % MAXFN
        if all(f.get("gap") for f in dpb): typ = 2
        if any(f.get("gap") for f in dpb) and typ == 1: typ = 0          # their order counts are not defined
        if any(f["fn"] == fn and f["lt"] is None for f in dpb): typ = 2
        if no_b and typ == 1: typ = 0
        m5 = write_picture(False, isref, typ, pc, 0)
        n += 1
        last_was_nonref = not isref
        if isref: prev_ref_fn = fn
        if m5:
            prev_ref_fn = 0; poc = 0
            no_b = True                              # ffmpeg keeps the old order count of such a picture (the standard: 0)
            break
open(out, "wb").write(data)
if "-v" in sys.argv: print("%dx%d lfn=%d poct=%d nref=%d infer=%d wp=%d wb=%d cqp=%d cip=%d gaps=%d pics=%d" % (W, H, LFN, POCT, NREF, INFER, WP, WB, CQP, CIP, GAPS, n))
