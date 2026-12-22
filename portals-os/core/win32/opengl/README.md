# Portals GL: OpenGL on Portals Core (graphics milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

`opengl32.dll` (and a small `glu32.dll`) of our own: WGL, the OpenGL 1.x fixed
function pipeline, GLSL shaders (GL 2.1 and the 3.3 core profile subset
below) with our own GLSL compiler, on a multi-threaded tile rasteriser. It is
software today, but the pipeline sits behind a driver interface (`src/drv.h`)
that a GPU backend can implement instead.

## Layout

| Path | What it is |
| --- | --- |
| `src/gl_*.c`, `gl_ctx.h` | **The GL front end**: state, objects, errors, client arrays, pixel formats, display lists; `gl_ff.c` turns fixed-function state into GLSL |
| `src/glsl_pp.c`, `glsl_parse.c`, `glsl_gen.c`, `glsl.h` | **The GLSL compiler**: preprocessor, parser + type checker, IR generation with inlining, linker |
| `src/ir.h` | **The shader IR** (what a backend receives) |
| `src/drv.h` | **The driver interface** |
| `src/sw_drv.c`, `sw_exec.c`, `sw_tex.c`, `sw.h` | **The software backend**: vertex processing, clipping, binning, tile rasteriser, IR interpreter, texture sampling |
| `src/plat_win32.c`, `plat_posix.c`, `pgl.h`, `pgl_util.c` | threads / time (Win32 on Portals, pthreads on the build host), float math, printf |
| `src/glenums.h` | the `GL_*` values, extracted from the Khronos headers (MIT) |
| `wgl/wgl.c` | WGL: pixel formats, contexts, the window's buffers, SwapBuffers, wglGetProcAddress, WGL extensions |
| `glu/glu.c` | glu32.dll: gluPerspective, gluLookAt, gluOrtho2D, gluProject/UnProject, gluPickMatrix, gluBuild2DMipmaps, gluScaleImage, quadrics (sphere, cylinder, disk) |
| `tools/mkexports.py` | collects the `PGLAPI` functions: prototypes, the wglGetProcAddress table, `opengl32.def` |
| `../../tests/opengl/` | tests: `conf/` (host conformance against Mesa, GLSL unit tests), `apps/` (demo programs), `gl-test.py`, `run.sh` |

`build.sh` builds `out/system/opengl32.dll` (about 670 KB) and `glu32.dll`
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
3. `SwapBuffers` flushes the driver and hands the colour image to the window
   with `SetDIBitsToDevice` (one system call; the kernel copies it into the
   window's surface and marks the rectangle dirty with `wm_dirty_surface`; the
   compositor shows it on its next frame, at most 60 a second). With a swap
   interval (`wglSwapIntervalEXT`, default 1) the call then sleeps to the next
   multiple of 1/60 s since the previous swap - the compositor's pace; there is
   no real vertical sync in the display drivers yet.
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
different threads (one driver per process). A context that asks for 3.3 gets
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
| `texture_create(target)`, `texture_set_image(tex, face, level, image)` | a set of images to sample from |
| `program_create(glsl_program *)` | a linked pair of IR programs + uniform layout, attribute map (`vs_in`), varying map, fragment outputs |
| `pgl_draw_state` | **one immutable state block per draw**: framebuffer images, viewport, scissor, rasteriser state, depth/stencil, alpha test, blend, logic op, colour mask, the program, the uniform values (vec4 slots), texture bindings with their sampler state |
| `draw(state, pgl_draw)` | one command: primitive mode, count, optional 32-bit indices, and **unshaded** vertex streams (one `float[4]` stream or one constant per attribute source: generic 0-15 and the conventional arrays). The backend runs the vertex program |
| `clear(state, what, colour, depth, stencil, mask)` | honours scissor and write masks |
| `flush()` | execute everything queued, return when done |

