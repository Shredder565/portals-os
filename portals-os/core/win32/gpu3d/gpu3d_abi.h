/*
 * gpu3d_abi.h - rendering on the graphics card from user mode: system call
 * GPU3D_SYS (op, a, b, c).
 *   Kernel: drivers/gpu/intel/intel_gt.c (Intel Gen9). User: user/gpu3d.c
 *   (portalsgpu.dll: PortalsGpuCall), used by win32/opengl/src/gen9_sys.c.
 *
 * A process opens the GPU and gets an address space of its own on it (page
 * tables that only map this process's buffers). Buffers are pages of RAM the
 * kernel owns, zeroed, mapped into the process and into that address space;
 * their GPU address (below 4 GB) never changes. A batch is commands in such
 * a buffer; the hardware runs it as "non-privileged".
 * Every op returns 0 or a positive value on success, a negative GPU3D_E_* else.
 */
#ifndef PORTALS_GPU3D_ABI_H
#define PORTALS_GPU3D_ABI_H
#define GPU3D_SYS 0x1E40
#define GPU3D_VERSION 1
enum {
    GPU3D_INFO,          /* (gpu3d_info *): what is there, whether it is switched on */
    GPU3D_OPEN,          /* (): this process's context (one per process; opening again counts up) */
    GPU3D_CLOSE,         /* (): waits for the GPU, frees every buffer with the last close */
    GPU3D_BO_CREATE,     /* (bytes, gpu3d_bo *) */
    GPU3D_BO_FREE,       /* (handle): the memory goes when the GPU is done with it */
    GPU3D_BO_WRAP,       /* (address, bytes, gpu3d_bo *): a window's shared surface (GdiSurfaceCreate) of this process */
    GPU3D_SUBMIT,        /* (gpu address, bytes, u64 *fence) */
    GPU3D_WAIT           /* (fence, milliseconds): 1 done, 0 not yet */
};
enum { GPU3D_E_OFF = -1,         /* no supported GPU, or switched off (gpu3d on) */
       GPU3D_E_PARAM = -2, GPU3D_E_NOMEM = -3,
       GPU3D_E_LOST = -4 };      /* this context's work hung the GPU, or the GPU does not come back: draw in software from now on */
typedef struct gpu3d_info {
    unsigned int version, on, usable, gfx_ver, device_id, gt, vs_threads, ps_threads, urb_kb;     /* gt: 1..4 */
    char name[48];               /* "Intel Skylake GT2" */
    char why[80];                /* not usable: the reason */
} gpu3d_info;
typedef struct gpu3d_bo { unsigned int handle, gpu; unsigned long long cpu; unsigned int size, pad; } gpu3d_bo;
#endif
