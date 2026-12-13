# portals-audio: the Portals sound service

A small sound server that will replace PipeWire + WirePlumber +
pipewire-pulse on Portals. One C program, `portals-audiod` (about 5,000
lines, alsa-lib only), runs in the user's session:

- plays and records through ALSA: picks the output itself (USB headset >
  speakers/analog > HDMI with a monitor connected > S/PDIF), sees headphones
  and HDMI monitors come and go (ALSA jack controls), and USB devices being
  plugged in (inotify on `/dev/snd`; a new device becomes the default output,
  as on Windows) or pulled out (streams move to the next output);
- mixes all programs in float, resamples each to the device rate (windowed
  sinc, 32 taps, ~70 dB alias rejection), per-program and master volume and
  mute (PulseAudio's cubic curve, ramped so changes don't click);
- 30 ms device buffer by default (3 periods of 10 ms); closes the device 5 s
  after the last stream (no wakeups while idle); survives underruns, suspend
  and resume (reopens the device), and a device that can't open (a silent
  clock keeps programs running while it retries);
- speaks the **PulseAudio native protocol** on `$XDG_RUNTIME_DIR/pulse/native`,
  so `pactl`, `paplay`/`parecord`, Firefox, Wine (winepulse), mpv, plasma-pa
  and ALSA programs (through libasound2-plugins' pulse plugin) work unchanged;
- remembers the default devices and their volumes in
  `~/.local/state/portals-audio/state`.

`portals audio` (Python, `portals/lib/portals/audio/`) controls it over the
same protocol, and works with PipeWire too:

    portals audio status | devices | volume [N|+N|-N] | get-volume | mute [on|off|toggle]
    portals audio default DEVICE
    sudo portals audio use portals|pipewire

## Switching

The package installs the service switched off. `sudo portals audio use
portals` disables (and masks) pipewire-pulse and wireplumber and disables
pipewire for every user (`systemctl --global`), enables
`portals-audio.socket`, links `/etc/alsa/conf.d/99-portals-audio.conf` (ALSA's
default device becomes the pulse plugin) and switches the session of the
user running sudo right away. `sudo portals audio use pipewire` undoes all of
it. Removing the package while it is in use switches back to PipeWire.

## Settings

`/etc/portals/audio.conf` and `~/.config/portals/audio.conf`, `key = value`:

    latency-ms = 30        # device buffer
    periods = 3
    rate = 48000           # preferred device rate (the device may pick another)
    channels = 2
    idle-suspend-ms = 5000
    alsa-device =          # an ALSA PCM to use instead of scanning the cards
    realtime = no          # SCHED_FIFO (needs an rtprio limit)

The same names work as options (`portals-audiod --latency-ms 20`), plus
`--backend file --sink-file OUT.wav --source sine:440|IN.wav` for testing
without a sound card, `--backend null`, `--socket PATH` and `-v`.

## Code

    src/main.c         options, the poll loop
    src/server.c       the PulseAudio protocol: clients, commands, streams' flow control
    src/core.c         outputs, inputs, streams; mixing, recording, defaults, idle suspend, state file
    src/alsa_cards.c   finding cards, jacks, hotplug, mixer set-up
    src/device.c       ALSA, WAV file, sine and null devices
    src/dsp.c          volume curve, sample formats, channel remixing
    src/resample.c     the resampler
    src/tagstruct.c    the protocol's value encoding, property lists

One thread does everything; audio is handled first after each wakeup.
No shared memory: audio travels inline in the socket (libpulse falls back to
that by itself).

## Tests

    sh audio/test.sh            # build + all tests (no sound card needed)
    sh audio/build-deb.sh out   # the package, in a Debian 13 container

- `tests/test_units.c`: volume curves; tagstruct golden bytes, also compared
  with what libpulse's own encoder writes; sample formats; remixing; the
  resampler's gain, SNR, aliasing and image rejection; no drift.
- `tests/test_core.c`: flow control (requests, prebuffering, underflow,
  drain, cork, flush, overflow), mixing two streams with volumes and mutes,
  recording, the monitor and peak streams, defaults, the state file,
  suspend when idle.
- `portals/tests/audio/test_integration.py`: the daemon with the WAV backend
  and real clients: paplay (frequency and level of the result), two streams
  at once, pactl volume/mute/subscribe/sink-inputs, parecord from the test
  input and from the monitor, pacat with float and u8, aplay through the
  pulse plugin, mpv, a 20 ms libpulse-simple client (latency, no gaps), the
  ALSA output code (ALSA's file plugin), the Dummy Output without a card,
  idle CPU and memory.
- `tests/pulse_client.c` (run by the integration tests; needs libpulse-dev):
  libpulse used the way Firefox/cubeb, Wine, GStreamer and pavucontrol use
  it: corked start with ADJUST_LATENCY and interpolated timing (the stream
  clock must run in real time and stop when corked), begin_write, per-stream
  volume, set_buffer_attr, trigger, drain, a peak meter on the monitor,
  pa_stream_new_extended.
- `portals/tests/audio/test_audio.py`: the Python client and `portals audio`.

## Not yet

Bluetooth audio (with the Portals Bluetooth service), per-program volume
memory (module-stream-restore), the sample cache (event sounds are uploaded
by libcanberra: it falls back to streaming), PulseAudio modules (`pactl
load-module` fails: no null sinks, loopback, echo cancellation, equalizer,
network audio), surround output (stereo only), card profiles, latency
adjusted per stream, rtkit, shared-memory transport, PipeWire clients
(native PipeWire API, used for screen sharing).
