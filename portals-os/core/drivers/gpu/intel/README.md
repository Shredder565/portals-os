# 3D on Intel graphics: the Gen9 backend

> [!WARNING]
> **Never run on real hardware.** No Intel GPU was available, and QEMU cannot
> emulate one. It is off by default. Everything below "Tests" shows that the
> parts agree with each other, with the documentation as we read it, and with
> decoders other people wrote - not that a GPU accepts it.

OpenGL (`opengl32.dll`) and Direct3D (`d3d9.dll`, `d3d11.dll`) programs drawn by
the graphics card instead of the CPU, on **one** generation: Gen9 - Skylake,
Kaby Lake, Coffee / Whiskey / Amber Lake, Comet Lake (6th to 10th generation
Core with a `UHD/HD Graphics 5xx/6xx`; the device ids in `intel_ids.c`). The
display part of this folder (modes, page flips, cursor) is described in
`../README.md`; this file is about the render engine.

Written from Intel's public "Skylake Graphics Programmer's Reference Manual".
That manual could not be downloaded where this was developed, so facts (field
positions, workaround registers) were checked against Mesa's descriptions of
the hardware; no code of Mesa or of the Linux driver was copied.

## How it fits together

| Part | Where | What it does |
| --- | --- | --- |
| Driver behind `drv.h` | `win32/opengl/src/gen9_drv.c` | images, textures, state blocks and draws -> command batches; per-draw and permanent fallback to the software rasteriser |
| Shader compiler | `win32/opengl/src/gen9_comp.c`, `gen9_eu.h` | shader IR -> EU machine code: SIMD8 vertex, SIMD8 + SIMD16 fragment kernels, linear-scan register allocation with spilling, control flow, discard, sampler / render target / URB / scratch messages |
| Tiling | `win32/opengl/src/gen9_tile.c` | Y-tiled (and W-tiled stencil) memory from the CPU |
| Choice of driver | `win32/opengl/src/gen9_sys.c` | asks the kernel; anything missing -> software, as before |
| System call | `win32/gpu3d/` | `GPU3D_SYS` 0x1E40, `portalsgpu.dll` |
| Kernel | `drivers/gpu/intel/intel_gt.c`, `intel_gt.h` | forcewake, workarounds, execlist submission, page tables, buffers, fences, interrupts, hang detection, reset, `gpu3d` shell command |

**Submission.** Gen9 takes work as execlists: a context descriptor written to
ELSP. One context per process, one request at a time over all processes, and the
next one only after the engine reported the previous context as saved. The
kernel's ring commands invalidate the TLBs and caches, start the program's batch,
flush, write a sequence number (the fence) and interrupt. Waiting uses the
interrupt when display interrupts work and looks every 2 ms anyway.

**Isolation: per-process page tables, not command checking.** A program can
change a batch at any moment, also after a check, so a check proves nothing.
Instead the hardware confines it: all its addresses go through 4-level page
tables that map only its own buffers (everything else leads to a scratch page of
its own), and its batches run non-privileged, so commands that would reach
registers, the global GTT or the display become no-ops. The kernel checks that a
batch lies in one of the process's buffers, zeroes new buffers, and frees pages
only when the GPU is done with them. What remains is trust in the GPU's own
privilege check and a process's ability to hang the engine (below). There is no
IOMMU set-up.

**When it goes wrong.** A batch that is not finished after 2.5 s: the registers
are logged, the engine is reset, the process's context is lost. The backend then
copies its images out of the (ordinary) memory and goes on in software: one
broken frame. After four hangs, or when a reset fails, the GPU is not used
until `gpu3d on`. A draw the hardware path cannot do is drawn by the software
rasteriser on copies of the images, and the program does not notice.

**Frames.** A window's shared surface (`win32/gui/kernel/share.c`) is mapped into
the process's GPU page tables and drawn into directly (linear); presenting is the
same flip as with the software rasteriser, after waiting for the GPU.

**Standby** is refused as before: the driver registers no `pm_dev`.

## Switching it on

