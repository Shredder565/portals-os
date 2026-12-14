#!/usr/bin/env python3
"""mkwav.py OUT.WAV FREQ SECONDS RATE CHANNELS BITS AMPLITUDE - write a sine WAV (stdlib only)."""
import math, struct, sys, wave
out, freq, secs, rate, ch, bits, amp = sys.argv[1], float(sys.argv[2]), float(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6]), float(sys.argv[7])
n = int(secs * rate)
frames = bytearray()
for i in range(n):
    v = amp * math.sin(2 * math.pi * freq * i / rate)
    if bits == 8:
        s = struct.pack("<B", int(round(v / 256)) + 128)
    else:
        s = struct.pack("<h", int(round(v)))
    frames += s * ch
w = wave.open(out, "wb")
w.setnchannels(ch); w.setsampwidth(bits // 8); w.setframerate(rate)
w.writeframes(bytes(frames)); w.close()
