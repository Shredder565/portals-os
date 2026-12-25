/* keys.c - keyboard layouts: LoadKeyboardLayout, ToUnicodeEx with dead keys and AltGr, VkKeyScanEx, MapVirtualKeyEx. */
#include <windows.h>
#include <stdio.h>
static int bad, all;
#define CHECK(x) do { all++; if (!(x)) { bad++; printf("FAILED line %d: %s (error %lu)\n", __LINE__, #x, GetLastError()); } } while (0)
static HKL lay;
static BYTE ks[256];
/* what the key with this scan code types; mods: 1 Shift, 2 AltGr, 4 Caps Lock, 8 Ctrl */
static int type(UINT sc, int mods, const wchar_t *want, int count)
{
    wchar_t o[8] = { 0 };
    memset(ks, 0, sizeof ks);
    if (mods & 1) ks[VK_SHIFT] = 0x80;
    if (mods & 2) ks[VK_CONTROL] = ks[VK_MENU] = 0x80;
    if (mods & 4) ks[VK_CAPITAL] = 1;
    if (mods & 8) ks[VK_CONTROL] = 0x80;
    int n = ToUnicodeEx(MapVirtualKeyExW(sc, MAPVK_VSC_TO_VK, lay), sc, ks, o, 8, 0, lay);
    if (n == count && !wcsncmp(o, want, (size_t)(n < 0 ? 1 : n))) return 1;
    printf("  scan code %02X, %d: %d characters, %04X %04X\n", sc, mods, n, o[0], o[1]);
    return 0;
}
static void load(const char *klid) { lay = LoadKeyboardLayoutA(klid, KLF_NOTELLSHELL); char b[16]; sprintf(b, "%08lX", (DWORD)(ULONG_PTR)lay); all++; if (LOWORD((ULONG_PTR)lay) != (strtoul(klid, NULL, 16) & 0xFFFF)) { bad++; printf("layout %s: %s\n", klid, b); } }
int main(void)
{
    HKL was = GetKeyboardLayout(0), l[8];
    char name[KL_NAMELENGTH];
    CHECK(GetKeyboardLayoutList(8, l) >= 1 && GetKeyboardLayoutNameA(name) && strlen(name) == 8);
    load("00000407");                                     /* German */
    CHECK(lay == (HKL)(LONG_PTR)0x04070407);
    CHECK(type(0x15, 0, L"z", 1)); CHECK(type(0x2C, 1, L"Y", 1)); CHECK(type(0x27, 0, L"\u00F6", 1)); CHECK(type(0x27, 4, L"\u00D6", 1)); CHECK(type(0x0C, 0, L"\u00DF", 1)); CHECK(type(0x10, 2, L"@", 1)); CHECK(type(0x12, 2, L"\u20AC", 1));
    CHECK(type(0x0D, 0, L"\u00B4", -1)); CHECK(type(0x12, 0, L"\u00E9", 1)); CHECK(type(0x29, 0, L"^", -1)); CHECK(type(0x1E, 1, L"\u00C2", 1)); CHECK(type(0x29, 0, L"^", -1)); CHECK(type(0x32, 0, L"^m", 2)); CHECK(type(0x29, 0, L"^", -1)); CHECK(type(0x39, 0, L"^", 1));
    CHECK(type(0x2E, 8, L"\x03", 1)); CHECK(type(0x15, 8, L"\x1A", 1)); CHECK(!type(0x1E, 2, L"", 1) && MapVirtualKeyExW(0x1A, 1, lay) == VK_OEM_1 && MapVirtualKeyExW('Z', 0, lay) == 0x15);
    CHECK(VkKeyScanExW('@', lay) == (0x600 | 'Q') && VkKeyScanExW('Z', lay) == (0x100 | 'Z') && VkKeyScanExW(0x20AC, lay) == (0x600 | 'E') && VkKeyScanExW(0x416, lay) == -1);
    CHECK(MapVirtualKeyExW(VK_OEM_5, MAPVK_VK_TO_CHAR, lay) == (0x80000000u | '^') && MapVirtualKeyExW('A', 2, lay) == 'A' && MapVirtualKeyExW(VK_RETURN, 0, lay) == 0x1C && MapVirtualKeyExW(VK_LEFT, 0, lay) == 0x4B);
    load("0000040C");                                     /* French */
    CHECK(type(0x10, 0, L"a", 1)); CHECK(type(0x02, 0, L"&", 1)); CHECK(type(0x02, 1, L"1", 1)); CHECK(type(0x02, 4, L"1", 1)); CHECK(type(0x1A, 0, L"^", -1)); CHECK(type(0x18, 0, L"\u00F4", 1)); CHECK(type(0x0B, 2, L"@", 1)); CHECK(MapVirtualKeyExW(0x27, 1, lay) == 'M');
    load("00000809"); CHECK(type(0x04, 1, L"\u00A3", 1)); CHECK(type(0x28, 1, L"@", 1)); CHECK(type(0x05, 2, L"\u20AC", 1));
    load("0000040A"); CHECK(type(0x27, 0, L"\u00F1", 1)); CHECK(type(0x1A, 0, L"`", -1)); CHECK(type(0x16, 0, L"\u00F9", 1));
    load("00000410"); CHECK(type(0x1A, 2, L"[", 1)); load("00000416"); CHECK(type(0x28, 0, L"~", -1)); CHECK(type(0x1E, 0, L"\u00E3", 1)); CHECK(type(0x73, 1, L"?", 1));
    load("00000415"); CHECK(type(0x26, 2, L"\u0142", 1)); CHECK(type(0x1E, 3, L"\u0104", 1)); UnloadKeyboardLayout(lay);
    load("0000041F"); CHECK(type(0x17, 0, L"\u0131", 1)); CHECK(type(0x17, 4, L"I", 1)); CHECK(type(0x28, 4, L"\u0130", 1)); UnloadKeyboardLayout(lay);
    load("00000419"); CHECK(type(0x10, 0, L"\u0439", 1)); CHECK(type(0x10, 5, L"\u0439", 1)); CHECK(type(0x2E, 8, L"\x03", 1) && MapVirtualKeyExW(0x10, 1, lay) == 'Q'); UnloadKeyboardLayout(lay);
    load("00000405"); CHECK(type(0x03, 0, L"\u011B", 1)); CHECK(type(0x03, 4, L"\u011A", 1)); CHECK(type(0x03, 1, L"2", 1)); CHECK(type(0x0D, 1, L"\u02C7", -1)); CHECK(type(0x20, 0, L"\u010F", 1)); UnloadKeyboardLayout(lay);
    load("0000040D"); CHECK(type(0x14, 0, L"\u05D0", 1)); CHECK(type(0x14, 1, L"T", 1)); UnloadKeyboardLayout(lay);
    load("00000401"); CHECK(type(0x23, 0, L"\u0627", 1)); CHECK(type(0x30, 0, L"\u0644\u0627", 2)); UnloadKeyboardLayout(lay);
    load("00020409"); CHECK(lay == (HKL)(LONG_PTR)(LONG)0xF0010409 || (ULONG_PTR)lay >> 28 != 0); CHECK(type(0x28, 0, L"'", -1)); CHECK(type(0x2E, 0, L"\u00E7", 1)); CHECK(type(0x28, 0, L"'", -1)); CHECK(type(0x39, 0, L"'", 1)); UnloadKeyboardLayout(lay);
    CHECK(GetKeyNameTextA(0x1C << 16, name, sizeof name) == 5 && !strcmp(name, "Enter"));
    CHECK(ActivateKeyboardLayout((HKL)(LONG_PTR)0x04070407, 0) == was && GetKeyboardLayout(0) == (HKL)(LONG_PTR)0x04070407 && GetKeyboardLayoutNameA(name) && !strcmp(name, "00000407") && VkKeyScanW('@') == (0x600 | 'Q'));
    CHECK(ActivateKeyboardLayout(was, 0) == (HKL)(LONG_PTR)0x04070407 && GetKeyboardLayout(0) == was);
    static const char *const mine[] = { "00000407", "0000040C", "00000809", "0000040A", "00000410", "00000416" };
    for (int i = 0; i < 6; i++) UnloadKeyboardLayout(LoadKeyboardLayoutA(mine[i], 0));
    CHECK(GetKeyboardLayoutList(0, NULL) >= 1);
    printf("%d checks, %d failed\nRESULT keys %s\n", all, bad, bad ? "FAILED" : "OK");
    return bad != 0;
}
