/* contest.c - a console program for the terminal test (tests/desktop): the console API a
 * cmd-like program uses - WriteConsoleW (also non-ASCII), SetConsoleTextAttribute (colours),
 * GetConsoleScreenBufferInfo + SetConsoleCursorPosition, a VT colour sequence, ReadConsoleW. */
#include <windows.h>

static void put(HANDLE o, const WCHAR *s) { DWORD n; WriteConsoleW(o, s, (DWORD)lstrlenW(s), &n, NULL); }

int main(void)
{
    HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE), i = GetStdHandle(STD_INPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO sb;
    WCHAR name[64], line[160];
    DWORD n = 0, mode = 0;
    put(o, L"CONTEST start \x00E4\x2713\r\n");
    SetConsoleTextAttribute(o, FOREGROUND_RED | FOREGROUND_INTENSITY);
    put(o, L"RED TEXT\r\n");
    SetConsoleTextAttribute(o, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE);
    ZeroMemory(&sb, sizeof sb);
    BOOL got = GetConsoleScreenBufferInfo(o, &sb);
    COORD c = { 20, sb.dwCursorPosition.Y };
    SetConsoleCursorPosition(o, c);
    put(o, L"AT COLUMN 20\r\n");
    if (GetConsoleMode(o, &mode)) SetConsoleMode(o, mode | 4 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
    put(o, L"\x1b[32mGREEN VT\x1b[0m\r\n");
    put(o, L"name? ");
    if (!ReadConsoleW(i, name, 60, &n, NULL)) n = 0;
    while (n && (name[n - 1] == L'\r' || name[n - 1] == L'\n')) n--;
    name[n] = 0;
    wsprintfW(line, L"CONTEST hello %s, %d columns, row %d%s\r\n", name, (int)sb.dwSize.X, (int)sb.dwCursorPosition.Y, got ? L"" : L" (no buffer info)");
    put(o, line);
    return 0;
}
