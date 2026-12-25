# WASAPI, MMDevAPI and DirectSound (sound + media milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

```
program ── WASAPI (IAudioClient ...)      DirectSound (IDirectSoundBuffer)      winmm (waveOut)
   │       win32/mmdevapi/user              win32/dsound/user                    win32/winmm/user
   │  all of them: kernel mixer streams through system calls 0x1C00.. (win32/winmm/wave_abi.h)
   ▼
drivers/audio/mixer.c: every stream ─ decode ─ resample ─ volume ─ Σ ─ clip ─▶ HD Audio DMA ring
```

All three APIs are user-mode code inside `portals.dll` and use the same kernel
streams, so they mix with each other and with every other program. The COM
classes are **built in**: `CLSID_MMDeviceEnumerator`, `CLSID_DirectSound(8)`
need no registry entries (`BUILTIN_CLASS_PROVIDER` in `win32/ole32/com.h`).

| File | What it is |
| --- | --- |
| `media.h` | Shared by mmdevapi, dsound and mf: kernel32 by name, WAVEFORMATEX(TENSIBLE), PROPVARIANT, dB maths without libm |
| `user/mmdevapi.c` | mmdevapi.dll (+ avrt.dll): IMMDeviceEnumerator, IMMDevice, IMMEndpoint, IPropertyStore, IAudioClient/2/3, IAudioRenderClient, IAudioCaptureClient, IAudioClock, ISimpleAudioVolume, IAudioStreamVolume, IAudioSessionControl, IAudioEndpointVolume |
| `../dsound/user/dsound.c` | dsound.dll: DirectSoundCreate(8), enumeration, IDirectSound8, IDirectSoundBuffer8, IDirectSoundNotify, IDirectSound3DBuffer/Listener |

## MMDevAPI / WASAPI

* **Endpoints**: one render endpoint `Speakers (<card>)` and, when the card can
  record, one capture endpoint `Microphone (<card>)`; stable ids
  (`{0.0.0.00000000}.{...}`), `PKEY_Device_FriendlyName`, `DeviceDesc`,
  `DeviceInterface_FriendlyName`, `AudioEngine_DeviceFormat`, form factor.
  Without a sound card (null output) there are no endpoints:
  `GetDefaultAudioEndpoint` answers `E_NOTFOUND` like Windows.
  `RegisterEndpointNotificationCallback` keeps the callback (there is no
  hot-plug of sound cards yet, so it is never called).
* **IAudioClient (shared mode)**: mix format `WAVEFORMATEXTENSIBLE` float32
  stereo at the device rate (48 kHz; 44.1 kHz after `sound rate 44100`).
  Formats at the mix rate and channel count are taken as they are (any of
  8/16/24/32-bit PCM, float); other rates and channel counts need
  `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM` (the kernel mixer resamples), as on
  Windows; `IsFormatSupported` answers `S_FALSE` + the mix format.
  **Exclusive mode: `AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED`** (Initialize and
  IsFormatSupported). Loopback capture: not yet.
  Event-driven (`AUDCLNT_STREAMFLAGS_EVENTCALLBACK` + `SetEventHandle`: the
  kernel mixer sets the program's event itself whenever it took data from the
  stream, i.e. once per device period of 1024 frames / 21.3 ms) or polling
  (`GetCurrentPadding` = frames the mixer has not taken yet). `GetBufferSize`
  is at least 4 device periods (85 ms) so that a late wake-up under emulation
  does not run the stream dry; `GetStreamLatency` reports the mixer's ~150 ms.
  `Start/Stop/Reset`, the usual errors (`NOT_INITIALIZED`, `ALREADY_INITIALIZED`,
  `NOT_STOPPED`, `EVENTHANDLE_NOT_SET/EXPECTED`, `BUFFER_TOO_LARGE`,
  `OUT_OF_ORDER`, `WRONG_ENDPOINT_TYPE`...). IAudioClient2 (`IsOffloadCapable`,
  `SetClientProperties`, `GetBufferSizeLimits`), IAudioClient3
  (`GetSharedModeEnginePeriod`, `GetCurrentSharedModeEnginePeriod`,
  `InitializeSharedAudioStream`).
* **Render / capture**: `IAudioRenderClient::GetBuffer` hands out memory in the
  process, `ReleaseBuffer` (also `AUDCLNT_BUFFERFLAGS_SILENT`) copies it into
  the kernel stream. `IAudioCaptureClient` delivers packets of up to one period
  with continuous device positions, `DATA_DISCONTINUITY` after an overflow.
* **IAudioClock**: the position the sound card has played (DMA position), in
  bytes; frequency = the stream's bytes per second. A/V sync uses it.
