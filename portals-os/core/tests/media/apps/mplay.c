/* mplay.c [FILE] - a small media player for Portals' media tests: Media
 * Foundation's source reader decodes an AVI (Motion JPEG video -> RGB32,
 * MP3 audio -> 16-bit PCM), the sound plays through WASAPI (shared mode,
 * event-driven, AUTOCONVERTPCM), the frames are shown in a window through a
 * DIB section, and the picture follows the audio clock (IAudioClock): a
 * frame is shown when the sound card has played up to its presentation
 * time; frames that are already late are dropped.
 *
 * The test video (tests/media/mkmedia.py) has a timecode in every frame: 16
 * squares along the bottom edge, white = 1, the frame number in binary.
 * After showing a frame the player reads the timecode back from the window
 * (GetPixel on the window's DC: what is on screen) and logs
 *   SYNC frame=N pts=MS audio=MS
 * (the frame number read back, its presentation time, the audio clock),
 * which tests/media/analyze.py checks (+-80 ms). At frame 30 it logs
 * "SNAPSHOT" for the test's screendump. Log lines go to OutputDebugString
 * (the serial log). Ends with "RESULT mplay OK ..." and closes. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <stdarg.h>

static HWND wnd;
static HBITMAP dib;
static BYTE *bits;
static int W, H;

static void plog(const char *fmt, ...)
{
    char b[256];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    OutputDebugStringA(b);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        HDC mem = CreateCompatibleDC(dc);
        HGDIOBJ old = SelectObject(mem, dib);
        BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, wp, lp);
}

static void show_frame(void)
{
    HDC dc = GetDC(wnd), mem = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(mem, dib);
    BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(wnd, dc);
}

/* the timecode, read from the window: 16 squares of 16x16 pixels at the bottom, bit 0 first */
static int read_timecode(void)
{
    HDC dc = GetDC(wnd);
    int v = 0;
    for (int b = 0; b < 16; b++) {
        COLORREF c = GetPixel(dc, 16 * b + 8, H - 8);
        int lum = (GetRValue(c) + GetGValue(c) + GetBValue(c)) / 3;
        if (c == CLR_INVALID) { v = -1; break; }
        if (lum > 128) v |= 1 << b;
    }
    ReleaseDC(wnd, dc);
    return v;
}

