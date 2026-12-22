#!/usr/bin/env python3
"""analyze.py OUT.WAV --expect boot1|player [--log SERIAL] - checks what Portals
played through QEMU's HD Audio device into a WAV file (-audiodev wav), with
the Goertzel helpers of tests/audio/analyze.py (20 ms windows).

boot1 (STARTUP-MEDIA1.TXT):
  wasapi.exe  WASAPI event-driven, float32 48 kHz, 440 Hz at 0.5 (16383):
              about 2 s at full volume, then IAudioEndpointVolume scalar 0.5
              (about 8192) for 2 s more; no dropouts;
  then three programs at once: wotone (winmm, 1 kHz, 12000), dsplay
  (DirectSound, 660 Hz, 16000 at -6.02 dB = about 8000), wasplay (WASAPI
  polling, 44.1 kHz int16 converted, 2 kHz, 12000), about 3 s each,
  overlapping, no dropouts.
player (STARTUP-MEDIA2.TXT): the AVI's sound track (made by mkmedia.py) is a
  quiet 440 Hz tone with a 1 kHz beep of 100 ms at the start of every second
  (t = 1, 2, 3 ... s of the file). Checks the 440 Hz level and that the beeps
  come every 1000 ms (the sound was decoded and played without dropping or
  repeating data). With --log, the player's "SYNC" lines (the frame whose
  timecode it read back from the window, against the audio clock when it was
  shown) must agree within +-80 ms.
"""
import os, re, sys
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "audio"))
from analyze import analyse, tone_runs, gaps, median, load, Checker, WIN_MS   # tests/audio/analyze.py


def no_dropouts(path, segs, rate):
    """longest run of near-zero samples inside the segments (a sine is never near 0 for long)"""
    _, left, _ = load(path)
    n = rate * WIN_MS // 1000
    worst = 0
    for a, l in segs:
        run = 0
        for v in left[(a + 1) * n:(a + l - 1) * n]:
            run = run + 1 if -48 < v < 48 else 0
            worst = max(worst, run)
    return worst


