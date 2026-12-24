# XAudio2, X3DAudio and XInput

> [!WARNING]
> Early development. Test it in a virtual machine only.

The sound interfaces of games, inside `portals.dll`, on the kernel mixer
WASAPI and DirectSound use (`win32/winmm/wave_abi.h`).

| File | What it is |
| --- | --- |
| `user/xaudio2.c` | `xaudio2_9.dll`, `xaudio2_9redist.dll`, `xaudio2_8.dll` (`XAudio2Create`), and XAudio2 2.4-2.7 through `CoCreateInstance` (`IXAudio2` with `GetDeviceCount` / `GetDeviceDetails` / `Initialize`) |
| `user/fx.c` | `CreateAudioVolumeMeter`, `CreateAudioReverb` (and the 2.7 classes) as XAPOs |
| `user/x3d.c` | `X3DAudioInitialize` / `X3DAudioCalculate`, also as `x3daudio1_5` ... `1_7.dll` |
| `../xinput/user/xinput.c` | `xinput1_1` ... `1_4.dll`, `xinput9_1_0.dll` |

## XAudio2

* Source voices: PCM 8/16/24/32-bit, float and Microsoft ADPCM, 1-8 channels,
  up to 64 queued buffers with play and loop regions, loop counts and
  `ExitLoop`, `XAUDIO2_END_OF_STREAM`, `Discontinuity`, `FlushSourceBuffers`,
  `GetState`, `SetFrequencyRatio`, `SetSourceSampleRate`; all voice callbacks.
* Submix voices with processing stages and their own sample rate; one
  mastering voice (an engine without one plays nothing; without a sound card
  `CreateMasteringVoice` answers 0x80070490, as Windows does).
* Volumes, channel volumes, output matrices (ramped over 10 ms), filters on
  voices and sends (state-variable low/band/high-pass and notch, one-pole),
  operation sets, `StartEngine` / `StopEngine`, engine callbacks,
  `GetPerformanceData`.
* Effect chains: any XAPO with float data. The reverb is a simple one of our own
  with the decay time, gains, delays and wet/dry mix of its parameters.
* The engine works in quanta of 10 ms on its own thread, about 50 ms ahead of
  the sound card. Callbacks run without the engine's data lock, so they may call
  any method; `DestroyVoice`, `StopEngine` and `UnregisterForCallbacks` wait for
  the pass that is running.
* Not there: xWMA and XMA sources (`AUDCLNT_E_UNSUPPORTED_FORMAT`), XAPOFX
  (`CreateFX`), XAudio2 2.0-2.3 (other interface layouts), more than one device.

## X3DAudio

Matrix (constant-power panning over mono to 7.1 layouts, inner radius,
multi-channel emitters, LFE, distance curves, cones), delays, low-pass and
reverb levels, Doppler factor, angle and distance.

## XInput

Portals has no driver for game controllers yet: every slot answers
`ERROR_DEVICE_NOT_CONNECTED` (`ERROR_BAD_ARGUMENTS` for slots over 3), also by
ordinal (`XInputGetStateEx` is number 100), so games start and go on with
keyboard and mouse.

## Tests

`tests/audio/run.sh` boot 4: `xa2.exe` plays eight segments that `analyze.py
--expect xaudio2` measures in the recorded WAV (frequency, level, length,
dips), and checks callbacks, loop counts, positions, the volume meter, error
codes, `X3DAudioCalculate` and XInput itself. The reverb's sound is not tested.