static int pump(void)
{
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return 0;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 1;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)show;
    WCHAR path[260] = L"C:\\PORTALS\\APPS\\TEST.AVI";
    if (cmd && *cmd) MultiByteToWideChar(CP_UTF8, 0, cmd, -1, path, 260);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    IMFSourceReader *rd = NULL;
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromURL(path, NULL, &rd);
    if (FAILED(hr)) { plog("RESULT mplay FAIL open 0x%08lx\n", hr); return 1; }
    /* video -> RGB32, audio -> 16-bit PCM */
    IMFMediaType *t = NULL;
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    hr = IMFSourceReader_SetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, t);
    IMFMediaType_Release(t);
    if (FAILED(hr)) { plog("RESULT mplay FAIL video type 0x%08lx\n", hr); return 1; }
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    hr = IMFSourceReader_SetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, t);
    IMFMediaType_Release(t);
    if (FAILED(hr)) { plog("RESULT mplay FAIL audio type 0x%08lx\n", hr); return 1; }
    UINT64 fs = 0, fr = 0;
    UINT32 ch = 0, rate = 0, stride = 0;
    IMFSourceReader_GetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t);
    IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &fs);
    IMFMediaType_GetUINT64(t, &MF_MT_FRAME_RATE, &fr);
    IMFMediaType_GetUINT32(t, &MF_MT_DEFAULT_STRIDE, &stride);
    IMFMediaType_Release(t);
    W = (int)(fs >> 32); H = (int)(UINT32)fs;
    IMFSourceReader_GetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_AUDIO_STREAM, &t);
    WAVEFORMATEX *wf = NULL;
    UINT32 wfsize = 0;
    MFCreateWaveFormatExFromMFMediaType(t, &wf, &wfsize, 0);
    IMFMediaType_GetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
    IMFMediaType_GetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    IMFMediaType_Release(t);
    PROPVARIANT dur; PropVariantInit(&dur);
    IMFSourceReader_GetPresentationAttribute(rd, MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &dur);
    plog("mplay: %dx%d at %u/%u fps (stride %u), audio %u Hz %u ch, duration %.2f s\n", W, H, (UINT32)(fr >> 32), (UINT32)fr, stride,
         rate, ch, dur.uhVal.QuadPart / 1e7);
    if (!W || !H || !wf || stride != (UINT32)W * 4) { plog("RESULT mplay FAIL formats\n"); return 1; }

    /* the window and its DIB (top-down, 32-bit) */
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.lpszClassName = L"mplay"; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    RECT rc = { 0, 0, W, H };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    wnd = CreateWindowExW(0, L"mplay", L"Portals media player", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 80, 60,
                          rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, NULL);
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB } };
    HDC sdc = GetDC(wnd);
    dib = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    ReleaseDC(wnd, sdc);
    if (!wnd || !dib || !bits) { plog("RESULT mplay FAIL window\n"); return 1; }
    UpdateWindow(wnd);
    pump();
    POINT org = { 0, 0 };
    ClientToScreen(wnd, &org);
    plog("WINDOW client=%ld,%ld size=%dx%d\n", org.x, org.y, W, H);

    /* WASAPI: event-driven, the reader's PCM format converted by the mixer */
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL; IAudioClient *ac = NULL; IAudioRenderClient *rcl = NULL; IAudioClock *clk = NULL;
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eMultimedia, &dev);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 5000000, 0, wf, NULL);
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_SetEventHandle(ac, ev);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &IID_IAudioRenderClient, (void **)&rcl);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &IID_IAudioClock, (void **)&clk);
    if (FAILED(hr)) { plog("RESULT mplay FAIL wasapi 0x%08lx\n", hr); return 1; }
    UINT32 bufsz = 0;
    IAudioClient_GetBufferSize(ac, &bufsz);
    UINT64 cfreq = 1;
    IAudioClock_GetFrequency(clk, &cfreq);
    const UINT32 block = wf->nBlockAlign;

    /* decoded audio waiting for room in the WASAPI buffer */
    BYTE *fifo = malloc(rate * block * 2);
    UINT32 fifo_n = 0, fifo_cap = rate * block * 2;
    int audio_eos = 0, video_eos = 0, started = 0, shown = 0, dropped = 0, snap = 0, bad_tc = 0;
    UINT64 written = 0;
    IMFSample *next = NULL;                     /* the next video frame, decoded, waiting for its time */
    LONGLONG next_pts = 0;
    DWORD t0 = GetTickCount();
    for (;;) {
        if (!pump()) break;
        /* audio: keep the decoder ahead, the WASAPI buffer full */
        while (!audio_eos && fifo_n < fifo_cap / 2) {
            DWORD fl = 0, si; LONGLONG ts; IMFSample *s = NULL;
            hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &si, &fl, &ts, &s);
            if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM) || !s) { audio_eos = 1; if (s) IMFSample_Release(s); break; }
            IMFMediaBuffer *mb; BYTE *p; DWORD n;
            IMFSample_ConvertToContiguousBuffer(s, &mb);
            IMFMediaBuffer_Lock(mb, &p, NULL, &n);
            if (fifo_n + n <= fifo_cap) { memcpy(fifo + fifo_n, p, n); fifo_n += n; }
            IMFMediaBuffer_Unlock(mb);
            IMFMediaBuffer_Release(mb);
            IMFSample_Release(s);
        }
        UINT32 pad = 0;
        IAudioClient_GetCurrentPadding(ac, &pad);
        UINT32 room = bufsz - pad, frames = fifo_n / block;
        if (frames > room) frames = room;
        if (!frames && audio_eos && !fifo_n && !started) frames = 0;
        if (frames) {
            BYTE *d;
            if (SUCCEEDED(IAudioRenderClient_GetBuffer(rcl, frames, &d))) {
                memcpy(d, fifo, frames * block);
                IAudioRenderClient_ReleaseBuffer(rcl, frames, 0);
                memmove(fifo, fifo + frames * block, fifo_n - frames * block);
                fifo_n -= frames * block;
                written += frames;
            }
        }
        if (!started && (written >= bufsz / 2 || audio_eos)) { IAudioClient_Start(ac); started = 1; }
        /* the audio clock: what the sound card has played, in 100 ns units */
        UINT64 pos = 0;
        IAudioClock_GetPosition(clk, &pos, NULL);
        LONGLONG clock = (LONGLONG)(pos * 10000000ull / cfreq);
        /* video: decode the next frame ahead, show it when the clock reaches it */
        if (!next && !video_eos) {
            DWORD fl = 0, si;
            hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &fl, &next_pts, &next);
            if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM) || !next) { video_eos = 1; if (next) IMFSample_Release(next); next = NULL; }
        }
        if (next && started) {
            if (next_pts < clock - 2 * 666666) {                 /* more than two frames late: drop it */
                IMFSample_Release(next); next = NULL; dropped++;
                continue;
            }
            if (next_pts <= clock + 50000) {                     /* due (within 5 ms) */
                IMFMediaBuffer *mb; BYTE *p; DWORD n;
                IMFSample_ConvertToContiguousBuffer(next, &mb);
                IMFMediaBuffer_Lock(mb, &p, NULL, &n);
                if (n >= (DWORD)(W * H * 4)) memcpy(bits, p, (size_t)W * H * 4);
                IMFMediaBuffer_Unlock(mb);
                IMFMediaBuffer_Release(mb);
                GdiFlush();
                show_frame();
                IAudioClock_GetPosition(clk, &pos, NULL);
                LONGLONG now = (LONGLONG)(pos * 10000000ull / cfreq);
                int tc = read_timecode();
                if (tc < 0) bad_tc++;
                plog("SYNC frame=%d pts=%lld audio=%lld\n", tc, next_pts / 10000, now / 10000);
                shown++;
                if (tc == 30 && !snap) { snap = 1; plog("SNAPSHOT frame=%d\n", tc); }
                IMFSample_Release(next); next = NULL;
                continue;
            }
        }
        if (video_eos && audio_eos && !fifo_n) {
            UINT64 p2 = 0;
            IAudioClock_GetPosition(clk, &p2, NULL);
            if (p2 >= written * block || GetTickCount() - t0 > 60000) break;
        }
        if (GetTickCount() - t0 > 90000) { plog("mplay: timeout\n"); break; }
        MsgWaitForMultipleObjects(1, &ev, FALSE, next ? 5 : 20, QS_ALLINPUT);
    }
    IAudioClient_Stop(ac);
    DWORD el = GetTickCount() - t0;
    plog("RESULT mplay %s frames=%d dropped=%d elapsed=%lums audio=%.2fs\n", shown >= 30 && !bad_tc ? "OK" : "FAIL", shown, dropped, el,
         (double)written / rate);
    IAudioClock_Release(clk); IAudioRenderClient_Release(rcl); IAudioClient_Release(ac); IMMDevice_Release(dev); IMMDeviceEnumerator_Release(en);
    IMFSourceReader_Release(rd);
    CoTaskMemFree(wf);
    MFShutdown();
    DestroyWindow(wnd);
    return 0;
}
