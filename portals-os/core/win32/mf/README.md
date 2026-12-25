# Media Foundation subset and our own decoders (sound + media milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

Enough of Media Foundation for a simple player, inside `portals.dll`, with
decoders written for Portals (no third-party code). The formats are chosen to
be realistic to implement ourselves: PCM WAV, **MP3** (MPEG-1/2/2.5 Layer III;
the patents have expired) and **Motion JPEG in AVI** (JPEG, baseline or progressive), and ordinary **MP4/MOV files with
H.264 video and AAC-LC sound**.

H.264 and AAC are covered by patents in some countries, for which licences may
be needed to distribute a decoder. `PORTALS_H264=0 ./build.sh` leaves both
decoders out (MP4 files then open, but their streams stay compressed).

| File | What it is |
| --- | --- |
| `user/codec.h` | The decoders' interface; they use nothing of Portals (`-DMF_HOST` builds them on the host) |
| `user/mp3dec.c`, `mp3tab.h` | MP3 decoder: side info, bit reservoir, MPEG-1 and LSF scale factors, Huffman (ISO 11172-3 tables), requantisation, mid/side and intensity stereo, short/mixed blocks, alias reduction, IMDCT, polyphase synthesis |
| `user/jpegdec.c`, `jpegtab.h` | Baseline JPEG (SOF0/SOF1): any sampling up to 4x4, restart markers, Motion JPEG frames without DHT (the standard tables), integer IDCT, libjpeg-style "fancy" chroma upsampling, YCbCr/grey/Adobe RGB -> BGRX |
| `user/h264dec.c`, `h264mb.c`, `h264dsp.c`, `h264int.h`, `h264tab.h` | H.264: headers, picture buffer and output; macroblocks (CAVLC, CABAC, vectors); transforms, prediction, deblocking (SSE2) |
| `user/aacdec.c`, `aactab.h` | AAC-LC decoder |
| `user/mp4.c` | MP4 / MOV / M4A demuxer |
| `user/yuv.c` | YUV 4:2:0 -> BGRX, BT.601/709, limited/full range (SSE2) |
| `user/riff.c` | AVI (headers, stream formats, chunks found by walking `movi`, `rec ` lists and OpenDML `AVIX` parts) and WAV parsers |
| `user/mfplat.c` | mfplat.dll: `MFStartup/MFShutdown`, `IMFAttributes`, `IMFMediaType`, `IMFSample`, `IMFMediaBuffer`, `MFCreate*`, `MFInitMediaTypeFromWaveFormatEx`, `MFCreateWaveFormatExFromMFMediaType`, `MFGetSystemTime`, `MFFrameRateToAverageTimePerFrame` |
| `user/srcreader.c` | mfreadwrite.dll: `MFCreateSourceReaderFromURL` and `IMFSourceReader` |

## The source reader

* `MFCreateSourceReaderFromURL` with a path or a `file:///` URL (synchronous
  mode; `MF_SOURCE_READER_ASYNC_CALLBACK` answers `E_NOTIMPL`). Containers are
  recognised by content: MP4/MOV, AVI, WAV, MP3 (ID3v2 skipped, Xing/Info frame count
  for the duration). Other containers (MKV, ASF):
  `MF_E_UNSUPPORTED_BYTESTREAM_TYPE`.
* Streams in file order, the first audio and first video selected;
  `MF_SOURCE_READER_FIRST_AUDIO/VIDEO_STREAM`, `ANY_STREAM` (the stream with
  the earliest next timestamp), `Get/SetStreamSelection`.