def boot1(path, c):
    F = [440, 660, 1000, 2000]
    rate, nw, amp, ampr = analyse(path, F)
    ms = lambda w: w * WIN_MS
    print("   %s: %d Hz, %.1f s" % (path, rate, nw * WIN_MS / 1000))
    s440 = tone_runs(amp[440], 1500, 1000 // WIN_MS, merge_gap=1)
    c.check(len(s440) == 1, "WASAPI 440 Hz: one run %s" % [(ms(a), ms(b)) for a, b in s440])
    if s440:
        a, l = max(s440, key=lambda s: s[1])
        c.check(3900 <= ms(l) <= 4150, "WASAPI 440 Hz lasts about 4 s (%d ms)" % ms(l))
        w1 = amp[440][a + 300 // WIN_MS:a + 1700 // WIN_MS]
        w2 = amp[440][a + 2400 // WIN_MS:a + l - 300 // WIN_MS]
        m1, m2 = median(w1), median(w2)
        c.check(15500 <= m1 <= 17200, "WASAPI float32 level at full volume: %.0f (0.5 of full scale = 16383)" % m1)
        r = m2 / m1 if m1 else 0
        c.check(0.47 <= r <= 0.53, "IAudioEndpointVolume scalar 0.5 halves the amplitude: %.0f -> %.0f (x%.3f)" % (m1, m2, r))
        g, _ = gaps(amp[440], (a + 1, l - 2), 0.3)
        c.check(not [x for x in g if ms(x[1]) >= 30], "no dropouts in the event-driven WASAPI stream (%d dips)" % len(g))
        worst = no_dropouts(path, [(a, l)], rate)
        c.check(worst * 1000 < 2 * rate, "no silent gaps in the WASAPI stream (longest near-zero run %d samples)" % worst)
        mr = median(ampr[440][a + 300 // WIN_MS:a + 1700 // WIN_MS])
        c.check(abs(mr - m1) < 0.05 * m1, "both channels (L %.0f, R %.0f)" % (m1, mr))
    runs = {}
    for f, name, lo, hi in ((1000, "winmm 1 kHz", 11000, 13000), (660, "DirectSound 660 Hz at -6.02 dB", 7400, 8600),
                            (2000, "WASAPI polling 2 kHz (44.1 kHz int16)", 11000, 13000)):
        s = tone_runs(amp[f], 1500, 1000 // WIN_MS, merge_gap=1)
        c.check(len(s) == 1, "%s: one run %s" % (name, [(ms(a), ms(b)) for a, b in s]))
        if not s:
            continue
        a, l = max(s, key=lambda x: x[1])
        runs[f] = (a, l)
        g, m = gaps(amp[f], (a + 1, l - 2))
        c.check(2850 <= ms(l) <= 3250, "%s lasts about 3 s (%d ms)" % (name, ms(l)))
        c.check(lo <= m <= hi, "%s level %.0f" % (name, m))
        c.check(not [x for x in g if ms(x[1]) >= 30], "%s: no dropouts" % name)
    if len(runs) == 3:
        both = sum(1 for i in range(nw) if all(a <= i < a + l for a, l in runs.values()))
        c.check(ms(both) >= 2000, "winmm, DirectSound and WASAPI play at the same time (mixed) for %d ms" % ms(both))


def player(path, c, log):
    F = [440, 1000]
    rate, nw, amp, _ = analyse(path, F)
    ms = lambda w: w * WIN_MS
    print("   %s: %d Hz, %.1f s" % (path, rate, nw * WIN_MS / 1000))
    s440 = tone_runs(amp[440], 1000, 1000 // WIN_MS, merge_gap=8)
    c.check(len(s440) >= 1, "player: the AVI's 440 Hz sound track is heard %s" % [(ms(a), ms(b)) for a, b in s440])
    if s440:
        a, l = max(s440, key=lambda s: s[1])
        m = median(amp[440][a:a + l])
        c.check(5000 <= m <= 7000, "player: 440 Hz level %.0f (the MP3 has 6000)" % m)
    # beeps: 1 kHz for 100 ms at every whole second of the file
    beeps = tone_runs(amp[1000], 3000, 3)
    starts = [a * WIN_MS for a, _ in beeps]
    c.check(len(beeps) >= 3, "player: 1 kHz beeps at %s ms" % starts)
    if len(beeps) >= 3:
        d = [b - a for a, b in zip(starts, starts[1:])]
        c.check(all(abs(x - 1000) <= 40 for x in d), "player: beeps 1000 ms apart (%s): no audio dropped or repeated" % d)
        c.check(all(60 <= l * WIN_MS <= 140 for _, l in beeps), "player: beeps last 100 ms (%s)" % [l * WIN_MS for _, l in beeps])
    if log:
        txt = open(log, errors="replace").read()
        rows = [(int(a), int(b), int(c_)) for a, b, c_ in re.findall(r"SYNC frame=(\d+) pts=(-?\d+) audio=(-?\d+)", txt)]
        c.check(len(rows) >= 20, "player: %d frames shown with a timecode read back from the window" % len(rows))
        if rows:
            off = [p - a for _, p, a in rows]
            worst = max(off, key=abs)
            c.check(abs(worst) <= 80, "player: A/V sync, video - audio clock within +-80 ms (mean %+.1f, worst %+d ms over %d frames)"
                    % (sum(off) / len(off), worst, len(rows)))
            bad = [f for f, p, _ in rows if abs(p - f * 1000 // 15) > 1]
            c.check(not bad, "player: the timecode drawn in each frame matches the frame's presentation time")


if __name__ == "__main__":
    path = sys.argv[1]
    which = sys.argv[sys.argv.index("--expect") + 1] if "--expect" in sys.argv else "boot1"
    log = sys.argv[sys.argv.index("--log") + 1] if "--log" in sys.argv else None
    c = Checker()
    (boot1 if which == "boot1" else lambda p, cc: player(p, cc, log))(path, c)
    sys.exit(c.fail)