* **Volumes**: `ISimpleAudioVolume` / `IAudioStreamVolume` set the stream's
  left/right gain; `IAudioEndpointVolume` is the mixer's master volume and mute
  (system-wide, like the shell's `sound vol`): scalar = amplitude (0.5 halves
  it), level in dB (-96..0), steps, channel volumes, notifications kept.
* `avrt.dll`: `AvSetMmThreadCharacteristics` & co. give the thread the
  time-critical priority.
* Not yet: `ActivateAudioInterfaceAsync` (UWP-style activation, `E_NOTIMPL`),
  loopback capture, `IAudioSessionManager2`, spatial audio, more than two
  channels in the mixer (extra channels are dropped), exclusive mode.

## DirectSound

* `DirectSoundCreate(8)`, `DirectSoundEnumerateA/W` ("Primary Sound Driver" +
  the card), `GetDeviceID`, `CoCreateInstance(CLSID_DirectSound(8))` +
  `Initialize`; dsound.dll's ordinals (programs linked with Microsoft's
  dsound.lib import `DirectSoundCreate` as ordinal 1).
* **Secondary buffers** stay in the program's memory: `Play` opens a kernel
  stream in the buffer's format; a feeder thread per IDirectSound object
  (time-critical priority, woken by the mixer's event) copies the buffer into
  the stream about 80 ms ahead of what the mixer has taken. Play cursor = the
  mixer's read position, write cursor = how far the feeder has copied (the data
  in between is committed, as on Windows). `Lock/Unlock` (two pointers around
  the wrap, `DSBLOCK_FROMWRITECURSOR`, `ENTIREBUFFER`), `Play` (`DSBPLAY_LOOPING`),
  `Stop`, `SetCurrentPosition`, `GetStatus`, buffers played once end by
  themselves, `SetVolume/SetPan` (hundredths of a dB -> stream gains),
  `SetFrequency` (the stream's rate changes in place, `SNDCTL_SETRATE`),
  `DuplicateSoundBuffer`, `IDirectSoundNotify` (offsets and `DSBPN_OFFSETSTOP`),
  the `DSBCAPS_CTRL*` checks (`DSERR_CONTROLUNAVAIL`). Stopped buffers use no
  kernel stream, so hundreds of sound effects are fine.
* **Primary buffer**: `SetFormat` (needs `DSSCL_PRIORITY`), `GetFormat`,
  `SetVolume` (scales every buffer), a running cursor; writing to it
  (`DSSCL_WRITEPRIMARY`) is not offered.
* **3D**: `IDirectSound3DBuffer` and `IDirectSound3DListener` keep and return
  their parameters, but the sound is not positioned yet.
* Not yet: DirectSoundCapture (`DSERR_NODRIVER`; use waveIn or WASAPI),
  effects (`SetFX`), DirectSoundFullDuplex, hardware buffers.

## Kernel side

Two stream controls were added to `win32/winmm/wave_abi.h` /
`win32/winmm/kernel/wave_sys.c`, backed by `drivers/audio/mixer.c`:
`SNDCTL_SETEVENT` (a program's event, referenced by the stream, set by the
mixer after it took data / captured: `audio_stream_set_event`) and
`SNDCTL_SETRATE` (`audio_stream_set_rate`). Float32 streams were already
supported by the mixer.

## Tests

`tests/media/run.sh` (in `test.sh`'s extra tests), boot 1 (intel-hda +
hda-duplex into `-audiodev wav`, measured by `tests/media/analyze.py`):
`wasapi.exe` (MMDevAPI, formats, exclusive refused, AUTOCONVERTPCM,
IAudioClient3, event-driven 440 Hz float32 for 4 s: level 16383, endpoint
volume 0.5 halves it exactly, no dropouts, IAudioClock reaches the written
position), then `wotone` (winmm 1 kHz), `dsplay` (DirectSound 660 Hz at -6.02 dB,
notifications, cursors, Lock across the wrap, a buffer played once, 3D) and
`wasplay` (WASAPI polling, 44.1 kHz int16 converted) at the same time: all
three heard together for ~3 s at their levels without dropouts. Boot 3:
`wascap` (event-driven capture from hda-duplex with `-audiodev none`: 48 kHz,
continuous positions; the wav backend cannot record).

## Next

XAudio2 (on these streams), DirectSoundCapture, loopback capture, the
mixer in float with more channels, HDMI audio. (USB devices arrive and go: every
endpoint is listed, `IMMNotificationClient` is called, a stream opened on a device
that is gone returns `AUDCLNT_E_DEVICE_INVALIDATED`, default streams move along.)
