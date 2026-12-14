/* dly.dll: imported by fwd.dll with a delay-load import (loaded on first call) */
#include <windows.h>
__declspec(dllexport) int dly_mul(int a, int b) { return a * b; }
