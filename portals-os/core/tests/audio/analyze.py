#!/usr/bin/env python3
"""analyze.py OUT.WAV [--expect boot1|boot2] - checks what Portals played
through QEMU's HD Audio device into a WAV file (QEMU -audiodev wav).

Standard library only. The file is cut into 20 ms windows; for each window
the amplitude of a few test frequencies is measured with the Goertzel
algorithm (a single-bin DFT): amplitude = 2*|X(f)|/N. A tone is "on" in a
window when its amplitude is over a threshold; runs of "on" windows are the
tone's segments. Prints PASS/FAIL lines; exit code 1 on any failure.

boot1 (STARTUP-AUDIO.TXT): sndwav plays TONE1K.WAV (1 kHz, 22.05 kHz mono,
amplitude 12000, 3 s) with PlaySound while sndtone plays 440 Hz (44.1 kHz
stereo, amplitude 16000) through waveOut: 2 s at full volume, then 2 s at
waveOutSetVolume(0x80008000); sndbeep: Beep(1500, 500) and MessageBeep
(880 Hz, 200 ms); "sound test 3000 300" at master volume 100% and 50%
(half-scale tone: 16383, then about 8192).
boot2 (STARTUP-AUDIO2.TXT, hda-output, device at 44.1 kHz): 2 kHz for 500 ms
("sound test 2000 500") and TONE1K.WAV again.
"""
import math, sys, wave

WIN_MS = 20      # Hann main lobe +-100 Hz: 880 Hz and 1 kHz stay apart

def load(path):
    w = wave.open(path, "rb")
    ch, width, rate, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
    raw = w.readframes(n)
    w.close()
    if width != 2:
        raise SystemExit("analyze.py: expected 16-bit samples, got %d bytes" % width)
    import array
    a = array.array("h")
    a.frombytes(raw)
    if sys.byteorder != "little":
        a.byteswap()
    left = a[0::ch]
    right = a[1::ch] if ch > 1 else left
    return rate, left, right

_hann = {}
def goertzel(x, start, n, f, rate):
    """amplitude of frequency f in x[start:start+n], Hann-windowed (so a
    strong tone nearby does not leak into the bin)"""
    w = _hann.get(n)
    if w is None:
        w = _hann[n] = [0.5 - 0.5 * math.cos(2 * math.pi * (i + 0.5) / n) for i in range(n)]
    k = 2 * math.cos(2 * math.pi * f / rate)
    s1 = s2 = 0.0
    for i in range(n):
        s0 = x[start + i] * w[i] + k * s1 - s2
        s2, s1 = s1, s0
    p = s1 * s1 + s2 * s2 - k * s1 * s2
    return 2 * math.sqrt(max(p, 0)) / (n * 0.5)

def segments(on):
    """runs of True: list of (first window, length)"""
    out, start = [], None
    for i, v in enumerate(on + [False]):
        if v and start is None:
            start = i
        elif not v and start is not None:
            out.append((start, i - start))
            start = None
    return out

class Checker:
    def __init__(self):
        self.fail = 0
    def check(self, ok, text):
        print(("PASS " if ok else "FAIL ") + text)
        if not ok:
            self.fail = 1

def analyse(path, freqs):
    rate, left, right = load(path)
    n = rate * WIN_MS // 1000
    nw = len(left) // n
    amp = {f: [goertzel(left, i * n, n, f, rate) for i in range(nw)] for f in freqs}
    ampr = {f: [goertzel(right, i * n, n, f, rate) for i in range(nw)] for f in freqs}
    return rate, nw, amp, ampr

def tone_runs(a, thr, min_windows=3, merge_gap=0):
    on = [v > thr for v in a]
    segs = [s for s in segments(on) if s[1] >= min_windows]
    if merge_gap:
        merged = []
        for s in segs:
            if merged and s[0] - (merged[-1][0] + merged[-1][1]) <= merge_gap:
                merged[-1] = (merged[-1][0], s[0] + s[1] - merged[-1][0])
            else:
                merged.append(s)
        segs = merged
    return segs

