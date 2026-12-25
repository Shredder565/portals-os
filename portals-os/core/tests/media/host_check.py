#!/usr/bin/env python3
"""host_check.py WORKDIR HERE - makes test files with ffmpeg / Pillow, runs
test_host on them and compares with the reference decoders (see run-host.sh)."""
import os, subprocess, sys
import numpy as np
from PIL import Image, ImageDraw

B, here = sys.argv[1], sys.argv[2]
T = os.path.join(B, "test_host")
fail = 0
def check(ok, text):
    global fail
    print(("PASS " if ok else "FAIL ") + text)
    if not ok: fail = 1
def ff(*args):
    subprocess.check_call(["ffmpeg", "-loglevel", "error", "-y"] + list(args))
def run(*args):
    return subprocess.run([T] + list(args), capture_output=True, text=True)

def compare_pcm(ours, ref, ch):
    a = np.fromfile(ours, dtype="<i2").astype(float)
    b = np.fromfile(ref, dtype="<i2").astype(float)
    n = min(len(a), len(b))
    if n == 0: return -1, 0, 1e9, 0
    a, b = a[:n], b[:n]
    e = np.sum((a - b) ** 2)
    snr = 10 * np.log10(np.sum(b ** 2) / max(e, 1e-9))
    return snr, len(a) // ch, np.max(np.abs(a - b)), len(b) // ch

# ---- MP3 ----
mp3s = [
    ("44.1 kHz stereo 128 kbit/s (MPEG-1, joint stereo)", ["-f", "lavfi", "-i", "sine=frequency=440:duration=3:sample_rate=44100", "-f", "lavfi", "-i",
      "sine=frequency=1000:duration=3:sample_rate=44100", "-filter_complex", "[0][1]amerge=inputs=2", "-b:a", "128k"]),
    ("48 kHz stereo VBR -q 2, pink noise", ["-f", "lavfi", "-i", "anoisesrc=d=3:c=pink:r=48000:a=0.3", "-ac", "2", "-q:a", "2"]),
    ("32 kHz stereo 96 kbit/s, transients (short blocks)", ["-f", "lavfi", "-i",
      "aevalsrc='if(lt(mod(t,0.25),0.01),sin(2*PI*2000*t),0)+0.3*sin(2*PI*220*t)|0.5*sin(2*PI*330*t)':s=32000:d=3", "-b:a", "96k"]),
    ("44.1 kHz stereo 320 kbit/s, noise", ["-f", "lavfi", "-i", "anoisesrc=d=3:c=pink:r=44100:a=0.3", "-ac", "2", "-b:a", "320k"]),
    ("22.05 kHz mono 32 kbit/s (MPEG-2 LSF)", ["-f", "lavfi", "-i", "sine=frequency=300:duration=3:sample_rate=22050", "-ac", "1", "-b:a", "32k"]),
    ("24 kHz joint stereo 48 kbit/s (MPEG-2)", ["-f", "lavfi", "-i", "aevalsrc='0.4*sin(2*PI*500*t)*sin(2*PI*2*t)|0.4*sin(2*PI*500*t)*cos(2*PI*2*t)':s=24000:d=3",
      "-b:a", "48k", "-joint_stereo", "1"]),
    ("11.025 kHz stereo 24 kbit/s (MPEG-2.5)", ["-f", "lavfi", "-i", "anoisesrc=d=3:c=pink:r=11025:a=0.3", "-ac", "2", "-b:a", "24k"]),
    ("8 kHz mono 16 kbit/s (MPEG-2.5)", ["-f", "lavfi", "-i", "anoisesrc=d=3:c=white:r=8000:a=0.2", "-ac", "1", "-b:a", "16k"]),
]
for i, (name, args) in enumerate(mp3s):
    f = os.path.join(B, "t%d.mp3" % i)
    ff(*args, "-c:a", "libmp3lame", "-write_xing", "0", f)
    r = run("mp3", f, f + ".raw")
    ff("-i", f, "-f", "s16le", "-acodec", "pcm_s16le", f + ".ref")
    ch = 1 if "mono" in name else 2
    snr, n, mx, nref = compare_pcm(f + ".raw", f + ".ref", ch)
    check(r.returncode == 0 and snr > 60 and mx <= 4 and abs(n - nref) <= 1152,
          "MP3 %s: SNR %.1f dB against ffmpeg, max difference %d, %d of %d samples" % (name, snr, mx, n, nref))

# ---- JPEG ----
w, h = 333, 247
y, x = np.mgrid[0:h, 0:w]
a = np.zeros((h, w, 3), np.uint8)
a[..., 0] = x * 255 // w; a[..., 1] = y * 255 // h; a[..., 2] = (x ^ y) & 255
im = Image.fromarray(a)
d = ImageDraw.Draw(im)
d.rectangle([40, 40, 120, 100], fill=(255, 0, 0)); d.ellipse([150, 60, 300, 200], fill=(20, 200, 40))
jpegs = [("4:2:0", dict(quality=85, subsampling=2), im), ("4:2:2", dict(quality=90, subsampling=1), im),
         ("4:4:4", dict(quality=75, subsampling=0), im), ("grey", dict(quality=80), im.convert("L")),
         ("restart markers", dict(quality=85, subsampling=2, restart_marker_blocks=5), im)]
