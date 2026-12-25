"""genxml.py GEN90.XML DUMP_DIR... FILE.batch... - decode our command batches (and DIR/state.txt, the state structures they
point to) with the packet descriptions of Mesa's genxml, which are generated from Intel's documentation and used on real
hardware. For every packet: it exists, its length is the documented one, no bit is set outside a documented field, every
field with enumerated values has one of them. Prints how often each packet was seen."""
import os, re, sys, struct
import xml.etree.ElementTree as ET

def load(path):
    items = {}
    root = ET.parse(path).getroot()
    for i in root.findall("import"):
        ex = {e.get("name") for e in i.findall("exclude")}
        items.update({k: v for k, v in load(os.path.join(os.path.dirname(path), i.get("name"))).items() if k[1] not in ex})
    for e in root:
        if e.tag != "import": items[(e.tag, e.get("name"))] = e
    return items
I = load(sys.argv[1])
SKIP = re.compile("HCP|HEVC|MFX|MFD|MFC|VDENC|HUC|SFC|GPGPU|MEDIA|RAYTRAC")
enums = {n: {int(v.get("value"), 0) for v in e.findall("value")} for (t, n), e in I.items() if t == "enum"}
OFF = {"3DSTATE_GS"}         # sent as zeros: the stage is off, its enumerations mean nothing
bad, seen, checked, shown = 0, {}, 0, set()

def fields(e, base, total):
    """(name, start, end, type, values) with groups unrolled; count 0 = to the end"""
    for f in e:
        if f.tag == "field":
            yield (f.get("name"), base + int(f.get("start")), base + int(f.get("end")), f.get("type"), {int(v.get("value"), 0) for v in f.findall("value")}, f.get("default"))
        elif f.tag == "group":
            s, c, z = int(f.get("start")), int(f.get("count")), int(f.get("size"))
            n = c if c else (total * 32 - base - s) // z
            for k in range(n): yield from fields(f, base + s + k * z, total)
def complain(where, what):
    global bad
    bad += 1
    if (where.split("@")[0], what.split("=")[0]) in shown or len(shown) > 40: return
    shown.add((where.split("@")[0], what.split("=")[0])); print("   %s: %s" % (where, what))
def check(name, e, dw, where, base=0):
    global checked
    checked += 1
    known = [0] * len(dw)
    val = 0
    for i, d in enumerate(dw): val |= d << (32 * i)
    for fn, s, en, ty, vals, dflt in fields(e, 0, len(dw)):
        if s >= len(dw) * 32: continue
        v = (val >> s) & ((1 << (en - s + 1)) - 1)
        for b in range(s, min(en + 1, len(dw) * 32)): known[b // 32] |= 1 << (b % 32)
        if ("struct", ty) in I and en - s + 1 >= 32:
            n = (en - s + 1) // 32
            check(ty, I[("struct", ty)], [(v >> (32 * k)) & 0xFFFFFFFF for k in range(n)], where + "." + ty)
        if name in OFF and v == 0: continue
        if ty in enums and v not in enums[ty]: complain(where, "%s=%d is not a value of %s" % (fn, v, ty))
        if vals and ty != "bool" and v not in vals and v != 0: complain(where, "%s=%d is not one of %s" % (fn, v, sorted(vals)))
        if ty == "mbz" and v: complain(where, "%s=%d must be zero" % (fn, v))
        if dflt is not None and re.match("DWord Length|.*Opcode|Command (Sub)?[Tt]ype", fn) and fn != "DWord Length" and v != int(dflt): complain(where, "%s=%d, not %s" % (fn, v, dflt))
    for i, d in enumerate(dw):
        if d & ~known[i]: complain(where, "dword %d=%08x has bits %08x outside every field" % (i, d, d & ~known[i]))
ops = {}
for (t, n), e in I.items():
    if t != "instruction" or SKIP.search(n): continue
    key = mask = 0
    for f in e.findall("field"):
        if int(f.get("start")) >= 32 or f.get("default") is None or f.get("name") == "DWord Length": continue
        s, en = int(f.get("start")), int(f.get("end")); key |= int(f.get("default")) << s; mask |= ((1 << (en - s + 1)) - 1) << s
    ops.setdefault(mask, {})[key] = (n, e)
nb = 0
for path in sys.argv[2:]:
    if path.endswith(".txt"):
        for l in open(path):
            w = l.split(); seen[w[0]] = seen.get(w[0], 0) + 1
            check(w[0], I[("struct", w[0])], [int(x, 16) for x in w[1:]], w[0])
        continue
    d = open(path, "rb").read(); dw = struct.unpack("<%dI" % (len(d) // 4), d); i = 0; nb += 1
    while i < len(dw):
        h, hit = dw[i], None
        for m in sorted(ops, key=lambda m: -bin(m).count("1")):
            if h & m in ops[m]: hit = ops[m][h & m]; break
        if h == 0: i += 1; continue
        if not hit: complain("%s@%d" % (os.path.basename(path), i), "%08x is no known command" % h); break
        n, e = hit
        ln = 1 if e.get("bias") == "1" else (h & 0xFF) + 2
        seen[n] = seen.get(n, 0) + 1
        want = e.get("length")
        if want and int(want) != ln: complain(n, "length %d, documented %s" % (ln, want))
        check(n, e, dw[i:i + ln], "%s@%d" % (n, i))
        i += ln
        if n == "MI_BATCH_BUFFER_END": break
print("   " + " ".join("%s:%d" % (k.replace("3DSTATE_", ""), v) for k, v in sorted(seen.items(), key=lambda x: -x[1])))
print("%s gen9 packets against genxml: %d packets and structures of %d batches, %d kinds, %d complaints" % ("FAIL" if bad else "PASS", checked, nb, len(seen), bad))
sys.exit(1 if bad else 0)