def median(v):
    v = sorted(v)
    return v[len(v) // 2] if v else 0

def gaps(a, seg, frac=0.5):
    """windows inside seg whose amplitude drops under frac * the segment's median: runs of them"""
    start, length = seg
    vals = a[start:start + length]
    m = median(vals)
    return [g for g in segments([v < frac * m for v in vals])], m

def boot1(path, c):
    F = [440, 1000, 1500, 880, 3000]
    rate, nw, amp, ampr = analyse(path, F)
    print("   %s: %d Hz, %.1f s, %d windows of %d ms" % (path, rate, nw * WIN_MS / 1000, nw, WIN_MS))
    # 440 Hz: two segments (full, then half volume), about 2 s each
    s440 = tone_runs(amp[440], 1500, 1000 // WIN_MS, merge_gap=1)
    c.check(len(s440) == 2, "440 Hz (waveOut) plays in two parts: %s" % [(a * WIN_MS, b * WIN_MS) for a, b in s440])
    if len(s440) == 2:
        (a1, l1), (a2, l2) = s440
        c.check(1900 <= l1 * WIN_MS <= 2150 and 1900 <= l2 * WIN_MS <= 2150, "440 Hz parts last about 2 s each (%d ms, %d ms)" % (l1 * WIN_MS, l2 * WIN_MS))
        g1, m1 = gaps(amp[440], (a1 + 1, l1 - 2))
        g2, m2 = gaps(amp[440], (a2 + 1, l2 - 2))
        c.check(14500 <= m1 <= 17500, "440 Hz level at full volume: %.0f (written 16000)" % m1)
        ratio = m2 / m1 if m1 else 0
        c.check(0.47 <= ratio <= 0.53, "waveOutSetVolume(0x80008000) halves the amplitude: %.0f -> %.0f (x%.3f)" % (m1, m2, ratio))
        long_gaps = [g for g in g1 + g2 if g[1] * WIN_MS >= 30]
        c.check(not long_gaps, "no dropouts in the 440 Hz parts (%d short dips, longest %d ms)"
                % (len(g1 + g2), max([g[1] for g in g1 + g2] or [0]) * WIN_MS))
        # sample level: a sine never stays near 0 for long; a run of silent samples is a dropout
        _, left, _ = load(path)
        n = rate * WIN_MS // 1000
        worst = 0
        for a, l in s440:
            run = 0
            for v in left[(a + 1) * n:(a + l - 1) * n]:
                run = run + 1 if -64 < v < 64 else 0
                worst = max(worst, run)
        c.check(worst * 1000 < 2 * rate, "no silent gaps inside the 440 Hz parts (longest near-zero run %d samples)" % worst)
        mr = median(ampr[440][a1 + 1:a1 + l1 - 1])
        c.check(abs(mr - m1) < 0.05 * m1, "both channels carry the 440 Hz tone (L %.0f, R %.0f)" % (m1, mr))
    # 1 kHz: PlaySound of a 22.05 kHz mono WAV, 3 s, at the same time as the 440 Hz tone
    s1k = tone_runs(amp[1000], 1500, 1000 // WIN_MS, merge_gap=1)
    c.check(len(s1k) >= 1, "1 kHz (PlaySound of TONE1K.WAV) is there")
    if s1k:
        st, ln = max(s1k, key=lambda s: s[1])
        g, m = gaps(amp[1000], (st + 1, ln - 2))
        c.check(2900 <= ln * WIN_MS <= 3150, "1 kHz lasts about 3 s (%d ms)" % (ln * WIN_MS))
        c.check(11000 <= m <= 13000, "1 kHz level: %.0f (the WAV has 12000)" % m)
        c.check(not [x for x in g if x[1] * WIN_MS >= 30], "no dropouts in the 1 kHz tone")
        if s440:
            a, l = s440[0]
            both = sum(1 for i in range(nw) if a <= i < a + l and st <= i < st + ln)
            c.check(both * WIN_MS >= 500, "440 Hz and 1 kHz play at the same time (mixed) for %d ms" % (both * WIN_MS))
    # Beep(1500, 500)
    s15 = tone_runs(amp[1500], 3000, 3)
    c.check(len(s15) == 1 and 450 <= s15[0][1] * WIN_MS <= 550, "Beep(1500, 500): %s ms" % [l * WIN_MS for _, l in s15])
    if s15:
        m = median(amp[1500][s15[0][0] + 1:s15[0][0] + s15[0][1] - 1])
        c.check(15000 <= m <= 17500, "Beep level %.0f (half scale)" % m)
    # MessageBeep(MB_ICONEXCLAMATION): 880 Hz, 200 ms
    s88 = tone_runs(amp[880], 3000, 3)
    c.check(len(s88) == 1 and 160 <= s88[0][1] * WIN_MS <= 240, "MessageBeep: 880 Hz for %s ms" % [l * WIN_MS for _, l in s88])
    # sound test 3000 300 at 100% and at 50%
    s3k = tone_runs(amp[3000], 2000, 3)
    c.check(len(s3k) == 2 and all(260 <= l * WIN_MS <= 340 for _, l in s3k), "sound test 3000 300, twice: %s ms" % [l * WIN_MS for _, l in s3k])
    if len(s3k) == 2:
        m1 = median(amp[3000][s3k[0][0] + 1:s3k[0][0] + s3k[0][1] - 1])
        m2 = median(amp[3000][s3k[1][0] + 1:s3k[1][0] + s3k[1][1] - 1])
        c.check(0.47 <= m2 / m1 <= 0.53, "sound vol 50 halves the master volume: %.0f -> %.0f" % (m1, m2))

def boot2(path, c):
    F = [2000, 1000]
    rate, nw, amp, _ = analyse(path, F)
    print("   %s: %d Hz, %.1f s" % (path, rate, nw * WIN_MS / 1000))
    s2k = tone_runs(amp[2000], 3000, 3)
    c.check(len(s2k) == 1 and 450 <= s2k[0][1] * WIN_MS <= 550, "44.1 kHz device: sound test 2000 500 -> %s ms" % [l * WIN_MS for _, l in s2k])
    s1k = tone_runs(amp[1000], 1500, 1000 // WIN_MS, merge_gap=1)
    if s1k:
        st, ln = max(s1k, key=lambda s: s[1])
        g, m = gaps(amp[1000], (st + 1, ln - 2))
        c.check(2900 <= ln * WIN_MS <= 3150 and 11000 <= m <= 13000 and not [x for x in g if x[1] * WIN_MS >= 30],
                "44.1 kHz device: PlaySound 1 kHz, %d ms, level %.0f, no dropouts" % (ln * WIN_MS, m))
    else:
        c.check(False, "44.1 kHz device: PlaySound 1 kHz")

if __name__ == "__main__":
    path = sys.argv[1]
    which = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == "--expect" else "boot1"
    c = Checker()
    (boot1 if which == "boot1" else boot2)(path, c)
    sys.exit(c.fail)
