# Direct3D 9 on Portals Core (graphics milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

`d3d9.dll` of our own: `Direct3DCreate9` / `Direct3DCreate9Ex`, the
fixed-function pipeline, vertex and pixel shaders 1.1 - 3.0, on the same
pipeline `opengl32.dll` renders with (`../opengl/src`: shader IR, the driver
interface `drv.h`, the software rasteriser with its x86-64 JIT - see
`../opengl/README.md`). No Wine or Mesa code.

## Layout

| File | What it is |
| --- | --- |
| `d3d9_main.c` | `Direct3DCreate9(Ex)`, `IDirect3D9(Ex)`: the adapter, its modes, formats, caps |
| `d3d9_device.c` | `IDirect3DDevice9(Ex)`: every state setter / getter, state blocks, resource creation, surface copies, Reset |
| `d3d9_res.c` | surfaces, textures and cube textures, vertex / index buffers, vertex declarations, shader objects, queries, swap chains and Present |
| `d3d9_draw.c` | a draw: program (shader halves and / or fixed-function halves), uniforms, vertex streams, render states -> one `pgl_draw_state` + `pgl_draw` |
| `d3d9_ff.c` | the fixed-function pipeline written as GLSL per state key (compiled by our GLSL compiler, cached) |
| `sm3_ir.c`, `sm3_ir.h` | Direct3D 9 shader byte code (vs_1_1 - vs_3_0, ps_1_1 - ps_3_0) -> shader IR |
| `d3d9_fmt.c` | D3DFORMAT table, conversion to / from the driver's BGRA8 and D24S8, DXT1-5 decoding (`../opengl/src/dxt.h`), the scaled copy of StretchRect |

`build.sh` builds `out/system/d3d9.dll` (about 550 KB: it links its own copy
of the pipeline) with mingw-w64; the images carry it in `C:\PORTALS\SYSTEM`.

## What works

