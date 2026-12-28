/* gpu3d.c - portalsgpu.dll: the graphics card's system call for opengl32.dll, d3d9.dll and d3d11.dll (see ../gpu3d_abi.h). */
#include "../../../src/user/user.h"
#include "../gpu3d_abi.h"
USER_SYSCALL(NtGpu3d, 0x1E40);
_Static_assert(GPU3D_SYS == 0x1E40, "gpu3d system call number");
static long long WINAPI PortalsGpuCall(int op, u64 a, u64 b, u64 c) { return (long long)KCALL(NtGpu3d, KA(op), a, b, c); }
static const export_t gpu3d_exports[] = { { "PortalsGpuCall", (void *)PortalsGpuCall }, { NULL, NULL } };
USER_DLL(gpu3d, "portalsgpu.dll", gpu3d_exports);
