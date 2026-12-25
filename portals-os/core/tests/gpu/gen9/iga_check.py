"""iga_check.py WORK_DIR KERNEL.bin... - every kernel through iga64 (Intel's assembler): it must disassemble as GEN9 without
an error, every instruction as something iga64 can assemble again, and the result must be the same bytes. Messages'
descriptors must be recognised (iga64 prints what a message is; "unknown"/"error" fails)."""
import os, re, subprocess, sys
work, files = sys.argv[1], sys.argv[2:]
seen, bad, insts, ops, msgs, unk = set(), 0, 0, {}, {}, 0
def fail(f, what):
    global bad
    bad += 1
    if bad <= 5: print("   %s: %s" % (os.path.basename(f), what))
for f in files:
    data = open(f, "rb").read()
    if data in seen: continue
    seen.add(data)
    asm = os.path.join(work, "k.asm"); krn = os.path.join(work, "k.krn")
    r = subprocess.run(["iga64", "-p=9", "-d", "-n", "-o", asm, f], capture_output=True, text=True)
    if r.returncode or "error" in (r.stderr + r.stdout).lower(): fail(f, "does not disassemble: " + (r.stderr + r.stdout)[:300]); continue
    text = open(asm).read()
    for line in text.splitlines():
        m = re.match(r"\s*(?:\([^)]*\)\s*)*([a-z][a-z0-9.]*)", line)
        if not m or line.strip().startswith("//"): continue
        ops[m.group(1).split(".")[0]] = ops.get(m.group(1).split(".")[0], 0) + 1; insts += 1
        if "//" in line and m.group(1).startswith("send"):
            c = line.split("//", 1)[1].split(";", 1)[1].strip(); c = re.sub(r"(surface|bti|sampler|offset|at) ?\S+", "", c); msgs[c] = msgs.get(c, 0) + 1
            if "unknown" in c.lower() or "error" in c.lower() or "invalid" in c.lower(): fail(f, "message not recognised: " + line.strip())
    r = subprocess.run(["iga64", "-p=9", "-a", "-Xauto-compact=false", "-o", krn, asm], capture_output=True, text=True)
    if r.returncode or not os.path.exists(krn):
        r = subprocess.run(["iga64", "-p=9", "-a", "-o", krn, asm], capture_output=True, text=True)
    if r.returncode or not os.path.exists(krn): fail(f, "its disassembly does not assemble: " + (r.stderr + r.stdout)[:300]); continue
    again = open(krn, "rb").read()
    if len(again) != len(data): fail(f, "assembled again: %d bytes instead of %d" % (len(again), len(data))); continue
    for i in range(0, len(data), 16):
        if data[i:i+16] != again[i:i+16]:
            fail(f, "instruction %d changes: %s -> %s\n      %s" % (i // 16, data[i:i+16].hex(), again[i:i+16].hex(), [l for l in text.splitlines() if l.startswith("  ")][i // 16].strip())); break
    os.unlink(krn)
print("   iga64: %s" % " ".join("%s:%d" % x for x in sorted(ops.items(), key=lambda x: -x[1])))
for m in sorted(msgs): print("   message (%d): %s" % (msgs[m], m[:150]))
print("%s gen9 iga64: %d different kernels, %d instructions decode as GEN9 and assemble back to the same bytes%s" % ("FAIL" if bad else "PASS", len(seen), insts, "; %d kernels with differences" % bad if bad else ""))
sys.exit(1 if bad else 0)