`gpu3d` (status), `gpu3d on`, `gpu3d off`, `gpu3d regs` in the shell. The choice is
kept in `HKLM\SOFTWARE\Portals\Graphics`, value `Gpu3D` (DWORD, 1 = on), and holds
for programs started afterwards. `PGL_GPU=0` in a program's environment keeps that
program in software. While it is off no register of the render engine is touched.

## What is drawn by the GPU, and what is not

On the GPU: all primitive types (as point, line and triangle lists), fixed
function, GLSL and Direct3D shaders, depth, stencil (two-sided), blending with all
factors and equations, logic ops, colour mask, alpha test, scissor, culling,
polygon mode, polygon offset, clip planes, flat / two-sided colours, point sprites,
1D / 2D / cube / rectangle textures with mipmaps, all filters and wrap modes,
border colours and shadow comparison, up to 8 render targets, render to texture,
clears.

Goes to the software rasteriser: a texture unit used with another texture type
or an incomplete chain with odd sizes, a shadow sampler without comparison,
explicit derivatives on cube maps, points over 255 pixels, more than 32
varyings or 16 textures per stage, programs whose inputs do not fit the
registers.

Not done: hierarchical depth and colour compression (HiZ, CCS), fast clears,
compressed texture formats (the front ends hand over decoded BGRA8 images; the
driver interface has no compressed format yet), 3D and array textures (nor has
the software rasteriser), queries, multisampling, native instancing, anisotropic
filtering, asynchronous presenting (every flush waits for the GPU), GPU frequency
control (it runs at whatever the firmware left), letting the GPU sleep while a 3D
program is open (battery), other generations. DXGI still calls the adapter
"Portals software rasteriser".

## Tests

`tests/gpu/gen9/run.sh` (host, about 4 minutes; in `test.sh`'s extra section) and
the engine part of `tests/gpu/intel/run-host.sh`:

* **The kernel driver** on a register-level fake of the engine
  (`tests/gpu/intel/fake_gt.c`: forcewake, reset, ELSP and the status buffer, context
  images read through the GGTT, the ring, the page walk): 85 checks - nothing
  touched while off, 600 requests with and without interrupts, two processes that
  cannot reach each other, stray and privileged accesses, buffers freed under a
  running batch, process exit in the middle of one, hangs, reset, giving up, a GPU
  that does not wake up / reset / run.
* **An interpreter** (`tests/gpu/gen9/sim.c`, sharing nothing with the
  backend) executes the real batches and EU code: vertex fetch, clipper, setup,
  rasteriser, sampler, depth / stencil, blending, all from the packets. It also
  complains about what the manual forbids (missing flushes, bad regions, wrong
  lengths, stale constants ...).
  * 4160 single-instruction programs and 3 x 600 random programs with nested
    control flow (SIMD16, SIMD8, SIMD8 spilling) against the IR interpreter.
  * the 20 OpenGL scenes: 294 draws, all on the GPU path; at most one step of 255
    from the software rasteriser on 18 of them (mipmaps differ where the
    software switches filters at LOD 0.5; fog on 11 edge pixels), and
    inside the limits against Mesa llvmpipe. The three demos. Again with 40
    registers (spilling) and with 24 (a third of the draws in software).
  * the same scenes through the kernel driver's system calls and page tables: the
    same image files, also when drawn straight into a shared window surface; and
    with a GPU that hangs halfway.
  * the 13 Direct3D 9 / 11 scenes under Wine.
* **Deliberate mistakes** (`mutate.sh`, `GEN9_MUTATE=1`): eight wrong bits or missing steps put
  into the backend one at a time; the interpreter or the pictures show each of them.
* **Decoders we did not write** (`external.sh`): every kernel through Intel's
  `iga64` and back to the same bytes (Ubuntu: `apt-get install libigc-tools`);
  every kernel accepted by Mesa's EU validator for a Skylake, a Kaby Lake and a
  Coffee Lake id; every packet and state structure against Mesa's `gen90.xml` (no
  bit outside a documented field). The last two need `MESA_SRC` and `MESA_BUILD`, see
  the script; they are skipped otherwise.

