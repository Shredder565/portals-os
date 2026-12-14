/* fwd.dll: forwarded exports (fwd.def: to tdll.dll by name and by ordinal,
 * to the built-in kernel32) and a delay-load import of dly.dll. */
#include <windows.h>
int dly_mul(int a, int b);                 /* from libdly_delay.a (dlltool -y) */
int fwd_delay(int a, int b) { return dly_mul(a, b); }
