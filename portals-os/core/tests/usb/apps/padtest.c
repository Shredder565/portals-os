/* padtest.c [seconds] - prints what every controller interface sees, whenever it changes: XInput (XI), DirectInput 8 (DI),
 * winmm (JOY), raw input + hid.dll (RAW); also the DirectInput keyboard and mouse (DIK, DIM) and raw mouse / keyboard. A left
 * trigger pressed fully (XInput) turns the motors on, released off. tests/usb/pad-test.py plugs the pads in and
 * presses their buttons. Arrival and removal: WM_DEVICECHANGE, WM_INPUT_DEVICE_CHANGE. */
#define DIRECTINPUT_VERSION 0x0800
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <mmsystem.h>
#include <xinput.h>
#include <dinput.h>
#include <hidsdi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static IDirectInput8W *di;
static IDirectInputDevice8W *kbd, *mou;
static struct { IDirectInputDevice8W *d; GUID g; DIJOYSTATE2 last; int fresh; } pads[8];
static HWND win;
static int changes;

static BOOL CALLBACK on_obj(LPCDIDEVICEOBJECTINSTANCEW o, LPVOID p) { if (o->dwType & DIDFT_AXIS) (*(int *)p)++; return DIENUM_CONTINUE; }
static BOOL CALLBACK on_dev(LPCDIDEVICEINSTANCEW i, LPVOID p)
{
    (void)p;
    int k = 0;
    for (; k < 8; k++) if (pads[k].d && IsEqualGUID(&pads[k].g, &i->guidInstance)) return DIENUM_CONTINUE;
    for (k = 0; k < 8 && pads[k].d; k++) ;
    if (k == 8) return DIENUM_CONTINUE;
    IDirectInputDevice8W *d;
    HRESULT r = IDirectInput8_CreateDevice(di, &i->guidInstance, &d, NULL);
    if (r) { printf("DI CreateDevice failed %08lx\n", (unsigned long)r); return DIENUM_CONTINUE; }
    DIPROPRANGE pr = { { sizeof pr, sizeof(DIPROPHEADER), 0, DIPH_DEVICE }, -1000, 1000 };
    DIPROPDWORD dz = { { sizeof dz, sizeof(DIPROPHEADER), 0, DIPH_DEVICE }, 1000 };
    DIPROPGUIDANDPATH gp = { { sizeof gp, sizeof(DIPROPHEADER), 0, DIPH_DEVICE }, { 0 }, L"" };
    DIDEVCAPS caps = { sizeof caps };
    int axes = 0;
    HRESULT a = IDirectInputDevice8_SetDataFormat(d, &c_dfDIJoystick2), b = IDirectInputDevice8_SetCooperativeLevel(d, win, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    HRESULT c = IDirectInputDevice8_SetProperty(d, DIPROP_RANGE, &pr.diph), e = IDirectInputDevice8_SetProperty(d, DIPROP_DEADZONE, &dz.diph);
    IDirectInputDevice8_GetProperty(d, DIPROP_GUIDANDPATH, &gp.diph);
    IDirectInputDevice8_GetCapabilities(d, &caps);
    IDirectInputDevice8_EnumObjects(d, on_obj, &axes, DIDFT_AXIS);
    HRESULT q = IDirectInputDevice8_Acquire(d);
    printf("DI new %ls product=%08lx type=%lx axes=%lu/%d buttons=%lu povs=%lu ig=%d hr=%lx,%lx,%lx,%lx,%lx\n", i->tszInstanceName, i->guidProduct.Data1, (unsigned long)i->dwDevType,
           caps.dwAxes, axes, caps.dwButtons, caps.dwPOVs, wcsstr(gp.wszPath, L"IG_") != NULL, (long)a, (long)b, (long)c, (long)e, (long)q);
    pads[k].d = d; pads[k].g = i->guidInstance; pads[k].fresh = 1;
    return DIENUM_CONTINUE;
}
static void raw_hid(RAWINPUT *r)
{
    UINT n = 0;
    GetRawInputDeviceInfoW(r->header.hDevice, RIDI_PREPARSEDDATA, NULL, &n);
    void *pp = malloc(n ? n : 1);
    RID_DEVICE_INFO inf = { sizeof inf };
    UINT m = sizeof inf;
    GetRawInputDeviceInfoW(r->header.hDevice, RIDI_DEVICEINFO, &inf, &m);
    if (n && GetRawInputDeviceInfoW(r->header.hDevice, RIDI_PREPARSEDDATA, pp, &n) == n) {
        HIDP_CAPS c;
        USAGE us[32]; ULONG nu = 32, x = 0;
        HidP_GetCaps(pp, &c);
        NTSTATUS s1 = HidP_GetUsages(HidP_Input, 9, 0, us, &nu, pp, (PCHAR)r->data.hid.bRawData, r->data.hid.dwSizeHid);
        NTSTATUS s2 = HidP_GetUsageValue(HidP_Input, 1, 0, 0x30, &x, pp, (PCHAR)r->data.hid.bRawData, r->data.hid.dwSizeHid);
        printf("RAW hid %04lx:%04lx len=%lu/%u btncaps=%u valcaps=%u st=%lx,%lx x=%lu buttons=", inf.hid.dwVendorId, inf.hid.dwProductId, r->data.hid.dwSizeHid, c.InputReportByteLength,
               c.NumberInputButtonCaps, c.NumberInputValueCaps, (long)s1, (long)s2, x);
        for (ULONG i = 0; i < nu && i < 32; i++) printf("%s%u", i ? "," : "", us[i]);
        printf("\n");
    }
    free(pp);
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_INPUT) {
        RAWINPUT r;
        UINT n = sizeof r, need = 0;
        static BYTE big[256];
        GetRawInputData((HRAWINPUT)l, RID_INPUT, NULL, &need, sizeof(RAWINPUTHEADER));
        n = sizeof big;
        if (need > n || GetRawInputData((HRAWINPUT)l, RID_INPUT, big, &n, sizeof(RAWINPUTHEADER)) != need) { printf("RAW GetRawInputData failed\n"); return 0; }
        RAWINPUT *p = (RAWINPUT *)big;
        if (p->header.dwType == RIM_TYPEHID) raw_hid(p);
        else if (p->header.dwType == RIM_TYPEKEYBOARD) printf("RAW key make=%02x flags=%x vk=%02x msg=%x\n", p->data.keyboard.MakeCode, p->data.keyboard.Flags, p->data.keyboard.VKey, p->data.keyboard.Message);
        else printf("RAW mouse flags=%x dx=%ld dy=%ld btn=%x data=%d\n", p->data.mouse.usFlags, p->data.mouse.lLastX, p->data.mouse.lLastY, p->data.mouse.usButtonFlags, (short)p->data.mouse.usButtonData);
        fflush(stdout);
        return DefWindowProcW(h, m, w, l);
    }
    if (m == WM_INPUT_DEVICE_CHANGE) printf("RAW device %s\n", w == GIDC_ARRIVAL ? "arrived" : "removed");
    if (m == WM_DEVICECHANGE) changes++;
    return DefWindowProcW(h, m, w, l);
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 60;
    setvbuf(stdout, NULL, _IOLBF, 1024);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleW(NULL); wc.lpszClassName = L"padtest";
    RegisterClassW(&wc);
    win = CreateWindowW(L"padtest", L"padtest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 300, 200, NULL, NULL, wc.hInstance, NULL);
    SetForegroundWindow(win);
    HRESULT hr = DirectInput8Create(wc.hInstance, 0x0800, &IID_IDirectInput8W, (void **)&di, NULL);
    if (hr) { printf("RESULT padtest FAIL DirectInput8Create %08lx\n", (unsigned long)hr); return 1; }
    HRESULT a = IDirectInput8_CreateDevice(di, &GUID_SysKeyboard, &kbd, NULL), b = IDirectInput8_CreateDevice(di, &GUID_SysMouse, &mou, NULL);
    HRESULT c = IDirectInputDevice8_SetDataFormat(kbd, &c_dfDIKeyboard), d = IDirectInputDevice8_SetDataFormat(mou, &c_dfDIMouse2);
    DIPROPDWORD bs = { { sizeof bs, sizeof(DIPROPHEADER), 0, DIPH_DEVICE }, 32 };
    IDirectInputDevice8_SetCooperativeLevel(kbd, win, DISCL_FOREGROUND | DISCL_NONEXCLUSIVE);
    IDirectInputDevice8_SetCooperativeLevel(mou, win, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    HRESULT e = IDirectInputDevice8_SetProperty(kbd, DIPROP_BUFFERSIZE, &bs.diph);
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    IDirectInputDevice8_SetEventNotification(kbd, ev);
    printf("DI kbd/mouse hr=%lx,%lx,%lx,%lx,%lx\n", (long)a, (long)b, (long)c, (long)d, (long)e);
    RAWINPUTDEVICE rid[4] = { { 1, 5, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, win }, { 1, 4, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, win }, { 1, 2, 0, win }, { 1, 6, 0, win } };
    printf("RAW register %d\n", RegisterRawInputDevices(rid, 4, sizeof rid[0]));
    printf("padtest ready\n");
    XINPUT_STATE last[4]; int have[4] = { 0 }, rumble[4] = { 0 };
    JOYINFOEX jl[8]; memset(jl, 0, sizeof jl);
    DWORD end = GetTickCount() + (DWORD)secs * 1000, scan = 0;
    memset(last, 0, sizeof last);
    while ((int)(end - GetTickCount()) > 0) {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        if (GetTickCount() - scan > 500 || changes) { if (changes) printf("WM_DEVICECHANGE\n"); changes = 0; scan = GetTickCount(); IDirectInput8_EnumDevices(di, DI8DEVCLASS_GAMECTRL, on_dev, NULL, DIEDFL_ATTACHEDONLY); }
        for (DWORD i = 0; i < 4; i++) {
            XINPUT_STATE s;
            int ok = XInputGetState(i, &s) == ERROR_SUCCESS;
            if (ok != have[i]) {
                XINPUT_CAPABILITIES cp;
                DWORD cr = XInputGetCapabilities(i, 0, &cp);
                printf("XI slot %lu %s caps=%lu type=%d sub=%d flags=%x\n", i, ok ? "connected" : "gone", cr, cr ? 0 : cp.Type, cr ? 0 : cp.SubType, cr ? 0 : cp.Flags);
                have[i] = ok;
                if (ok) memset(&last[i], 0, sizeof last[i]);
            }
            if (!ok || !memcmp(&s.Gamepad, &last[i].Gamepad, sizeof s.Gamepad)) continue;
            last[i] = s;
            printf("XI %lu btn=%04x lt=%u rt=%u l=%d,%d r=%d,%d\n", i, s.Gamepad.wButtons, s.Gamepad.bLeftTrigger, s.Gamepad.bRightTrigger, s.Gamepad.sThumbLX, s.Gamepad.sThumbLY, s.Gamepad.sThumbRX, s.Gamepad.sThumbRY);
            int want = s.Gamepad.bLeftTrigger == 255;
            if (want != rumble[i]) { XINPUT_VIBRATION v = { want ? 0x8000 : 0, want ? 0x4000 : 0 }; printf("XI %lu rumble %d -> %lu\n", i, want, XInputSetState(i, &v)); rumble[i] = want; }
        }
        for (int k = 0; k < 8; k++) if (pads[k].d) {
            DIJOYSTATE2 s;
            HRESULT r = IDirectInputDevice8_Poll(pads[k].d);
            if (SUCCEEDED(r)) r = IDirectInputDevice8_GetDeviceState(pads[k].d, sizeof s, &s);
            if (FAILED(r)) { printf("DI pad gone hr=%08lx again=%08lx\n", (unsigned long)r, (unsigned long)IDirectInputDevice8_Acquire(pads[k].d)); IDirectInputDevice8_Release(pads[k].d); pads[k].d = NULL; continue; }
            if (!pads[k].fresh && !memcmp(&s, &pads[k].last, sizeof s)) continue;
            pads[k].fresh = 0; pads[k].last = s;
            unsigned bt = 0;
            for (int i = 0; i < 32; i++) if (s.rgbButtons[i] & 0x80) bt |= 1u << i;
            printf("DI pad x=%ld y=%ld z=%ld rx=%ld ry=%ld rz=%ld pov=%d,%d btn=%x\n", s.lX, s.lY, s.lZ, s.lRx, s.lRy, s.lRz, (int)s.rgdwPOV[0], (int)s.rgdwPOV[1], bt);
        }
        for (UINT i = 0; i < joyGetNumDevs() && i < 8; i++) {
            JOYINFOEX j = { sizeof j, JOY_RETURNALL };
            if (joyGetPosEx(i, &j)) { if (jl[i].dwSize) { printf("JOY %u gone\n", i); jl[i].dwSize = 0; } continue; }
            if (!memcmp(&j, &jl[i], sizeof j)) continue;
            JOYCAPSW jc;
            if (!jl[i].dwSize) printf("JOY %u caps=%u name=%ls axes=%u buttons=%u\n", i, joyGetDevCapsW(i, &jc, sizeof jc), jc.szPname, jc.wNumAxes, jc.wNumButtons);
            jl[i] = j;
            printf("JOY %u x=%lu y=%lu z=%lu r=%lu u=%lu btn=%lx pov=%lu\n", i, j.dwXpos, j.dwYpos, j.dwZpos, j.dwRpos, j.dwUpos, j.dwButtons, j.dwPOV);
        }
        if (WaitForSingleObject(ev, 0) == 0 || 1) {
            DIDEVICEOBJECTDATA od[16]; DWORD n = 16;
            HRESULT r = IDirectInputDevice8_GetDeviceData(kbd, sizeof od[0], od, &n, 0);
            if (r == DIERR_NOTACQUIRED || r == DIERR_INPUTLOST) IDirectInputDevice8_Acquire(kbd);
            else if (SUCCEEDED(r)) for (DWORD i = 0; i < n; i++) {
                BYTE ks[256]; HRESULT r2 = IDirectInputDevice8_GetDeviceState(kbd, 256, ks);
                printf("DIK %02lx %s state=%02x hr=%lx\n", od[i].dwOfs, od[i].dwData & 0x80 ? "down" : "up", r2 ? 0 : ks[od[i].dwOfs & 255], (long)r2);
                if (od[i].dwOfs == DIK_ESCAPE && !(od[i].dwData & 0x80)) end = GetTickCount();
            }
        }
        DIMOUSESTATE2 ms;
        HRESULT r = IDirectInputDevice8_GetDeviceState(mou, sizeof ms, &ms);
        if (r == DIERR_NOTACQUIRED || r == DIERR_INPUTLOST) IDirectInputDevice8_Acquire(mou);
        else if (!r && (ms.lX || ms.lY || ms.lZ)) printf("DIM %ld %ld %ld\n", ms.lX, ms.lY, ms.lZ);
        Sleep(10);
    }
    for (int k = 0; k < 8; k++) if (pads[k].d) IDirectInputDevice8_Release(pads[k].d);
    printf("RESULT padtest OK\n");
    return 0;
}