Backends may queue: the software one keeps a **command buffer per frame** (an
arena of state blocks, shaded vertices and set-up triangles, binned per tile)
and executes it at `flush()`; writes and reads of an image, and deleting
anything, flush first. The front end converts client vertex data to the
float streams, client pixels to BGRA8 / D24S8, and keeps all GL semantics
(objects, errors, completeness, display lists), so a GPU backend has to do
five things: (1) images and textures as GPU resources with upload/readback,
(2) translate IR to its shading language or machine code (TGSI/NIR text for
virgl, EU code for Intel), (3) map `pgl_draw_state` to pipeline state objects
(it is plain data: hash it), (4) upload the vertex streams and indices and
emit the draw, (5) present: give the window's colour image to the
compositor (today a copy through `SetDIBitsToDevice`; a GPU backend would
share the buffer with the compositor).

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
* **IR interpreter** (`sw_exec.c`): registers are structures of arrays
  (`float r[4][16]`), each instruction is a short loop over the lanes that
  GCC vectorises with SSE2; control flow uses per-lane masks (a stack of
  IF/LOOP/FUNC frames); while all lanes are active results are written
  directly. Derivatives come from the 2x2 quads (so texture level of detail
  is per quad). No JIT yet.
* **Per-fragment**: early depth/stencil when the program cannot discard or
  write depth, else late; alpha test; 24-bit depth + 8-bit stencil in one
  word; blending in float; logic ops; colour mask. No multisampling.
* **Textures**: nearest / bilinear / the four mipmap filters, level of detail
  from the quad's derivatives (+ bias, clamps), repeat / clamp / edge /
  border / mirror, cube maps, shadow comparison.

## Tests (`tests/opengl/run.sh`, in `test.sh`'s extra tests; `GL_TESTS=0` skips)

1. **GLSL compiler unit tests** (`conf/glsltest.c`, host): 55 checks -
   shaders that must compile, 20 errors that must carry the right line number
   (undeclared identifier, missing `;`, type mismatch, bad swizzle, bad
   index, wrong overload, unterminated `#if`, macro argument count ...), link
   errors (unmatched varying, recursion), and 14 fragment shaders run through
   the interpreter and compared with C (loops with break/continue, early
   return, discard, out parameters, structs, arrays indexed at run time,
   matrices, built-ins, the preprocessor, switch).
2. **Conformance against Mesa** (`conf/scenes.c`, host): 20 scenes of 256x256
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
   Result: 20 of 20; 17 scenes have no pixel beyond tolerance, the largest
   shares are mipmaps 0.98 % (level-of-detail rounding), FBO 0.05 %, lines
   and points 0.01 %.
3. **In QEMU** (`gl-test.py`, 2 CPUs): `glcube` (GL 1.1: lit, textured,
   mipmapped cube with GLU), `gears` (glxgears: display lists, flat/smooth
   shading) and `gl33` (3.3 core context through
   `wglCreateContextAttribsARB`, all functions through `wglGetProcAddress`,
   GLSL 3.30 Phong with a light loop, texture, instancing, a procedural
   background): 28 checks on their serial output (pixel format, renderer,
   context version, frame rate, GL errors, the window resized to 480x360
   while running) and on a screenshot of each.

Frame rates at 640x480 in QEMU **without KVM** (TCG, 2 vCPUs; every float
operation is emulated in software, so these say little about real hardware):
glcube 5-9 frames/s, gears 9-10, gl33 1.1-1.25 (two full-screen shader passes); two runs on a shared 2-CPU host.
On the build host the 20 conformance scenes render in 0.11 s altogether.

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

* GPU backends behind `drv.h`: virgl (above), Intel Gen (after the display
  driver's stage 3: GEM-like buffers, batch buffers, execlists), NVIDIA.
* The software backend: an x86-64 JIT for the IR (the interpreter's
  dispatch and the masks are most of the cost of small shaders), SSE-packed
  texture fetches, vertex shading on all CPUs, hierarchical depth, sharing
  the window surface with the compositor instead of copying.
* **Direct3D 9 / 11** on the same pipeline: `d3d9.dll` / `d3d11.dll` front
  ends that produce `pgl_draw_state` + draws; an HLSL-bytecode (DXBC) to IR
  translator next to the GLSL compiler; then DXGI swap chains on the present
  path. **Vulkan**: an ICD whose SPIR-V front end produces the same IR.
* GL itself: the list under "Not yet", GL 4.x.
