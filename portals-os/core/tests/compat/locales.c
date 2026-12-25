/* locales.c - languages and regions: formats, numbers, case, order of texts, code pages, normalisation, host names. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wctype.h>
static int bad, all;
#define CHECK(x) do { all++; if (!(x)) { bad++; printf("FAILED line %d: %s (error %lu)\n", __LINE__, #x, GetLastError()); } } while (0)
static void show(const char *what, const wchar_t *w) { char b[400]; WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, NULL, NULL); printf("  %s: %s\n", what, b); }
static int is(int k, const wchar_t *got, const wchar_t *want, int line) { all++; if (k == (int)wcslen(want) + 1 && !wcscmp(got, want)) return 1; bad++; printf("FAILED line %d (%d, error %lu)\n", line, k, GetLastError()); show("got", k ? got : L"-"); show("want", want); return 0; }
static wchar_t w[400];
#define DATE(loc, f, pic, want) is(GetDateFormatEx(loc, f, &t, pic, w, 400, NULL), w, want, __LINE__)
#define TIME(loc, f, pic, want) is(GetTimeFormatEx(loc, f, &t, pic, w, 400), w, want, __LINE__)
#define NUM(loc, v, want) is(GetNumberFormatEx(loc, 0, v, NULL, w, 400), w, want, __LINE__)
#define CUR(loc, v, want) is(GetCurrencyFormatEx(loc, 0, v, NULL, w, 400), w, want, __LINE__)
#define MAP(loc, f, s, want) is(LCMapStringEx(loc, f, s, -1, w, 400, NULL, NULL, 0), w, want, __LINE__)
static int cmp(const wchar_t *l, DWORD f, const wchar_t *a, const wchar_t *b)      /* and the sort keys must agree */
{
    static BYTE ka[600], kb[600];
    int r = CompareStringEx(l, f, a, -1, b, -1, NULL, NULL, 0);
    int na = LCMapStringEx(l, LCMAP_SORTKEY | f, a, -1, (LPWSTR)ka, sizeof ka, NULL, NULL, 0), nb = LCMapStringEx(l, LCMAP_SORTKEY | f, b, -1, (LPWSTR)kb, sizeof kb, NULL, NULL, 0);
    int c = na && nb ? strcmp((char *)ka, (char *)kb) : -99, back = CompareStringEx(l, f, b, -1, a, -1, NULL, NULL, 0);
    if (!r || (c < 0 ? 1 : c > 0 ? 3 : 2) != r || back != 4 - r) { bad++; printf("sort key and comparison differ: %d %d %d\n", r, c, back); show("a", a); show("b", b); }
    all++;
    return r - 2;
}
#define LT(l, f, a, b) CHECK(cmp(l, f, a, b) < 0)
#define EQ(l, f, a, b) CHECK(cmp(l, f, a, b) == 0)
static int count;
static BOOL CALLBACK each(LPWSTR n, DWORD f, LPARAM p)
{
    (void)p;
    wchar_t v[200];
    static const LCTYPE need[] = { LOCALE_SDECIMAL, LOCALE_SSHORTDATE, LOCALE_SLONGDATE, LOCALE_STIMEFORMAT, LOCALE_SDAYNAME7, LOCALE_SMONTHNAME12, LOCALE_SCURRENCY, LOCALE_IFIRSTDAYOFWEEK,
        LOCALE_SENGLISHLANGUAGENAME, LOCALE_IDEFAULTANSICODEPAGE, LOCALE_SISO639LANGNAME, LOCALE_ILANGUAGE, LOCALE_SPERCENT, LOCALE_IREADINGLAYOUT, LOCALE_SNATIVEDISPLAYNAME };
    for (int i = 0; i < (int)(sizeof need / sizeof *need); i++) if (!GetLocaleInfoEx(n, need[i], v, 200)) { bad++; printf("no value 0x%lX\n", need[i]); show("in", n); }
    if (*n && !(f & LOCALE_NEUTRALDATA)) { LCID id = LocaleNameToLCID(n, 0); if (!id || !LCIDToLocaleName(id, v, 200, 0) || wcscmp(v, n) || !IsValidLocaleName(n)) { bad++; show("name <-> number", n); } }
    count++;
    return TRUE;
}
static void round_trip(UINT cp, const wchar_t *s, int bytes)
{
    char b[100];
    BOOL used = 0;
    int k = WideCharToMultiByte(cp, 0, s, -1, b, 100, NULL, &used), m = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, b, k, w, 400);
    all++;
    if (k != bytes + 1 || used || m != (int)wcslen(s) + 1 || wcscmp(w, s)) { bad++; printf("code page %u: %d bytes, %d\n", cp, k, used); show("back", w); }
}
int main(void)
{
    SetConsoleOutputCP(CP_UTF8);
    SYSTEMTIME t = { 2024, 1, 0, 5, 15, 4, 9, 0 };
    /* dates: month names in the case the language wants */
    DATE(L"en-US", DATE_LONGDATE, NULL, L"Friday, January 5, 2024"); DATE(L"en-US", 0, NULL, L"1/5/2024");
    DATE(L"en-GB", 0, NULL, L"05/01/2024"); DATE(L"de-DE", DATE_LONGDATE, NULL, L"Freitag, 5. Januar 2024"); DATE(L"de-DE", 0, NULL, L"05.01.2024");
    DATE(L"pl-PL", 0, L"d MMMM yyyy", L"5 stycznia 2024"); DATE(L"pl-PL", 0, L"MMMM yyyy", L"stycze\u0144 2024");
    DATE(L"ru-RU", 0, L"d MMMM", L"5 \u044F\u043D\u0432\u0430\u0440\u044F"); DATE(L"ru-RU", 0, L"MMMM", L"\u044F\u043D\u0432\u0430\u0440\u044C");
    DATE(L"ja-JP", 0, L"yyyy'\u5E74'M'\u6708'd'\u65E5' dddd", L"2024\u5E741\u67085\u65E5 \u91D1\u66DC\u65E5"); DATE(L"sv-SE", 0, NULL, L"2024-01-05");
    DATE(L"fr-FR", 0, L"dddd d MMMM", L"vendredi 5 janvier"); DATE(L"he-IL", 0, L"dddd", L"\u05D9\u05D5\u05DD \u05E9\u05D9\u05E9\u05D9");
    TIME(L"en-US", 0, NULL, L"3:04:09 PM"); TIME(L"en-US", TIME_NOSECONDS, NULL, L"3:04 PM"); TIME(L"en-US", TIME_NOMINUTESORSECONDS, NULL, L"3 PM");
    TIME(L"en-US", TIME_FORCE24HOURFORMAT | TIME_NOTIMEMARKER, NULL, L"15:04:09"); TIME(L"de-DE", 0, NULL, L"15:04:09"); TIME(L"de-DE", TIME_NOSECONDS, NULL, L"15:04");
    CHECK(!GetDateFormatEx(L"en-US", DATE_LONGDATE, &t, L"d", w, 400, NULL) && GetLastError() == ERROR_INVALID_FLAGS);
    t.wMonth = 2; t.wDay = 30;
    CHECK(!GetDateFormatEx(L"en-US", 0, &t, NULL, w, 400, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
    /* numbers and money */
    NUM(L"en-US", L"-1234567.895", L"-1,234,567.90"); NUM(L"de-DE", L"1234567.891", L"1.234.567,89"); NUM(L"fr-FR", L"1234.5", L"1\u202F234,50"); NUM(L"en-US", L"-0.001", L"0.00");
    CUR(L"en-US", L"1234.5", L"$1,234.50"); CUR(L"de-DE", L"-1234.5", L"-1.234,50\u00A0\u20AC"); CUR(L"ja-JP", L"1234.5", L"\u00A51,235"); CUR(L"en-GB", L"-3", L"-\u00A33.00");
    NUMBERFMTW nf = { 3, 0, 32, L".", L",", 0 };
    is(GetNumberFormatEx(L"en-US", 0, L"-123456789.5", &nf, w, 400), w, L"(12,34,56,789.500)", __LINE__);
    nf.Grouping = 30; nf.LeadingZero = 0;
    is(GetNumberFormatEx(L"en-US", 0, L"1234567", &nf, w, 400), w, L"1234,567.000", __LINE__);
    is(GetNumberFormatEx(L"en-US", 0, L"0.25", &nf, w, 400), w, L".250", __LINE__);
    /* locales */
    CHECK(EnumSystemLocalesEx(each, LOCALE_ALL, 0, NULL) && count > 50);
    CHECK(LocaleNameToLCID(L"de-DE", 0) == 0x407 && LocaleNameToLCID(L"DE-de", 0) == 0x407 && LocaleNameToLCID(L"de", 0) == 7 && LocaleNameToLCID(L"", 0) == 0x7F && !IsValidLocaleName(L"xx-YY"));
    CHECK(!GetLocaleInfoEx(L"xx-YY", LOCALE_SDECIMAL, w, 400) && GetLastError() == ERROR_INVALID_PARAMETER && GetLocaleInfoEx(L"de-LU", LOCALE_SDECIMAL, w, 400) == 2 && *w == ',');
    DWORD v = 0;
    CHECK(GetLocaleInfoW(0x411, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER, (LPWSTR)&v, 2) == 2 && v == 932);
    CHECK(GetLocaleInfoEx(L"ar-SA", LOCALE_IREADINGLAYOUT | LOCALE_RETURN_NUMBER, (LPWSTR)&v, 2) == 2 && v == 1);
    CHECK(GetLocaleInfoEx(L"pl-PL", LOCALE_SMONTHNAME1 | LOCALE_RETURN_GENITIVE_NAMES, w, 400) && !wcscmp(w, L"stycznia"));
    CHECK(GetUserDefaultLocaleName(w, 85) && LocaleNameToLCID(w, 0) == GetUserDefaultLCID() && GetUserDefaultLangID() == LANGIDFROMLCID(GetUserDefaultLCID()));
    CHECK(GetCalendarInfoEx(L"fr-FR", CAL_GREGORIAN, NULL, CAL_SDAYNAME1, w, 400, NULL) && !wcscmp(w, L"lundi"));
    /* case */
    MAP(L"en-US", LCMAP_UPPERCASE, L"stra\u00DFe \u00E9\u0101\u03C9\u0436", L"STRA\u00DFE \u00C9\u0100\u03A9\u0416"); MAP(L"tr-TR", LCMAP_UPPERCASE | LCMAP_LINGUISTIC_CASING, L"i\u0131", L"\u0130I");
    MAP(L"tr-TR", LCMAP_LOWERCASE | LCMAP_LINGUISTIC_CASING, L"I\u0130", L"\u0131i"); MAP(L"tr-TR", LCMAP_UPPERCASE, L"i", L"I"); MAP(L"en-US", LCMAP_TITLECASE, L"hello wORLD", L"Hello World");
    MAP(L"ja-JP", LCMAP_KATAKANA, L"\u3072\u3089", L"\u30D2\u30E9"); MAP(L"ja-JP", LCMAP_HALFWIDTH, L"\u30AC\uFF21\u3000", L"\uFF76\uFF9EA "); MAP(L"ja-JP", LCMAP_FULLWIDTH, L"\uFF76\uFF9EA1", L"\u30AC\uFF21\uFF11");
    CHECK(towupper(0x44F) == 0x42F && towlower(0x100) == 0x101 && iswalpha(0x5D0) && iswupper(0x416) && !iswalpha(0x2014) && iswpunct(0x2014) && iswspace(0x3000));
    /* order */
    LT(L"en-US", 0, L"a", L"B"); LT(L"en-US", 0, L"a", L"A"); LT(L"en-US", 0, L"resume", L"r\u00E9sum\u00E9"); LT(L"en-US", 0, L"r\u00E9sum\u00E9", L"resumes"); LT(L"en-US", 0, L"9", L"a"); LT(L"en-US", 0, L"_a", L"1");
    LT(L"en-US", 0, L"coop", L"co-op"); LT(L"en-US", 0, L"co-op", L"cop"); LT(L"en-US", 0, L"a10", L"a9"); LT(L"en-US", SORT_DIGITSASNUMBERS, L"a9", L"a10"); LT(L"en-US", 0, L"", L"a");
    EQ(L"en-US", NORM_IGNORECASE, L"HeLLo", L"hello"); EQ(L"en-US", LINGUISTIC_IGNOREDIACRITIC, L"\u00E9", L"e"); EQ(L"en-US", 0, L"\u00E9", L"e\u0301"); EQ(L"ja-JP", NORM_IGNOREWIDTH, L"\uFF21", L"A");
    EQ(L"ja-JP", NORM_IGNOREKANATYPE, L"\u3072", L"\u30D2"); EQ(L"de-DE", 0, L"\u00C4", L"A\u0308");
    LT(L"de-DE", 0, L"\u00E4", L"b"); LT(L"sv-SE", 0, L"z", L"\u00E4"); LT(L"sv-SE", 0, L"\u00E5", L"\u00E4"); LT(L"sv-SE", 0, L"\u00E4", L"\u00F6"); LT(L"sv-SE", 0, L"Z", L"a\u030A"); LT(L"da-DK", 0, L"\u00E6", L"\u00F8"); LT(L"da-DK", 0, L"\u00F8", L"\u00E5");
    LT(L"es-ES", 0, L"nz", L"\u00F1a"); LT(L"es-ES", 0, L"\u00F1a", L"o"); LT(L"en-US", 0, L"\u00F1a", L"nz"); LT(L"cs-CZ", 0, L"hz", L"ch"); LT(L"cs-CZ", 0, L"ch", L"i"); LT(L"pl-PL", 0, L"lz", L"\u0142a"); LT(L"tr-TR", 0, L"\u0131", L"i"); LT(L"tr-TR", 0, L"hz", L"\u0131");
    LT(L"ru-RU", 0, L"\u0438", L"\u0439"); LT(L"ru-RU", 0, L"\u0430", L"\u044F"); LT(L"uk-UA", 0, L"\u0433\u044F", L"\u0491\u0430"); LT(L"ko-KR", 0, L"\uAC00", L"\uB098"); LT(L"zh-CN", 0, L"\u963F", L"\u5317"); LT(L"zh-CN", 0, L"\u5317", L"\u4E2D"); LT(L"zh-CN", 0, L"z", L"\u963F");
    CHECK(CompareStringOrdinal(L"\u00E4", -1, L"\u00C4", -1, TRUE) == CSTR_EQUAL && CompareStringOrdinal(L"a", 1, L"B", 1, FALSE) == CSTR_GREATER_THAN);
    int f = 0;
    CHECK(FindNLSStringEx(L"en-US", FIND_FROMSTART | LINGUISTIC_IGNORECASE, L"The Caf\u00E9 is", -1, L"CAFE\u0301", -1, &f, NULL, NULL, 0) == 4 && f == 4);
    CHECK(FindNLSStringEx(L"en-US", FIND_FROMEND, L"abcabc", -1, L"bc", -1, &f, NULL, NULL, 0) == 4 && f == 2 && FindNLSStringEx(L"en-US", FIND_ENDSWITH, L"abcabd", -1, L"bc", -1, &f, NULL, NULL, 0) == -1 && FindNLSStringEx(L"en-US", FIND_STARTSWITH, L"abcabd", -1, L"ab", -1, &f, NULL, NULL, 0) == 0);
    /* code pages */
    round_trip(1250, L"za\u017C\u00F3\u0142\u0107", 6); round_trip(1251, L"\u041F\u0440\u0438\u0432\u0435\u0442", 6); round_trip(1252, L"\u20AC\u00FC", 2); round_trip(1253, L"\u03B1\u03B2", 2); round_trip(1254, L"\u011E\u0131", 2);
    round_trip(1255, L"\u05E9\u05DC", 2); round_trip(1256, L"\u0633\u0644", 2); round_trip(1257, L"\u0105", 1); round_trip(1258, L"\u01A1", 1); round_trip(437, L"\u2554\u00E9", 2); round_trip(850, L"\u00D8", 1); round_trip(866, L"\u0416", 1);
    round_trip(932, L"\u65E5\u672C\uFF76a", 6); round_trip(936, L"\u4E2D\u6587", 4); round_trip(949, L"\uD55C\uAE00", 4); round_trip(950, L"\u7E41\u9AD4", 4); round_trip(28605, L"\u20AC", 1);
    CPINFO ci;
    BOOL used;
    char b[20];
    CHECK(GetCPInfo(932, &ci) && ci.MaxCharSize == 2 && ci.LeadByte[0] == 0x81 && ci.LeadByte[1] == 0x9F && IsDBCSLeadByteEx(932, 0x83) && !IsDBCSLeadByteEx(1252, 0x83));
    CHECK(WideCharToMultiByte(1252, 0, L"\u0416x", 2, b, 20, NULL, &used) == 2 && used && b[0] == '?' && b[1] == 'x' && !MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, "\x83", 1, w, 400) && GetLastError() == ERROR_NO_UNICODE_TRANSLATION);
    CHECK(!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, L"\xD800", 1, b, 20, NULL, NULL) && GetLastError() == ERROR_NO_UNICODE_TRANSLATION && GetACP() == 65001);
    /* normalisation, host names */
    CHECK(NormalizeString(NormalizationD, L"\u1E69\uAC01", 2, w, 400) == 6 && !memcmp(w, L"s\u0323\u0307\u1100\u1161\u11A8", 12) && NormalizeString(NormalizationC, L"s\u0307\u0323\u1100\u1161\u11A8", 6, w, 400) == 2 && w[0] == 0x1E69 && w[1] == 0xAC01);
    CHECK(NormalizeString(NormalizationKC, L"\uFB01\u2460", 2, w, 400) == 3 && !memcmp(w, L"fi1", 6) && IsNormalizedString(NormalizationC, L"\u00E9", 1) && !IsNormalizedString(NormalizationC, L"e\u0301", 2));
    is(IdnToAscii(0, L"B\u00FCcher.example", -1, w, 400), w, L"xn--bcher-kva.example", __LINE__); is(IdnToUnicode(0, L"xn--bcher-kva.example", -1, w, 400), w, L"b\u00FCcher.example", __LINE__);
    is(IdnToAscii(0, L"\u4F8B\u3048.\u30C6\u30B9\u30C8", -1, w, 400), w, L"xn--r8jz45g.xn--zckzah", __LINE__); CHECK(!IdnToUnicode(0, L"xn--\u00E9", -1, w, 400) && !IdnToAscii(0, L"a..b", -1, w, 400));
    printf("%d checks, %d failed\nRESULT locales %s\n", all, bad, bad ? "FAILED" : "OK");
    return bad != 0;
}
