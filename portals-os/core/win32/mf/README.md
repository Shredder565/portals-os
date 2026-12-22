# Media Foundation subset and our own decoders (sound + media milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

Enough of Media Foundation for a simple player, inside `portals.dll`, with
decoders written for Portals (no third-party code). The formats are chosen to
be realistic to implement ourselves: PCM WAV, **MP3** (MPEG-1/2/2.5 Layer III;
the patents have expired) and **Motion JPEG in AVI** (baseline JPEG).

| File | What it is |
| --- | --- |
| `user/codec.h` | The decoders' interface; they use nothing of Portals (`-DMF_HOST` builds them on the host) |
| `user/mp3dec.c`, `mp3tab.h` | MP3 decoder: side info, bit reservoir, MPEG-1 and LSF scale factors, Huffman (ISO 11172-3 tables), requantisation, mid/side and intensity stereo, short/mixed blocks, alias reduction, IMDCT, polyphase synthesis |
| `user/jpegdec.c`, `jpegtab.h` | Baseline JPEG (SOF0/SOF1): any sampling up to 4x4, restart markers, Motion JPEG frames without DHT (the standard tables), integer IDCT, libjpeg-style "fancy" chroma upsampling, YCbCr/grey/Adobe RGB -> BGRX |
| `user/riff.c` | AVI (headers, stream formats, chunks found by walking `movi`, `rec ` lists and OpenDML `AVIX` parts) and WAV parsers |
| `user/mfplat.c` | mfplat.dll: `MFStartup/MFShutdown`, `IMFAttributes`, `IMFMediaType`, `IMFSample`, `IMFMediaBuffer`, `MFCreate*`, `MFInitMediaTypeFromWaveFormatEx`, `MFCreateWaveFormatExFromMFMediaType`, `MFGetSystemTime`, `MFFrameRateToAverageTimePerFrame` |
| `user/srcreader.c` | mfreadwrite.dll: `MFCreateSourceReaderFromURL` and `IMFSourceReader` |

## The source reader

* `MFCreateSourceReaderFromURL` with a path or a `file:///` URL (synchronous
  mode; `MF_SOURCE_READER_ASYNC_CALLBACK` answers `E_NOTIMPL`). Containers are
  recognised by content: AVI, WAV, MP3 (ID3v2 skipped, Xing/Info frame count
  for the duration). Other containers (MP4, MKV, ASF):
  `MF_E_UNSUPPORTED_BYTESTREAM_TYPE`.
* Streams in file order, the first audio and first video selected;
  `MF_SOURCE_READER_FIRST_AUDIO/VIDEO_STREAM`, `ANY_STREAM` (the stream with
  the earliest next timestamp), `Get/SetStreamSelection`.
* `GetNativeMediaType` (MP3, PCM/float, MJPG or the AVI's FourCC),
  `SetCurrentMediaType` with a partial type: audio -> `MFAudioFormat_PCM`
  (16-bit) or `MFAudioFormat_Float` at the native rate and channels (like
  Windows' MP3 decoder, no resampling: WASAPI's AUTOCONVERTPCM does that);
  video -> `MFVideoFormat_RGB32` / `ARGB32`, top-down,
  `MF_MT_DEFAULT_STRIDE` = width * 4, no scaling. `GetCurrentMediaType`
  returns the full type.
* `ReadSample`: audio in samples of about 0.1 s, one video frame per sample,
  presentation times and durations in 100 ns from the stream clocks (AVI
  rate/scale, audio sample count); `MF_SOURCE_READERF_ENDOFSTREAM`. Empty AVI
  video chunks repeat the previous frame.
* `SetCurrentPosition` (`VT_I8`, 100 ns), `GetPresentationAttribute`
  (`MF_PD_DURATION`, `MF_PD_MIME_TYPE`), `Flush`.

**Not decoded: H.264, HEVC, AV1, VP9** (and MPEG-4 Part 2, WMV). These
decoders are large (H.264 alone is tens of thousands of lines with CABAC,
motion compensation, deblocking, many profiles) and on real machines belong on
the GPU's fixed-function video engine (DXVA / D3D11 video decode, VA-API-like
interfaces of the display drivers), which Portals' display drivers do not
offer yet. Such a stream keeps its native type (compressed samples can still be
read); asking for RGB32 answers `MF_E_TOPO_CODEC_NOT_FOUND` with a `[mf]` log
line. DRM (PlayReady) is not planned.

Not yet: byte streams (`MFCreateSourceReaderFromByteStream`), the media session /
topologies / `IMFMediaEngine`, the sink writer and encoders, MFTs
(`MFTEnumEx`), `IMF2DBuffer`, Video for Windows (`AVIFile*`, `MCIWnd`) and
DirectShow.

## Tests

* `tests/media/run-host.sh` (host, `-DMF_HOST`): the MP3 decoder against
  ffmpeg's decode of files made with libmp3lame at 44.1/48/32/22.05/24/11.025/
  8 kHz, mono/stereo/joint stereo, CBR/VBR, transients (short blocks): every one
  within 1 LSB (SNR 90-104 dB); the JPEG decoder against Pillow (4:2:0, 4:2:2,
  4:4:4, grey, restart markers, a frame without DHT): within 2-3 levels;
  progressive JPEG refused. Intensity stereo and mixed blocks are decoded but not
  covered (LAME never writes them). The AVI parser against ffprobe, its frames against
  Pillow (with the timecodes) and its MP3 track against ffmpeg.
* `tests/media/run.sh` boot 2: `mplay.exe` plays a 5 s 320x240 15 fps Motion JPEG
  + MP3 AVI made by `mkmedia.py` in a window (DIB section) with the sound through
  WASAPI, frames timed by `IAudioClock`. Checked: the frames' timecodes read
  back from the window and from five screendumps (the screen shows the frame
  just presented), the screenshot `player.png`, the 440 Hz track's level and
  the 1 kHz beeps exactly 1000 ms apart in the recorded WAV, and A/V sync
  (video presentation time - audio clock) within +-80 ms (measured: about
  -1 ms on average, worst about -20 ms).