What these cannot show: timing, caches, hazards between pipeline stages, power
management, arbitration, the accuracy of the EU's math functions, how lines are
rasterised, and any place where our reading of the manual is wrong the same way
in the backend and in the interpreter.

## Confidence, part by part (for real hardware)

| part | confidence | why / what could be wrong |
| --- | --- | --- |
| EU instruction encoding | high | two independent decoders and a validator agree |
| packet and state layouts | high | checked field by field against descriptions used on hardware |
| tiling, mip layout, W-tiled stencil | medium-high | standard layouts; written twice, but by the same author |
| message descriptors, payload order (sampler, render target, URB) | medium-high | recognised by `iga64`; the order inside payloads is only checked by our own interpreter |
| thread payloads (barycentrics, setup data, push constants) | medium | from the documentation; SIMD16 order is the likeliest slip |
| forcewake, MMIO, global GTT | medium-high | simple; the display part uses the same GGTT |
| execlists, context image, status buffer | medium | the register list and offsets are well known; subtle ordering rules are not testable here |
| page tables, PAT, MOCS | medium | wrong attributes would show as stale or corrupted pixels |
| workarounds | medium-low | the list for a plain 3D context; per-context batch buffers (needed for preemption) are left out, steppings are not told apart |
| cache flushes between passes | medium | conservative (full stalls), but render-to-texture is where errors would show |
| L3 / URB partition | medium | the default 3D split; GT1 and GT3/GT4 sizes come from a table |
| hang detection and engine reset | medium | the sequence is short; a hang of the whole chip is not handled |
| speed | low | no HiZ, a wait per frame, no frequency control: possibly slower than hoped, on small windows even than the CPU |

Overall: the self test (an empty request) has a fair chance on the first try,
the first triangle perhaps even odds. The useful result of a first run is the log.

## Trying it on a real PC

Only on a machine you can afford to reset, with nothing unsaved on it. A serial
console helps; otherwise photograph the screen.

1. Boot from the USB stick **with 3D still off**. Check that the `[gpu] intel0:` line
   names a 6th to 10th generation GPU and that the desktop works (`desktop`).
   Back in the shell, type `gpu3d`. Expected:
   `gpu3d: Intel Kaby Lake GT2, switched off (the default); not started yet`
2. `gpu3d on`. This wakes the engine, resets it and runs an empty request. Expected:
   `[gpu] Gen9 3D: Kaby Lake GT2 ready: execlists, per-process page tables, interrupts ...`
   ("polled" instead of "interrupts" is fine). If it says
   `switched on, but it is not used: ...`, nothing else changes: programs draw in
   software. Send step 5.
3. Start the desktop and a small OpenGL program (`gl33.exe`, `glcube.exe`, `gears.exe` or
   `d3d9cube.exe` from the tests; copy them to `\PORTALS\APPS`). Expected: the same picture as
   with `gpu3d off`; `glGetString(GL_RENDERER)` is
   `Portals GL (Intel Kaby Lake GT2, Gen9)`; `gpu3d` shows the program's pid and a
   growing number of requests.
4. If the picture is wrong, freezes for 2-3 seconds and goes on (that is the
   fallback), or stays black: `gpu3d`, `gpu3d regs`, then `gpu3d off` and start the
   program again to compare. If the whole machine freezes, power it off; when 3D
   was left on, `gpu3d off` before starting any 3D program after the next boot.
5. Send back: the PC's model and processor, all `[gpu]` lines of the log (a hang prints
   ACTHD, IPEHR, INSTDONE and page faults), the output of `gpu3d`, `gpu3d regs`, `intelgpu regs`, a photo
   of the wrong picture beside the right one, and which program it was.

What the first failures would mean: *does not wake up* - forcewake registers;
*does not run commands* - context image or ELSP (compare CSB and RING_* in `gpu3d regs`);
*page fault* - page tables or an address the backend computed; *a hang with IPEHR
7B000005* (3DPRIMITIVE) - a state packet or shader; *a picture with
stripes or blocks* - tiling or missing cache flushes.
