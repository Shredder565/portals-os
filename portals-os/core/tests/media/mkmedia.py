#!/usr/bin/env python3
"""mkmedia.py OUT.AVI|OUT.MP4 [SECONDS] - the test video for mplay.exe (tests/media/run.sh):
320x240 Motion JPEG at 15 fps with MP3 sound (44.1 kHz stereo, 128 kbit/s),
made with Pillow + ffmpeg (libmp3lame). OUT.MP4: the same as H.264 (High
profile, CABAC, B-frames, libx264) + AAC-LC in an MP4 file.

Picture: a colour gradient that moves, a big frame number, and the timecode:
16 squares of 16x16 pixels along the bottom edge, white = 1, the frame
number in binary (bit 0 at the left). Sound: 440 Hz at amplitude 6000 all
the time, plus a 1 kHz beep (amplitude 12000, 100 ms) at every whole second.
"""
import math, os, struct, subprocess, sys, tempfile, wave
from PIL import Image, ImageDraw, ImageFont

out = sys.argv[1]
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 5.0
W, H, FPS, RATE = 320, 240, 15, 44100
tmp = tempfile.mkdtemp(prefix="mkmedia")
try:
    font = ImageFont.load_default(size=72)
except TypeError:
    font = ImageFont.load_default()
n = int(secs * FPS)
for f in range(n):
    im = Image.new("RGB", (W, H))
    px = im.load()
    for y in range(0, H - 16):
        for x in range(W):
            px[x, y] = ((x + 4 * f) % 256, (y * 255) // H, (128 + 2 * f) % 256)
    d = ImageDraw.Draw(im)
    d.rectangle([60, 50, 260, 150], fill=(20, 20, 60))
    d.text((80, 60), "%03d" % f, fill=(255, 255, 0), font=font)
    d.rectangle([0, H - 16, W - 1, H - 1], fill=(0, 0, 0))
    for b in range(16):
        if f >> b & 1:
            d.rectangle([16 * b + 2, H - 14, 16 * b + 13, H - 3], fill=(255, 255, 255))
    im.save(os.path.join(tmp, "f%04d.png" % f))
wav = os.path.join(tmp, "a.wav")
w = wave.open(wav, "wb")
w.setnchannels(2); w.setsampwidth(2); w.setframerate(RATE)
frames = bytearray()
for i in range(int(secs * RATE)):
    t = i / RATE
    v = 6000 * math.sin(2 * math.pi * 440 * t)
    if t >= 1 and (t % 1.0) < 0.1:
        v += 12000 * math.sin(2 * math.pi * 1000 * t)
    s = int(round(v))
    frames += struct.pack("<hh", s, s)
w.writeframes(bytes(frames)); w.close()
v = os.path.join(tmp, "v.avi")
a = os.path.join(tmp, "a.mp3")
ff = ["ffmpeg", "-loglevel", "error", "-y"]
if out.upper().endswith(".MP4"):
    subprocess.check_call(ff + ["-framerate", str(FPS), "-i", os.path.join(tmp, "f%04d.png"), "-i", wav, "-c:v", "libx264", "-pix_fmt", "yuv420p", "-profile:v", "high",
                                "-x264-params", "keyint=30:bframes=3:ref=3:crf=20", "-c:a", "aac", "-b:a", "128k", "-movflags", "+faststart", out])
    for x in os.listdir(tmp):
        os.unlink(os.path.join(tmp, x))
    os.rmdir(tmp)
    sys.exit(0)
# video and sound separately, then muxed without re-encoding (encoding both in one
# run makes ffmpeg drop the second frame to line up with the MP3's encoder delay)
subprocess.check_call(ff + ["-framerate", str(FPS), "-i", os.path.join(tmp, "f%04d.png"), "-c:v", "mjpeg", "-q:v", "3",
                            "-pix_fmt", "yuvj420p", v])
subprocess.check_call(ff + ["-i", wav, "-c:a", "libmp3lame", "-b:a", "128k", "-ar", str(RATE), a])
subprocess.check_call(ff + ["-i", v, "-i", a, "-map", "0:v", "-map", "1:a", "-c", "copy", "-avoid_negative_ts", "disabled", out])
for x in os.listdir(tmp):
    os.unlink(os.path.join(tmp, x))
os.rmdir(tmp)
