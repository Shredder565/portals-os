# Sound in Portals Core (milestone 1)

```
program ── waveOut / waveIn / PlaySound / Beep / MessageBeep
   │  winmm.dll (core/win32/winmm/user/winmm.c, in portals.dll)
   │  system calls 0x1C00..0x1C08 (core/win32/winmm/wave_abi.h)
   ▼
wave_sys.c (core/win32/winmm/kernel): streams as handles of the process
   ▼
mixer.c: every stream ─ decode ─ resample ─ volume ─ Σ int32 ─ clip ─▶ DMA ring
   ▼                                                     (48 or 44.1 kHz, s16 stereo)
hda.c + hda_codec.c: Intel High Definition Audio controller and codec
```

| File | What it does |
| --- | --- |
| `audio.h` | The interface between these parts (and for host tests with `-DAUDIO_HOST`) |
| `dsp.c` | Format decode/encode (8/16/24/32-bit, float, mono/stereo), linear-interpolating resampler (32.32 phase), mixing with gain, clipping, sine |
| `hda_codec.c` | Codec widget graph (AFG, DAC/ADC, pins, mixers, selectors, amps, default configs), output/input path choice, EAPD, jack sense, GPIO, power states, format words |
| `hda.c` | The controller: reset, CORB/RIRB (fallback: immediate command registers), stream descriptors with BDL, IOC interrupts (MSI or INTx), LPIB + DMA position buffer |
| `mixer.c` | Kernel mixer thread (priority 15), stream buffers, positions, capture distribution, tones, null output, shell `sound` |

## What works

- **HDA controllers** (PCI class 04:03): QEMU `intel-hda` / `ich9-intel-hda` with `hda-duplex`, `hda-output`, `hda-micro` are tested;
  the code follows the spec and Linux's order of operations for real chips (ICH6+, PCH, AMD, VIA).
- **Playback** through one output stream descriptor: 8 periods of 1024 frames (32 KB ring), an interrupt per period,
  about 150 ms ahead of the DMA position. All output pins the codec wires as line out / speaker / headphone
  play the same stream (each through its own DAC where possible); headphones plugged in switch the speakers off
  (jack sense, polled every 0.5 s).
- **Capture** through the first input stream descriptor from the best input pin (mic jack, internal mic, line in, aux, CD).
- **Mixer**: any number of streams from any number of programs, any rate from 1 to 192 kHz, per-stream left/right
  volume, master volume and mute, int32 accumulation and one final clip. Device rate 48 kHz (or 44.1 kHz:
  `sound rate 44100`). The card stops 3 s after the last sound and the codec goes to D3.
- **Positions**: a stream's "played" position comes from the DMA position (LPIB) through a history of
  (device frame, stream bytes) per mixed chunk, so `WOM_DONE` arrives when a buffer has been played, not when it was copied.
