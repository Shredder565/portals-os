# Portals GL: OpenGL on Portals Core, and the 3D pipeline under Direct3D (graphics milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

`opengl32.dll` (and a small `glu32.dll`) of our own: WGL, the OpenGL 1.x fixed
function pipeline, GLSL shaders (GL 2.1 and the 3.3 core profile subset
below) with our own GLSL compiler, on a multi-threaded tile rasteriser. It is
software by default; the pipeline sits behind a driver interface (`src/drv.h`),
and a first GPU backend implements it for Intel Gen9 graphics (off by default,
never run on real hardware: `../../drivers/gpu/intel/README.md`).

The same pipeline (`src/`: shader IR, driver interface, software backend) is
what `d3d9.dll` (`../d3d9/README.md`) and `d3d11.dll` + `dxgi.dll`
(`../d3d11/README.md`) render with: they are front ends like `gl_*.c`.

## Layout

| Path | What it is |
| --- | --- |
| `src/gl_*.c`, `gl_ctx.h` | **The GL front end**: state, objects, errors, client arrays, pixel formats, display lists; `gl_ff.c` turns fixed-function state into GLSL |
| `src/glsl_pp.c`, `glsl_parse.c`, `glsl_gen.c`, `glsl.h` | **The GLSL compiler**: preprocessor, parser + type checker, IR generation with inlining, linker |
| `src/ir.h` | **The shader IR** (what a backend receives) |
| `src/drv.h` | **The driver interface** |
| `src/sw_drv.c`, `sw_exec.c`, `sw_jit.c`, `sw_tex.c`, `sw.h` | **The software backend**: vertex processing, clipping, binning, tile rasteriser with hierarchical depth, IR interpreter, x86-64 JIT, texture sampling |
| `src/gen9_drv.c`, `gen9_comp.c`, `gen9_eu.h`, `gen9_tile.c`, `gen9.h` | **the Intel Gen9 backend**: command batches, the IR -> EU compiler, tiling |
| `src/gen9_sys.c` | `pgl_driver_create()`: the graphics card if the kernel offers it (`gpu3d on`), else software |
| `src/ir_build.c`, `ir_build.h` | building IR and linked programs without the GLSL compiler (the Direct3D byte-code translators) |
| `src/winchain.h` | a window's colour buffers and how a frame reaches the compositor (shared window surfaces), for wgl.c, d3d9.dll and d3d11.dll |
| `src/dxt.h` | S3TC / DXT / BC1-3 block decoding (d3d9.dll, d3d11.dll) |
| `src/plat_win32.c`, `plat_posix.c`, `pgl.h`, `pgl_util.c` | threads / time (Win32 on Portals, pthreads on the build host), float math, printf |
| `src/glenums.h` | the `GL_*` values, extracted from the Khronos headers (MIT) |
| `wgl/wgl.c` | WGL: pixel formats, contexts, the window's buffers, SwapBuffers, wglGetProcAddress, WGL extensions |
| `glu/glu.c` | glu32.dll: gluPerspective, gluLookAt, gluOrtho2D, gluProject/UnProject, gluPickMatrix, gluBuild2DMipmaps, gluScaleImage, quadrics (sphere, cylinder, disk) |
| `tools/mkexports.py` | collects the `PGLAPI` functions: prototypes, the wglGetProcAddress table, `opengl32.def` |
| `../../tests/opengl/` | tests: `conf/` (host conformance against Mesa, GLSL unit tests), `apps/` (demo programs), `gl-test.py`, `run.sh` |

`build.sh` builds `out/system/opengl32.dll` (about 730 KB) and `glu32.dll`
(26 KB) with mingw-w64 like any Windows DLL; the images carry them in
`C:\PORTALS\SYSTEM`. Everything in `src/` is portable C11: the same files are
built for the build host by `tests/opengl/conf/build.sh`.

## How a frame gets on the screen