* `GetNativeMediaType` (H264 with `MF_MT_MPEG_SEQUENCE_HEADER`, AAC with
  `MF_MT_USER_DATA`, MP3, PCM/float, MJPG or the file's FourCC),
  `SetCurrentMediaType` with a partial type: audio -> `MFAudioFormat_PCM`
  (16-bit) or `MFAudioFormat_Float` at the native rate and channels (like
  Windows' MP3 decoder, no resampling: WASAPI's AUTOCONVERTPCM does that);
  video -> `MFVideoFormat_RGB32` / `ARGB32`, top-down,
  `MF_MT_DEFAULT_STRIDE` = width * 4, or `MFVideoFormat_NV12` (H.264 only), no
  scaling. H.264 left in its native type comes as Annex B, the parameter sets
  in front of key frames. `GetCurrentMediaType`
  returns the full type.
* `ReadSample`: audio in samples of about 0.1 s, one video frame per sample,
  presentation times and durations in 100 ns from the stream clocks (AVI
  rate/scale, audio sample count); `MF_SOURCE_READERF_ENDOFSTREAM`. Empty AVI
  video chunks repeat the previous frame.
* `SetCurrentPosition` (`VT_I8`, 100 ns; H.264 video goes on from the key frame
  at or before that time, sound exactly there), `GetPresentationAttribute`
  (`MF_PD_DURATION`, `MF_PD_MIME_TYPE`), `Flush`.

**Not decoded: HEVC, AV1, VP9** (and MPEG-4 Part 2, WMV). Such a stream keeps
its native type (compressed samples can still be read); asking for RGB32
answers `MF_E_TOPO_CODEC_NOT_FOUND` with a `[mf]` log line. DRM (PlayReady) is
not planned. Everything is decoded on the CPU: Portals' display drivers do not
offer a video engine (DXVA) yet.

## H.264, AAC and MP4

* **H.264**: Constrained Baseline, Main and High profile, 8-bit 4:2:0 (and
  High's 4:0:0), progressive: I/P/B slices, CAVLC and CABAC, 4x4 and 8x8
  transform with scaling matrices, all intra modes, I_PCM, quarter-sample
  motion compensation, explicit and implicit weighted prediction, spatial and
  temporal direct mode, up to 16 reference frames, list modification, all
  marking operations (short and long-term), the three picture order count
  types, frame_num gaps, several slices per picture, deblocking, cropping,
  output in presentation order (`num_reorder_frames` or the level's buffer
  size). With two CPUs a second thread filters one macroblock row behind.
  1280x720 at 5 Mbit/s: about 140 pictures/s on one 2020s server core.
* Refused with `MF_E_TOPO_CODEC_NOT_FOUND` when a format is asked for (or
  `MF_E_INVALID_STREAM_DATA` from `ReadSample` if it only shows up later):
  interlaced (field pictures, MBAFF), more than 8 bits, 4:2:2 / 4:4:4,
  lossless, slice groups, SP/SI slices, data partitioning. Damaged slices are
  concealed from the latest reference picture. A change of picture size inside
  a file is not followed.
* **AAC-LC**: SCE/CPE/LFE up to 7.1 channels, all window shapes, TNS, mid/side
  and intensity stereo, noise substitution, pulses. HE-AAC files play their
  AAC-LC core only (half the sampling rate, no SBR or parametric stereo). Not
  decoded: Main/LTP/SSR, 960-sample frames, coupling channels.
* **MP4/MOV**: `avc1`/`avc3`, `mp4a` (AAC, MP3), Motion JPEG; stts, ctts, stsc,
  stsz/stz2, stco/co64, stss, the first edit of an edit list (encoder delay,
  start offset, end), and movie fragments (moof/traf/trun).
* The tables of numbers of the two standards (CABAC initial values, code
  books) were written by scripts from permissively licensed transcriptions
  (BSD: OpenH264; MIT: the `oxideav-aac` and `filmcraft-aac` crates, compared
  with each other); all code is ours.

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
  progressive JPEG is decoded too (for the browser, `apps/dimensions`). Intensity stereo and mixed blocks are decoded but not
  covered (LAME never writes them). The AVI parser against ffprobe, its frames against
  Pillow (with the timecodes) and its MP3 track against ffmpeg.
* The same script runs `h264_check.py`: 35 clips made by libx264 (profiles,
  CAVLC/CABAC, B-frames, references, weights, slices, scaling matrices, qp 1-51,
  sizes not divisible by 16 ...) and 119 random streams of `h264/randstream.py`
  (syntax x264 never writes) decode **bit-exactly** like ffmpeg, with one and two
  threads; AAC-LC at 8-96 kHz, mono to 7.1, with an SNR of 136 dB against
  ffmpeg; MP4, MOV and fragmented MP4 time stamps as ffprobe gives them;
  interlaced, 10-bit, 4:2:2, 4:4:4 and lossless streams refused; damaged files
  under AddressSanitizer and UBSan (`H264_FUZZ=5000` for a long run). Not
  covered: AAC pulse data (ffmpeg's encoder never writes it).
* `tests/media/run.sh` boot 2: `mplay.exe` plays a 5 s 320x240 15 fps Motion JPEG
  + MP3 AVI made by `mkmedia.py` in a window (DIB section) with the sound through
  WASAPI, frames timed by `IAudioClock`. Checked: the frames' timecodes read
  back from the window and from five screendumps (the screen shows the frame
  just presented), the screenshot `player.png`, the 440 Hz track's level and
  the 1 kHz beeps exactly 1000 ms apart in the recorded WAV, and A/V sync
  (video presentation time - audio clock) within +-80 ms (measured: about
  -1 ms on average, worst about -20 ms).
* Boot 4: `mfmp4.exe` (native types, NV12, RGB32, PCM, float, seeking, refusals)
  and `mplay.exe` with a 5 s MP4 (H.264 High with B-frames + AAC-LC), checked like
  the AVI: no frame dropped, A/V sync on average -0.7 ms, worst -14 ms.
