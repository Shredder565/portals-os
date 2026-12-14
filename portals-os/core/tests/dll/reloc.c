/* reloc1.dll / reloc2.dll: the same code built twice with the same
 * preferred base (build.sh), so the second one must be relocated. A table
 * of pointers (absolute addresses: base relocations) has to point into the
 * image wherever it lands. */
#include <windows.h>
#include <string.h>
static const char *words[] = { "alpha", "beta", "gamma" };
static int (*fn)(const char *, const char *) = strcmp;
static int counter = 5;
static int *pcounter = &counter;
__declspec(dllexport) int rel_check(void)
{
    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (const char *)&words, &self);
    MEMORY_BASIC_INFORMATION m;
    VirtualQuery(words[1], &m, sizeof m);
    if ((char *)m.AllocationBase != (char *)self) return 0;
    if (fn(words[2], "gamma") != 0) return 0;
    return ++*pcounter;
}
__declspec(dllexport) const char *rel_name(void) { return words[0]; }