1. The program links against `opengl32.dll` / `gdi32.dll` as on Windows.
   gdi32's `ChoosePixelFormat`, `DescribePixelFormat`, `SetPixelFormat`,
   `GetPixelFormat` and `SwapBuffers` (`win32/gui/user/gdi32.c`) forward to
   `wglChoosePixelFormat` ... `wglSwapBuffers` in opengl32.dll, loaded on first
   use. Two pixel formats: RGBA8 + 24-bit depth + 8-bit stencil, double or
   single buffered. The format and the buffers belong to the window
   (`WindowFromDC`, new in user32: `NR_ObjInfo` op 2 in the kernel's gdi.c).
2. `wglMakeCurrent` gives the context the window's buffers: two driver images
   of the client area's size (BGRA8, D24S8), row 0 at the bottom like a
   bottom-up DIB, so no flips anywhere.
3. `SwapBuffers` flushes the driver and **flips**: a double-buffered window
   has two colour buffers that are *shared window surfaces* (`src/winchain.h`
   on top of `win32/gui/kernel/share.c`: kernel pages mapped into the
   process). The rasteriser renders straight into the one that is not on the
   screen; the flip (one system call, `GdiSurfaceFlip`) makes it the one the
   compositor reads for the window's client area and marks it dirty - no
   pixel is copied on the way to the compositor. The next frame goes to the
   other buffer, so the back buffer holds the frame before the last one after
   a swap (the pixel format says `PFD_SWAP_EXCHANGE`). Where that cannot be
   done - a window with child windows or a layered one (the kernel copies the
   buffer into the window's surface instead, as before), a single-buffered
   format, a bitmap, `PGL_SHARE=0`, or a gdi32 without `GdiSurface*` - the
   frame goes through `SetDIBitsToDevice` as in milestone 1. With a swap
   interval (`wglSwapIntervalEXT`, default 1) the call then sleeps to the
   next multiple of 1/60 s since the previous swap - the compositor's pace;
   there is no real vertical sync in the display drivers yet.
4. Resizing: the buffers are re-created for the new client size at
   `glViewport`, `SwapBuffers` and `wglMakeCurrent`, so a program that calls
   `glViewport` in `WM_SIZE` just works. Single-buffered formats present at
   `glFlush`/`glFinish`.

## What works

* **WGL**: `wglCreateContext`, `wglMakeCurrent`, `wglDeleteContext`,
  `wglGetCurrentContext/DC`, `wglShareLists`, `wglGetProcAddress` (every
  function, also under its `ARB`/`EXT` name), `wglSwapBuffers`,
  `wglCreateContextAttribsARB` (versions up to 3.3, core or compatibility
  profile), `wglChoosePixelFormatARB`, `wglGetPixelFormatAttribiv/fvARB`,
  `wglGetExtensionsStringARB/EXT`, `wglSwapIntervalEXT`.
* **OpenGL 1.x** (477 functions): immediate mode (all `glVertex/Color/Normal/
  TexCoord/MultiTexCoord` forms), vertex arrays, `glInterleavedArrays`,
  `glArrayElement`, display lists (also `glDrawArrays/Elements` compiled into
  them), matrix stacks, lighting (8 lights: directional, positional, spot,
  attenuation, local viewer, two-sided, separate specular), materials,
  `GL_COLOR_MATERIAL`, flat/smooth shading, fog (linear, exp, exp2, fog
  coordinates), textures 1D/2D/cube/rectangle with mipmaps and all filters
  and wrap modes, every base format (alpha, luminance, intensity, RGB, RGBA,
  depth), texture environments (modulate, replace, decal, blend, add, combine
  with all its modes incl. DOT3) on 8 units, texture matrices, `glTexGen`
  (object/eye linear, sphere map, reflection map, normal map), user clip
  planes, blending (all factors and equations, separate, constant colour),
  alpha / depth / stencil tests (two-sided stencil, wrap), scissor, colour
  and depth masks, logic ops, polygon offset, culling, polygon mode
  (line/point), wide lines and points, point sprites, `glReadPixels`,
  `glDrawPixels` (zoom, alpha test, blend), `glCopyPixels`,
  `glCopyTexImage/SubImage`, `glGetTexImage`, pixel store, `glPushAttrib`/
  `glPopAttrib`, `glGet*`, `glRasterPos`/`glWindowPos`.
* **OpenGL 2.x / 3.3**: buffer objects (`glMapBuffer(Range)`), vertex array
  objects, generic attributes, instancing (`glDrawArraysInstanced`,
  `glVertexAttribDivisor`, `gl_InstanceID`), base-vertex draws, shader and
  program objects (2.0 names and `ARB_shader_objects` names), uniforms incl.
  arrays, structs and all matrix sizes, `glBindAttribLocation`,
  `glBindFragDataLocation`, framebuffer objects (textures, cube faces,
  renderbuffers, depth/stencil, several colour attachments with
  `glDrawBuffers`), `glBlitFramebuffer`, `glGenerateMipmap`, depth textures
  with shadow comparison, `glGetStringi`. `GL_RENDERER` is "Portals GL
  (software rasteriser, SSE2)"; `GL_VERSION` "2.1 Portals GL 0.1", or "3.3
  (Core Profile) ..." for contexts made with `wglCreateContextAttribsARB`.
* **GLSL** 1.10 - 3.30: see below.

Not yet (honestly): 3D and array textures, compressed textures, sRGB and float
/ integer framebuffers (everything renders to RGBA8), multisampling, uniform
blocks, transform feedback, geometry shaders, sampler objects, occlusion
queries (stubs that report "passed"), primitive restart, line stipple and
polygon stipple, anti-aliased lines/points, evaluators, the accumulation
buffer, `glBitmap` / `wglUseFontBitmaps` (text), selection and feedback
(`glRenderMode` only accepts the calls and draws nothing), several shader
objects per stage in one program, two contexts rendering at the same time on
different threads (one driver per process), the contents of the back buffer
after `SwapBuffers` (exchanged, not copied: see above). A context that asks for 3.3 gets
what is listed above, not all of 3.3.

## The GLSL compiler

Ours, no Mesa/glslang code. `glsl_compile()` runs:

* **Preprocessor** (`glsl_pp.c`): comments, line continuation, `#version`
  (110-460 accepted, profile), `#define` object and function-like with `##`,
  `#undef`, `#if/#ifdef/#ifndef/#elif/#else/#endif` with expressions and
  `defined`, `#line`, `#error`, `#extension`/`#pragma` (ignored),
  `__LINE__`, `__VERSION__`, `GL_core_profile`.
* **Parser and type checker** (`glsl_parse.c`): `float/int/uint/bool`,
  vectors, matrices of every size, 1D arrays, structs, samplers (1D, 2D, 3D,
  cube, rect, shadow); `uniform`/`attribute`/`varying`/`in`/`out`/`inout`/
  `const`, `flat`/`noperspective`, `layout(location = n)`, precision
  qualifiers; functions with overloads and `in/out/inout` parameters; `if`,
  `for`, `while`, `do`, `switch`, `break`, `continue`, `return`, `discard`;
  all operators with the vector/matrix rules, swizzles, constructors (also
  arrays and structs), implicit int -> float conversion; constant folding;
  about 90 built-in functions (trigonometry, exponentials, `mix`, `clamp`,
  `smoothstep`, geometry, matrix functions incl. `inverse`, relational,
  `texture*` in the old and new spellings, `texelFetch`, `textureSize`,
  derivatives); the compatibility built-ins (`gl_ModelViewProjectionMatrix`,
  `gl_NormalMatrix`, `gl_LightSource[]`, `gl_FrontMaterial`, `gl_Fog`,
  `gl_TexCoord[]`, `ftransform()` ...) are themselves declared in GLSL.
  Errors are reported as `ERROR: 0:LINE: message` (the info log).
* **IR generation** (`glsl_gen.c`): every call is inlined; structured control
  flow is kept; a peephole writes results straight into variables.
* **Linker**: one uniform storage for both stages (vec4 slots; struct members
  and array elements flattened for `glGetUniformLocation("l[1].pos")`),
  attribute locations, varyings matched by name, fragment outputs.

Not yet: interface blocks, arrays of arrays, `uint` semantics beyond 2^24 and
bit patterns (`floatBitsToInt`), `textureOffset`, `gl_ClipVertex`,
function prototypes whose body lives in another shader object.

## The shader IR (`src/ir.h`)

A vector register machine in the style of ARB programs: each register is four
floats; an instruction writes the components in its mask and reads each source
through a swizzle, optionally negated or absolute. Integers and booleans are
floats. About 95 opcodes: arithmetic, comparisons, `DP2/3/4`, `MATINV`,
derivatives, indexed loads/stores for run-time array indexes, texture ops
(`TEX`, `TXB`, `TXL`, `TXD`, `TXF`, `TXS`), and structured control flow
(`IF/ELSE/ENDIF`, `LOOP/ENDLOOP`, `BRK`, `BRKIF`, `CONT`, `FUNC/RET/ENDFUNC`,
`KILL`). A program's register file is: inputs, uniform slots it reads
directly, constants, temporaries. `ir_dump()` prints it.

Fixed-function GL never reaches a backend as such: `gl_ff.c` writes a GLSL
1.20 vertex and fragment shader for the current state (lighting per enabled
light, texture environments per unit, texgen, fog, clip planes), caches it
(64 entries, keyed by the state that shapes the code) and it goes through
the same compiler. **A backend only ever sees IR.**

## The driver interface (`src/drv.h`)

`pgl_driver` is a table of functions; `sw_driver_create()` returns the
software one. The model is that of a modern GPU API:

| Object / call | What it is |
| --- | --- |
| `image_create(w, h, fmt)`, `image_write`, `image_read`, `image_map` | 2D pixel storage owned by the driver: a texture level or cube face, a renderbuffer, a window's buffer. `PGL_FMT_BGRA8` or `PGL_FMT_D24S8`. `image_map` is optional (GPU: NULL, readback is used) |
| `image_wrap(w, h, fmt, pixels)` | optional: an image over memory the caller owns - a window surface shared with the compositor (a GPU backend imports its scan-out buffer here, or leaves it NULL and the frame is copied) |
| `texture_create(target)`, `texture_set_image(tex, face, level, image)` | a set of images to sample from |
| `program_create(glsl_program *)` | a linked pair of IR programs + uniform layout, attribute map (`vs_in`), varying map, fragment outputs |
| `pgl_draw_state` | **one immutable state block per draw**: framebuffer images, viewport, scissor, rasteriser state, depth/stencil, alpha test, blend, logic op, colour mask, the program, the uniform values (vec4 slots), texture bindings with their sampler state. Two bits make it serve Direct3D as well: `clip_z01` (clip space z in [0, w]) and `flat_first` (flat shading takes the first vertex); a negative `vp_h` flips y (Direct3D front ends store images top row first) |
| `draw(state, pgl_draw)` | one command: primitive mode, count, optional 32-bit indices, and **unshaded** vertex streams (one `float[4]` stream or one constant per attribute source: generic 0-15 and the conventional arrays). The backend runs the vertex program |
| `clear(state, what, colour, depth, stencil, mask)` | honours scissor and write masks |
| `flush()` | execute everything queued, return when done |

Backends may queue: the software one keeps a **command buffer per frame** (an
arena of state blocks, shaded vertices and set-up triangles, binned per tile)
and executes it at `flush()`; writes and reads of an image, and deleting
anything, flush first. The front ends convert client vertex data to the
float streams, client pixels to BGRA8 / D24S8, and keep all API semantics
(objects, errors, completeness, display lists; Direct3D's state blocks, lost
devices, reference counts).

### What a hardware backend must implement

No emulated GPU with 3D is available where this is developed (virgl needs a
host render node, Intel Gen is not emulated). The Gen9 backend was therefore
written against an interpreter of its own output (`tests/gpu/gen9`); it needed
nothing the interface does not have. The interface is the contract; after this
milestone it carries everything three front ends need - OpenGL 1.x-3.3,
Direct3D 9 (fixed function and shader models 1-3) and Direct3D 11 (shader
models 4-5) all reach a backend as the same five things:

1. **Images and textures** as GPU resources: `image_create` (BGRA8, D24S8;
   render target, depth buffer or texture level - the same object can be all
   three over its life, as with a Direct3D render-target texture),
   `image_write` / `image_read` as upload and read-back (they order
   themselves against queued draws), `texture_create` / `texture_set_image`
   to group levels and cube faces. `image_map` may be NULL. Sampler state
   arrives per draw in `pgl_draw_state.samp[]` (filters, wraps, LOD range and
   bias, base / max level, border colour, depth comparison), not as objects.
2. **Programs**: `program_create(glsl_program)` gets two IR programs
   (`ir.h`) plus the tables that connect them: vertex inputs (`vs_in`:
   register <- attribute source), varyings (`vary`: vertex register ->
   interpolated slot, flat / noperspective / colour flags), fragment inputs
   (`fs_in`, incl. `gl_FragCoord`, facing, point coordinate), outputs
   (`pos_reg`, `psize_reg`, clip distances, `color_reg[8]`, `depth_reg`) and
   the uniform layout (vec4 slots; `ubc`: register <- slot per draw). The IR
   is a structured vector register machine: translate it to the GPU's shading
   language or machine code (TGSI / NIR text for virgl, EU code for Intel).
   Two families of opcodes exist: the float ones (GLSL, Direct3D 9: integers
   and booleans are floats) and the raw-bits ones (`IR_IADD` ... `IR_MOVC`,
   `PGL_TEX_INTCOORD`: Direct3D 10+ integers and comparison masks in the same
   registers). A backend that cannot run a program returns NULL and the
   front end reports a failed link / shader creation.
3. **Pipeline state** from `pgl_draw_state`: it is plain data - hash it into
   pipeline state objects. Everything is in GL's vocabulary (`GL_LESS`,
   `GL_SRC_ALPHA`, `GL_REPEAT` ...) whatever the front end. Conventions a
   backend must honour: `clip_z01`, `flat_first`, the sign of `vp_h`,
   `front_ccw` in the framebuffer's own row order, the top-left fill rule
   (in the framebuffer's coordinates: left and lower-y edges inclusive),
   pixel centres at .5 (Direct3D 9's half-pixel offset is already in the
   viewport the front end passes), `depth_clamp`, polygon offset in units of
   2^-24, one blend state for all colour targets.
4. **Draws**: `draw(state, pgl_draw)` with **unshaded** vertex streams (one
   `float[4]` stream or one constant per attribute source; integer
   attributes of Direct3D 10+ are bit patterns in those floats), optional
   32-bit indices, `vertex_id_base` and `instance_id`. The streams and the
   uniform array are only valid during the call: upload or copy them.
   Instancing is one `draw` per instance today (the per-instance attributes
   are the constants); a backend that wants native instancing needs an
   extension of `pgl_draw` (see Next). `clear` honours scissor and write
   masks. `flush` returns when everything is on the images.
5. **Present**: either implement `image_wrap` over the buffers of
   `winchain.h` (the compositor then reads what the GPU rendered: the buffer
   must be CPU-readable, or the compositor grows a GPU path), or leave it
   NULL and the frame is read back and copied.

## The software backend

* **Vertex stage**: the vertex program runs on 16 vertices at a time.
* **Primitive assembly**: all GL primitive types; quads are split along the
  0-2 diagonal (as llvmpipe does on its fast path), lines and points become
  two triangles; polygon mode line/point; flat shading by provoking vertex.
* **Clipping** in clip space against the frustum and up to 8 user planes
  (Sutherland-Hodgman, interpolating from the inside vertex).
* **Setup**: window coordinates snapped to 1/256 pixel; edge functions in
  64-bit integers with the **top-left rule** (in GL's y-up coordinates: left
  and bottom edges are inclusive - pixel-exact with Mesa in the fill tests);
  barycentric planes in double precision; polygon offset.
* **Binning**: each triangle goes to the 64x64 pixel tiles its bounding box
  touches (scissor and framebuffer clipped). Clears are binned too.
* **Rasterising**: `flush()` runs the tiles on all CPUs (`plat_parallel`:
  one worker thread per CPU with Win32 semaphores, the calling thread
  helps; a tile belongs to one thread, so no locks). Inside a tile, 4x4
  pixel blocks are tested against the three edges (whole-block reject) and
  shaded as **16 lanes** = four 2x2 quads: perspective-correct barycentrics,
  `noperspective` and `flat` varyings, two-sided colours, `gl_FragCoord`,
  `gl_FrontFacing`, `gl_PointCoord`.
* **Hierarchical depth**: every depth image carries the largest depth of
  each 4x4 block and of each 64x64 tile (kept exact by the depth test's
  writes and by clears, reset to "unknown" by writes from outside). With a
  `LESS` / `LEQUAL` test and no stencil test, a block - or, for large
  triangles, the whole tile - whose stored maximum is below the smallest
  depth the triangle can have there is rejected before anything is
  interpolated or shaded. The smallest depth comes from the triangle's depth
  plane with a margin, so the result is bit-identical with and without it
  (`PGL_HIZ=0` turns it off; the tests compare). This is on top of the early
  depth/stencil test per pixel.
* **IR interpreter** (`sw_exec.c`): registers are structures of arrays
  (`float r[4][16]`), each instruction is a short loop over the lanes that
  GCC vectorises with SSE2; control flow uses per-lane masks (a stack of
  IF/LOOP/FUNC frames); while all lanes are active results are written
  directly. Derivatives come from the 2x2 quads (so texture level of detail
  is per quad). It is the reference and the fallback of:
* **The JIT** (`sw_jit.c`): IR to x86-64 machine code when a program is
  created - SSE2 (4 lanes per instruction; the baseline of x86-64) or AVX2
  (8 lanes) when CPUID has it and the OS saves the upper halves (XGETBV).
  `PGL_JIT=0|sse2|avx2` chooses. It compiles exactly what the interpreter
  does: the same registers in memory (so inputs, uniforms and outputs stay
  where the rasteriser expects them - no register allocation), the same
  execution masks, the same floating-point operations in the same order: no
  FMA, no `rsqrtps` / `rcpps`, no SSE4.1 rounding. **Results are
  bit-identical** to the interpreter's; nothing is reordered, so there is no
  "within 1 ulp" list. The one documented exception is which NaN an
  instruction returns when both operands are NaN (sign and payload depend on
  operand order in the C compiler's code for the interpreter): two NaNs
  compare equal in the tests. About 70 opcodes are compiled in line
  (arithmetic, min/max/clamp, floor/fract/trunc/round, comparisons and
  selects, dot products, the raw-integer group of Direct3D 10+, saturate and
  write masks, blending through the execution mask inside control flow);
  structured control flow becomes real jumps over fixed mask slots in a stack
  frame; the rest (transcendental functions, texturing, indexed loads, matrix
  inverse, derivatives) calls the interpreter's own function for one
  instruction, so there is one implementation of each. Code is 100-300
  bytes per IR instruction; executable memory comes from `VirtualAlloc`
  (`mmap` on the host); a program that cannot be compiled (nesting deeper
  than 24, no executable memory) runs in the interpreter.
* **Per-fragment**: depth is interpolated in 24.24 fixed point from the
  triangle's depth plane (float only for very steep planes and for programs
  that read `gl_FragCoord.z`); early depth/stencil when the program cannot
  discard or write depth - before any barycentric is computed -, else late;
  alpha test; 24-bit depth + 8-bit stencil in one word; blending in float;
  logic ops; colour mask. No multisampling.
* **Textures**: nearest / bilinear / the four mipmap filters, level of detail
  from the quad's derivatives (+ bias, clamps), repeat / clamp / edge /
  border / mirror, cube maps, shadow comparison. Linear filtering of colour
  images runs in integers: the coordinate rounded to 1/256 texel (the
  sub-texel precision GPUs filter with), the four texels - and the two mip
  levels - weighted exactly in fixed point, one conversion to float at the
  end; border texels and depth textures take the float path.

## Tests (`tests/opengl/run.sh`, in `test.sh`'s extra tests; `GL_TESTS=0` skips)

1. **GLSL compiler unit tests** (`conf/glsltest.c`, host): 83 checks -
   shaders that must compile, 20 errors that must carry the right line number
   (undeclared identifier, missing `;`, type mismatch, bad swizzle, bad
   index, wrong overload, unterminated `#if`, macro argument count ...), link
   errors (unmatched varying, recursion), and 14 fragment shaders run through
   the interpreter and compared with C (loops with break/continue, early
   return, discard, out parameters, structs, arrays indexed at run time,
   matrices, built-ins, the preprocessor, switch) - each of them also through
   the SSE2 and the AVX2 JIT, bit for bit against the interpreter.
2. **JIT against the interpreter** (`conf/jittest.c`, host): every data
   opcode alone in 60 variants (write masks, swizzles, negate / absolute /
   saturate modifiers, destination aliasing a source, inside and outside an
   execution mask) and 3000 random IR programs with nested IF / LOOP / FUNC,
   BRK, CONT, RET, KILL (454 000 instructions): 9480 of 9480 differential
   cases identical, SSE2 and AVX2.
3. **Conformance against Mesa** (`conf/scenes.c`, host): 20 scenes of 256x256
   rendered by Portals GL and by Mesa llvmpipe (EGL surfaceless, the same
   source file built twice) and compared by `conf/compare.py`: a scene
   passes when the share of pixels whose channels differ by more than its
   tolerance stays under its limit. Fill rule (a random mesh of 288 triangles
   drawn additively: 0 pixels differ by more than 1; edges on pixel centres,
   slivers, fans), depth, stencil (identical), 64 blend mode combinations,
   texture filters and wrap modes, mipmaps on a perspective floor, lighting
   (directional + attenuated point + spot, materials, colour material, flat,
   two-sided), fog, texture environments x base formats, multitexture
   combine, vertex arrays / VBOs / display lists, scissor / masks / alpha
   test / culling / polygon offset / ReadPixels / DrawPixels / CopyTexImage,
   lines and points, GLSL 1.20 (loops, branches, discard, structs, texture),
   GLSL with built-in state, GLSL 3.30 core (VAO, instancing, cube map), FBO
   with two colour attachments + blit, texgen + clip plane, frustum clipping.
   The run compared with Mesa is the one **with the JIT on**. Result: 20 of
   20; 17 scenes have no pixel beyond tolerance, the largest shares are
   mipmaps 0.98 % (level-of-detail rounding), FBO 0.05 %, lines and points
   0.01 %. Then the scenes are rendered again with `PGL_JIT_VERIFY=1` per
   JIT mode - every vertex batch and every 4x4 pixel block of every scene
   goes through the JIT and the interpreter (81 501 executions per mode, 0
   differ) - and with the interpreter alone and with `PGL_HIZ=0`: the 20
   image files must be byte-identical in all five runs.
4. **Host micro-benchmarks** (`conf/fillbench.c` and the three demos built
   for the host): printed, not judged; see Performance.
5. **In QEMU** (`gl-test.py`, 2 CPUs): `glcube` (GL 1.1: lit, textured,
   mipmapped cube with GLU), `gears` (glxgears: display lists, flat/smooth
   shading) and `gl33` (3.3 core context through
   `wglCreateContextAttribsARB`, all functions through `wglGetProcAddress`,
   GLSL 3.30 Phong with a light loop, texture, instancing, a procedural
   background): 34 checks on their serial output (pixel format, renderer,
   context version, frame rate, GL errors, the window resized to 480x360
   while running, SwapBuffers flipping shared surfaces without a copy) and on
   a screenshot of each. Each demo then runs once more as `NAME 40 0 base`
   with `PGL_JIT=0 PGL_HIZ=0 PGL_SHARE=0 PGL_TEXFIX=0 PGL_ZFIX=0`: milestone
   1's backend, for a before / after in the same boot. The driver also
   reports the fastest frame and the emulator's CPU time per frame, because
   frame rates on a shared build host mostly measure the neighbours.

## Performance

Measured on the build host of this milestone: 2 CPUs **shared with three
other build jobs** (load average 2-5), so every number below moved by
+-30 % between runs; the ratios inside one run are the meaningful part.

**In QEMU without KVM** (TCG, 2 vCPUs, 640x480; every float operation is
emulated in software, so this says little about real hardware). "Before" is
the same demo in the same boot with `PGL_JIT=0 PGL_HIZ=0 PGL_SHARE=0
PGL_TEXFIX=0 PGL_ZFIX=0` - milestone 1's backend:

| frames/s | milestone 1 README | before (two runs) | after (two runs) | fastest frame after |
| --- | --- | --- | --- | --- |
| glcube | 5 - 9 | 6.2, 5.1 | 8.5, 7.7 | 71 - 109 ms |
| gears | 9 - 10 | 13.3, 11.0 | 18.4, 12.9 | 42 - 65 ms |
| gl33 | 1.1 - 1.25 | 1.24, 1.62 | 1.88, 2.35 | 360 - 380 ms |

That is 1.2 - 1.5 times, not more, and the JIT is the smallest part of it:
under TCG a packed SSE instruction costs a call into the emulator's
soft-float code whether the interpreter's compiled loop or JIT-generated
code executes it, so only the dispatch the JIT removes is saved. What helps
there is doing fewer float operations: depth interpolated in integers with
the early test before anything else is computed (a block that fails the
depth test now costs no float work), bilinear / trilinear filtering in
integers, and not composing the frame twice. On real hardware the ranking
is the opposite:

**Natively on the build host** (the same sources built with gcc,
`tests/opengl/conf`; megapixels shaded and written per second, 640x480
full-screen quads, all CPUs):

| Mpixels/s | flat | textured | GLSL arithmetic | GLSL sin / pow / exp2 | 8 layers front to back |
| --- | --- | --- | --- | --- | --- |
| interpreter | 67 | 27 | 25 | 19 | 171 |
| SSE2 JIT | 105 | 36 | 84 | 44 | 510 |
| AVX2 JIT | 77 - 109 | 29 - 40 | 60 - 93 | 31 - 37 | 417 - 543 |
| ... without hierarchical depth | | | | | 206 - 256 |

The demos off-screen on the host, interpreter -> SSE2 JIT: glcube 319 -> 419
frames/s (18.6 -> 24.5 Mpixels/s), gears 236 -> 309 (27 -> 36), gl33 27 ->
70 (10 -> 27). The JIT is 1.3 times on fixed-function fragments (a
two-instruction program: interpolation, texturing and the frame buffer write
are the cost), 3.4 times on arithmetic shaders, 2.3 times where
transcendental functions dominate (they are still the interpreter's code);
the hierarchical depth test is 2 - 2.5 times on hidden layers. AVX2 is not
faster than SSE2 on this host: IR registers live in memory, so the JIT's
code is bound by loads and stores, not by lane count - the case for a
register allocator (Next). The 20 conformance scenes render in 0.1 s.

Switches (environment variables, read when the driver starts): `PGL_JIT=0 |
sse2 | avx2`, `PGL_JIT_VERIFY=1` (run both, compare), `PGL_HIZ=0`,
`PGL_TEXFIX=0` (float texture filtering), `PGL_ZFIX=0` (float depth),
`PGL_SHARE=0` (copying SwapBuffers), `PGL_THREADS=n` (host).

## virtio-gpu 3D (virgl)

QEMU here has `virtio-gpu-gl-pci` / `virtio-vga-gl` and virglrenderer, but
they need a host GL context (`-display egl-headless` wants a DRM render
node: "egl: no drm render node available" in this sandbox), so the virgl
backend could not be developed or tested here. It is the first GPU backend to
write: `drivers/gpu/virtio_gpu.c` gains the 3D commands (CTX_CREATE,
RESOURCE_CREATE_3D, SUBMIT_3D, TRANSFER_TO/FROM_HOST_3D) and a system call
to submit a command stream; the backend translates IR to TGSI text and
`pgl_draw_state` to virgl objects.

## Next

* GPU backends behind `drv.h` ("What a hardware backend must implement"):
  virgl (above), Intel Gen11 / Gen12 after Gen9 has run on a real PC, NVIDIA. For them: native instancing in
  `pgl_draw` (a per-instance stream flag and an instance count), per-target
  blend state, more image formats (float / sRGB / integer), 3D and array
  textures, multisampling.
* The software backend: the JIT keeps IR registers in memory - a register
  allocator and in-line transcendental functions (bit-exact twins of the
  `pgl_*` functions in `pgl.h`) are the next step for shader-heavy scenes;
  SSE-packed texture fetches and vectorised attribute interpolation for
  texture-heavy ones (after the JIT they are most of a simple frame);
  vertex shading on all CPUs.
* One shared pipeline DLL: `opengl32.dll`, `d3d9.dll` and `d3d11.dll` each
  link their own copy of `src/` today (about 350 KB each).
* **Direct3D 12 and Vulkan**: both want what the hardware backends want - a
  command-buffer level under `drv.h` (explicit queues, pipeline state
  objects, descriptor tables instead of one state block per draw); SPIR-V and
  DXIL front ends that produce the same IR (DXIL needs a bitcode reader).
  Direct3D 10 (`d3d10.dll`, `d3d10_1.dll`) is a thin layer over the Direct3D
  11 objects.
* GL itself: the list under "Not yet", GL 4.x.