for name, kw, img in jpegs:
    f = os.path.join(B, "j_%s.jpg" % name.replace(":", "").replace(" ", "_"))
    img.save(f, **kw)
    r = run("jpeg", f, f + ".raw")
    ref = np.asarray(Image.open(f).convert("RGB")).astype(int)
    ours = np.fromfile(f + ".raw", np.uint8).reshape(h, w, 4)[:, :, [2, 1, 0]].astype(int) if r.returncode == 0 else ref * 0 + 999
    dd = np.abs(ours - ref)
    check(r.returncode == 0 and dd.max() <= 3 and dd.mean() < 0.1, "JPEG %s %dx%d against Pillow: max difference %d, mean %.3f" % (name, w, h, dd.max(), dd.mean()))
# a Motion JPEG frame without its DHT segment (AVI1): the standard tables
src = open(os.path.join(B, "j_420.jpg"), "rb").read()
out, i = bytearray(src[:2]), 2
while i < len(src):
    m, ln = src[i + 1], src[i + 2] << 8 | src[i + 3]
    if m == 0xDA: out += src[i:]; break
    if m != 0xC4: out += src[i:i + 2 + ln]
    i += 2 + ln
f = os.path.join(B, "j_nodht.jpg")
open(f, "wb").write(out)
r = run("jpeg", f, f + ".raw")
ref = np.asarray(Image.open(os.path.join(B, "j_420.jpg")).convert("RGB")).astype(int)
ours = np.fromfile(f + ".raw", np.uint8).reshape(h, w, 4)[:, :, [2, 1, 0]].astype(int)
check(r.returncode == 0 and np.abs(ours - ref).max() <= 3, "JPEG without DHT (Motion JPEG): decoded with the standard tables")
prog = os.path.join(B, "j_prog.jpg")
im.save(prog, quality=80, progressive=True)
r = run("jpeg", prog, prog + ".raw")
ref = np.asarray(Image.open(prog).convert("RGB")).astype(int)
ours = np.fromfile(prog + ".raw", np.uint8).reshape(h, w, 4)[:, :, [2, 1, 0]].astype(int) if r.returncode == 0 else ref + 255
check(r.returncode == 0 and np.abs(ours - ref).max() <= 3, "progressive JPEG against Pillow: max difference %d" % np.abs(ours - ref).max())

# ---- AVI ----
avi = os.path.join(B, "test.avi")
subprocess.check_call([sys.executable, os.path.join(here, "mkmedia.py"), avi, "3"])
od = os.path.join(B, "avi"); os.makedirs(od, exist_ok=True)
r = run("avi", avi, od)
print("   " + r.stdout.strip().replace("\n", "\n   "))
probe = subprocess.run(["ffprobe", "-v", "error", "-count_packets", "-show_entries", "stream=codec_type,nb_read_packets,sample_rate,channels,width,height",
                        "-of", "compact=p=0:nk=0", avi], capture_output=True, text=True).stdout
pv = dict(kv.split("=") for kv in probe.splitlines()[0].split("|"))
pa = dict(kv.split("=") for kv in probe.splitlines()[1].split("|"))
check(r.returncode == 0 and ("chunks %s " % pv["nb_read_packets"]) in r.stdout and "%sx%s MJPG" % (pv["width"], pv["height"]) in r.stdout,
      "AVI: video stream as ffprobe sees it (%s frames %sx%s MJPG)" % (pv["nb_read_packets"], pv["width"], pv["height"]))
check(("chunks %s " % pa["nb_read_packets"]) in r.stdout and "tag 0x55 %s Hz %s ch" % (pa["sample_rate"], pa["channels"]) in r.stdout,
      "AVI: MP3 audio stream as ffprobe sees it (%s chunks, %s Hz, %s ch)" % (pa["nb_read_packets"], pa["sample_rate"], pa["channels"]))
nframes = int(pv["nb_read_packets"])
for fn in (0, 1, nframes - 1):
    raw = os.path.join(od, "frame%d.raw" % fn)
    ref = np.asarray(Image.open(os.path.join(od, "frame%d.jpg" % fn)).convert("RGB")).astype(int)
    ours = np.fromfile(raw, np.uint8).reshape(240, 320, 4)[:, :, [2, 1, 0]].astype(int)
    tc = sum(1 << b for b in range(16) if ours[232, 16 * b + 8].mean() > 128)
    dd = np.abs(ours - ref)
    check(dd.max() <= 3 and tc == fn, "AVI frame %d: decoded like Pillow (max difference %d), timecode %d" % (fn, dd.max(), tc))
ff("-i", avi, "-map", "0:a", "-f", "s16le", "-acodec", "pcm_s16le", os.path.join(od, "audio.ref"))
snr, n, mx, nref = compare_pcm(os.path.join(od, "audio.raw"), os.path.join(od, "audio.ref"), 2)
check(snr > 60 and abs(n - nref) <= 1152, "AVI: the MP3 track from the chunks decodes like ffmpeg's (SNR %.1f dB, %d of %d samples)" % (snr, n, nref))
sys.exit(fail)