- **winmm.dll**: `waveOut*` (Open/Close/Prepare/Unprepare/Write/Reset/Pause/Restart/BreakLoop/GetPosition/
  Get/SetVolume (a handle: that stream; a device id: the program's own volume, as on Vista+)/GetDevCaps/GetNumDevs/GetID/GetErrorText, loops), callbacks `CALLBACK_FUNCTION`, `_EVENT`, `_WINDOW`
  and `_THREAD` (posted with PostThreadMessageW, which Portals' user32 still delivers to the poster's own thread)
  with `WOM_OPEN/DONE/CLOSE` in order, `waveIn*` with `WIM_DATA`, `PlaySoundA/W`
  (`SND_FILENAME`, `SND_MEMORY`, `SND_ALIAS`/`SND_ALIAS_ID` system sounds as tones, `SND_ASYNC`, `SND_SYNC`, `SND_LOOP`,
  `SND_NOSTOP`, `SND_NODEFAULT`, `SND_PURGE`), `sndPlaySoundA/W`, the multimedia timer (`timeGetTime`, `timeSetEvent`,
  `timeKillEvent`, `timeBeginPeriod`...), "no device" answers for MIDI, mixer, aux, joystick and MCI.
  `Beep` (kernel32, synchronous) and `MessageBeep` (user32, asynchronous, a tone per icon type) go to the mixer.
- **Shell**: `sound` (devices, streams, positions, xruns), `sound widgets` (the codec graph and chosen paths),
  `sound test [Hz [ms]]`, `sound vol [0-100]`, `sound mute|unmute`, `sound rate 44100|48000`, `sound gpio MASK`,
  `sound dump` (the parse's verb log; tests/audio uses it as a fixture format).
- Without a sound card a null output keeps time, so programs that play sounds still run; `waveOutGetNumDevs` is 0.

## Real hardware: what to expect

Not yet tried on physical machines. Known realities and what we do about them:

- **EAPD**: many Realtek (ALC2xx/ALC8xx) laptops have an external amplifier that stays powered down until the
  pin's EAPD bit is set. We set it on every output pin that has it.
- **GPIO amplifiers**: some machines (HP, Apple/Cirrus, some Acer/Dell) switch the speaker amp or mute LED with an
  AFG GPIO. There is no model table yet; `sound gpio 1` (or 2, 3, ...) drives GPIOs high by hand. Linux's
  `patch_realtek.c`/`patch_cirrus.c` fixup tables are the reference for a future quirk table keyed by codec vendor id
  and subsystem id (both shown by `sound widgets`).
- **Pin configs**: the BIOS's configuration defaults are sometimes wrong (a headphone marked "not connected",
  speakers as line out). We trust them, with a fallback to every output-capable pin when none is configured.
- **Realtek coefficients**: processing widget 0x20 holds vendor coefficients some models need (headset mic
  modes, depop); not touched.
- **No-snoop DMA**: some chipsets (Intel SCH/Atom, AMD with certain settings) do not snoop HDA DMA; every buffer
  the CPU writes for the controller is flushed with `clflush`, and captured data is flushed before reading.
- **Position**: some controllers report LPIB late or early (Linux has `position_fix`); we use LPIB and also
  enable the DMA position buffer (shown by `sound`) so switching is a one-line change.
- **HDMI/DisplayPort audio**: codecs with only digital pins (Intel display audio, NVIDIA/AMD GPU HDA functions)
  are found and skipped ("no codec with an analog output"). HDMI needs ELD parsing and pin/converter channel mapping.
- **Unsolicited responses** (jack events) are not used: jack sense is polled.

## Not yet / next

- **WASAPI / MMDevAPI (milestone 2)** needs COM (being built next): `IMMDeviceEnumerator` / `IMMDevice`
  (one render and one capture endpoint, the device names of `snd_info`), `IAudioClient` in shared mode (mix format
  48 kHz float stereo; `GetDevicePeriod`; event-driven mode signalled from the mixer's period), `IAudioRenderClient`
  / `IAudioCaptureClient` (a ring buffer shared with the kernel stream instead of copying through `SNDSYS_WRITE`),
  `IAudioClock` (the "played" position), `ISimpleAudioVolume` (`SNDCTL_SETVOL`), `IAudioEndpointVolume` (master).
  DirectSound (`dsound.dll`) and XAudio2 then sit on top of the same streams.
- A better resampler (windowed sinc / polyphase; linear interpolation loses 0.7% at 1 kHz from 22 kHz and aliases
  above), float mixing, more than two channels, exclusive mode.
- USB Audio Class (needs isochronous transfers in drivers/usb), HDMI audio, AC'97 for old VMs (VirtualBox
  offers it too), Intel SST/SOF DSPs on newer laptops (those need firmware).
- `PlaySound(SND_RESOURCE)` (needs FindResource), the registry's sound scheme for system sounds.

## Tests

- `tests/audio/run-host.sh`: host unit tests (dsp maths, resampler accuracy and chunking, codec models of a
  Realtek-style laptop and a desktop with surround jacks, verb dumps captured from QEMU's three codecs).
- `tests/audio/run.sh` (part of `test.sh`'s extra tests): three QEMU boots; the sound card's output is recorded
  with `-audiodev wav` and measured on the host by `tests/audio/analyze.py` (Goertzel per 20 ms window: both
  programs' tones present and mixed, levels, waveOutSetVolume halving the amplitude, durations, no dropouts).
  Capture runs against `-audiodev none` (silence in real time), since the wav backend cannot record.