* **IDirect3D9 / Ex**: one adapter ("Portals software rasteriser"),
  `GetAdapterIdentifier`, `GetAdapterModeCount` / `EnumAdapterModes` (the
  screen's mode and the classic smaller sizes, X8R8G8B8 / A8R8G8B8),
  `GetAdapterDisplayMode`, `CheckDeviceType`, `CheckDeviceFormat`,
  `CheckDepthStencilMatch`, `CheckDeviceMultiSampleType` (none),
  `GetDeviceCaps` (shader model 3.0, 8 texture stages, 8 lights, 4 render
  targets), `CreateDevice` / `CreateDeviceEx`.
* **Devices**: windowed (the back buffer follows `hDeviceWindow` or is
  stretched to it) and fullscreen: a borderless window over the screen, and
  when the back buffer's size differs from the screen's,
  `ChangeDisplaySettings(CDS_FULLSCREEN)` to that mode (restored on Reset to
  windowed and when the swap chain goes; if the display has no such mode the
  back buffer is stretched). Additional swap chains, `Reset`,
  `TestCooperativeLevel` - the device is **never lost**: there is nothing
  that could take the "video memory" away, so `D3DERR_DEVICELOST` is never
  returned and resources in `D3DPOOL_DEFAULT` survive everything but Reset
  (where the program releases them as on Windows).
* **Frames**: `Clear` (rectangles, target / depth / stencil), `BeginScene` /
  `EndScene`, `Present` (source / destination rectangles, window override;
  presentation intervals pace to multiples of 1/60 s). When the back buffer
  has the client area's size, Present **flips** shared window surfaces - no
  copy to the compositor (`../opengl/src/winchain.h`); `D3DSWAPEFFECT_COPY`
  keeps the back buffer and copies.
* **Fixed function**: world / view / projection and texture transforms,
  `D3DFVF_XYZRHW` pre-transformed vertices, lighting (8 lights: directional,
  point, spot with range, attenuation, theta / phi / falloff; material,
  `D3DRS_*MATERIALSOURCE`, colour vertex, specular with local viewer,
  normalize normals), fog (vertex: linear / exp / exp2, range fog; table
  fog from depth), texture stages (8 stages, every `D3DTOP` except the
  bump-map ones: select, modulate 1x/2x/4x, add, add signed (2x), subtract,
  add smooth, the blend-alpha family, multiply-add, lerp,
  dotproduct3; `D3DTA_*` with complement / alpha replicate, `D3DTA_TEMP`,
  per-stage constants, texture factor), texture coordinate generation
  (camera-space normal / position / reflection vector, sphere map), projected
  textures, point size / point sprites, user clip planes, alpha test, flat /
  Gouraud shading, every FVF combination.
* **Shaders**: `CreateVertexShader` / `CreatePixelShader` parse the byte
  code into shader IR: vs_1_1, vs_2_0, vs_2_x, vs_3_0, ps_1_1 - ps_1_4,
  ps_2_0, ps_2_x, ps_3_0 - arithmetic, `lit` / `dst` / `nrm` / `crs` /
  `sincos` / matrix products, static and dynamic flow control (`if`, `ifc`,
  `loop` with `aL`, `rep`, `break(c)`, `call(nz)` inlined), `texld(p/b/l/d)`,
  `texkill`, `dsx` / `dsy`, `vPos` / `vFace`, float / integer / boolean
  constants, multiple render targets, depth output. A shader pairs with the
  fixed-function half of the other stage (the fixed-function vertex shader
  writes the canonical varyings a pixel shader reads, and the other way
  round). Vertex declarations (all `D3DDECLTYPE`s, several streams, stream
  offsets) and FVFs feed both.
* **Resources**: vertex and index buffers (16 / 32 bit), textures and cube
  textures with mip levels (`D3DUSAGE_AUTOGENMIPMAP`, `GenerateMipSubLevels`,
  `SetLOD`), formats A8R8G8B8, X8R8G8B8, R8G8B8, A8B8G8R8, X8B8G8R8, R5G6B5,
  X1R5G5B5, A1R5G5B5, A4R4G4B4, X4R4G4B4, A8, L8, A8L8 and DXT1 - DXT5
  (decoded when unlocked), render-target textures and surfaces,
  depth-stencil surfaces (D24S8, D24X8, D16, D32, D15S1, D24X4S4: all kept
  as 24-bit depth + 8-bit stencil), off-screen plain surfaces, `LockRect` /
  `UnlockRect` (dirty rectangles, read-only).
* **Copies**: `StretchRect` (point / linear, from textures and render
  targets), `UpdateSurface`, `UpdateTexture`, `GetRenderTargetData`,
  `GetFrontBufferData`, `ColorFill`.
* **State**: all render states that mean something here (z, stencil
  including two-sided, alpha blend with separate alpha and blend factor,
  colour write masks, cull, fill mode, depth bias and slope scale, scissor,
  fog, point parameters), sampler states (filters, mip filter, address
  modes incl. border colour, LOD bias, max mip level), **state blocks**
  (`CreateStateBlock` ALL / VERTEXSTATE / PIXELSTATE, `BeginStateBlock` /
  `EndStateBlock`, `Capture`, `Apply`), `DrawPrimitive`,
  `DrawIndexedPrimitive`, `DrawPrimitiveUP`, `DrawIndexedPrimitiveUP` for
  point lists, line lists / strips, triangle lists / strips / fans.

## Conventions on the driver (`d3d9_priv.h`)

* Images are stored top row first; the viewport transform flips y. Seen in
  image rows the rasteriser's fill rule (left and lower-y edges inclusive)
  is then exactly Direct3D's **top-left rule**.
* **Half-pixel offset**: Direct3D 9 puts pixel centres at integer
  coordinates. The viewport given to the driver (whose pixel centres are at
  .5, as in OpenGL and Direct3D 10+) is shifted by +0.5 in x and y, so a
  program that subtracts 0.5 from its screen-space quads - or does not -
  gets what it gets on Windows.
* Clip space z is [0, w] (`pgl_draw_state.clip_z01`); flat shading takes the
  first vertex (`flat_first`); clockwise triangles are front faces.

## Not yet (honestly)

Volume textures, multisampling, sRGB read / write, float and 16-bit render
targets (everything renders to BGRA8), vertex blending and tweening,
`D3DTOP_BUMPENVMAP(LUMINANCE)` and the ps_1_x texture-address instructions
beyond `tex` / `texcoord` / `texkill` (texbem, texm3x3*, texreg2*, texdp3*,
texdepth), predicates (`setp`), relative addressing of anything but float
constants, N-patches / rect and tri patches (`D3DERR_NOTAVAILABLE`),
`ProcessVertices`, `IDirect3DSurface9::GetDC`, the device's cursor, gamma ramps, occlusion
queries (they answer "visible"), anisotropic filtering (linear), a mode list
from the display driver (the classic sizes are listed; the mode change
itself asks the display), `IDirect3DDevice9Ex` extras beyond what the plain
device has (`PresentEx`, `ResetEx`, `CheckDeviceState` work; composition
and priorities are stubs).

## Tests (`tests/d3d/run.sh`, in `test.sh`'s extra tests; `D3D_TESTS=0` skips)

See `../d3d11/README.md` ("Tests"): the Direct3D 9 part is 78 checks of the
byte-code translator (`unit/sm3test.c`: shaders assembled / compiled on the
build host, run through the interpreter and the JIT, compared with C),
7 scenes rendered by `d3d9.dll` and compared with the same scenes drawn
through OpenGL (Portals GL and Mesa), and the `d3d9cube` demo in QEMU.
