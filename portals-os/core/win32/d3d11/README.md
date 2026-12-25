# Direct3D 11 and DXGI on Portals Core (graphics milestone 2)

> [!WARNING]
> Early development. Test it in a virtual machine only.

`d3d11.dll` and `dxgi.dll` of our own, on the same pipeline `opengl32.dll`
and `d3d9.dll` render with (`../opengl/src`: shader IR, the driver interface
`drv.h`, the software rasteriser with its x86-64 JIT - see
`../opengl/README.md`). No Wine, vkd3d or Mesa code.

## Layout

| File | What it is |
| --- | --- |
| `d3d11_main.c` | `D3D11CreateDevice`, `D3D11CreateDeviceAndSwapChain` |
| `d3d11_obj.c` | `ID3D11Device` and the objects it creates: buffers, 2D textures, views, state objects, input layouts, shaders, queries; reference counting |
| `d3d11_ctx.c` | the immediate context: pipeline state, draws, clears, Map / Unmap / UpdateSubresource, copies, GenerateMips |
| `d3d11_fmt.c` | DXGI formats and their conversion to / from the driver's BGRA8 and D24S8 |
| `dxbc_ir.c`, `dxbc_ir.h` | DXBC containers (SHDR: shader model 4, SHEX: 5) -> shader IR |
| `../dxgi/dxgi_impl.c` | `IDXGIFactory2`, `IDXGIAdapter1`, `IDXGIOutput`, `IDXGISwapChain1`, the `IDXGIDevice1` face of a device and the `IDXGISurface1` face of a 2D texture (what Direct2D draws on: `../d2d1`) (built into d3d11.dll: a swap chain's back buffer is a texture of the device) |
| `../dxgi/dxgi_dll.c` | `dxgi.dll`: `CreateDXGIFactory`, `CreateDXGIFactory1`, `CreateDXGIFactory2` forward to d3d11.dll |

`build.sh` builds `out/system/d3d11.dll` (about 525 KB: its own copy of the
pipeline) and `dxgi.dll` (13 KB) with mingw-w64 into `C:\PORTALS\SYSTEM`.

## What works

* **Device creation**: `D3D11CreateDevice(AndSwapChain)` with the default or
  our adapter, `D3D_DRIVER_TYPE_HARDWARE` / `WARP` / `REFERENCE` / `NULL` /
  `UNKNOWN`; the first feature level of the caller's list from 9_1 to 11_0
  is taken (default 11_0; 11_1 is skipped). **What 11_0 means here is the
  subset on this page** - see "Not implemented".
* **DXGI**: factory (`EnumAdapters(1)`, `CreateSwapChain`,
  `MakeWindowAssociation`), adapter (`GetDesc(1)`, `EnumOutputs`,
  `CheckInterfaceSupport`), output (`GetDesc`, `GetDisplayModeList`,
  `FindClosestMatchingMode`, `WaitForVBlank`), device (`GetAdapter`,
  `GetParent`), swap chains: windowed, `GetBuffer`, `Present` with a sync
  interval (0: at once; n: paced to n/60 s - there is no vertical blank
  interrupt to wait for yet), `ResizeBuffers` (0 = the client area's size;
  refused while a view of the back buffer is alive, as on Windows),
  `ResizeTarget`, `GetDesc`, `GetContainingOutput`, frame statistics,
  `SetFullscreenState` (a borderless window over the screen; `ResizeTarget`
  then changes the display mode with `ChangeDisplaySettings`). When the back
  buffer has the client area's size, Present **flips** shared window
  surfaces - no copy to the compositor (`../opengl/src/winchain.h`);
  `DXGI_SWAP_EFFECT_SEQUENTIAL` keeps the back buffer and copies; a back
  buffer of another size is stretched (copied).
* **Resources**: buffers (vertex, index, constant; `Map` of every kind,
  `UpdateSubresource` with a box, `CopyResource`), 2D textures and cube
  textures with mip chains, initial data, `Map` (READ, WRITE, READ_WRITE,
  WRITE_DISCARD) / `Unmap`, `UpdateSubresource` (boxes), `CopyResource`,
  `CopySubresourceRegion`, `ResolveSubresource` (a copy), `GenerateMips`
  (2x2 box). Formats: R8G8B8A8, B8G8R8A8, B8G8R8X8 (UNORM, _SRGB as linear,
  TYPELESS), R8, A8, R8G8, B5G6R5, B5G5R5A1, **BC1 / BC2 / BC3** (decoded on
  upload), depth D24_UNORM_S8_UINT / R24G8, D32_FLOAT / R32_TYPELESS, D16 -
  and, kept as 8 bits per channel (values clamped to [0, 1]):
  R16G16B16A16_FLOAT / UNORM, R32G32B32A32_FLOAT, R32_FLOAT, R16_FLOAT,
  R16G16_FLOAT, R32G32_FLOAT, R16_UNORM, R10G10B10A2.
* **Views**: shader resource views (2D, cube; most detailed mip and level
  count), render target views (a mip level, a cube face), depth-stencil
  views. Up to 8 render targets.
* **State objects**: sampler (point / linear / mip filters, anisotropic as
  linear, wrap / mirror / clamp / border, LOD bias and range, comparison
  samplers), rasterizer (solid / wireframe, cull, `FrontCounterClockwise`,
  depth bias and slope scale, depth clip, scissor), depth-stencil (all
  comparison functions, write mask, two-sided stencil ops, reference),
  blend (target 0's equation, factors, separate alpha, blend factor, write
  mask).
* **Shaders**: `CreateVertexShader` / `CreatePixelShader` translate DXBC
  (vs_4_0 - vs_5_0, ps_4_0 - ps_5_0) to shader IR: float and integer
  arithmetic, comparisons and masks, `movc`, conversions, `sincos`,
  derivatives, structured flow control (`if` / `else`, `loop`, `break(c)`,
  `continue(c)`, `ret(c)`, `discard`), constant buffers (also indexed at run
  time), immediate constant buffers, indexable temporaries, `sample`,
  `sample_l` / `_b` / `_d` / `_c` / `_c_lz`, `ld`, `resinfo` on 2D and cube
  textures, `SV_Position`, `SV_VertexID`, `SV_InstanceID`, `SV_IsFrontFace`,
  `SV_Target0-7`, `SV_Depth`. Input layouts (per-vertex and per-instance
  elements with a step rate, `D3D11_APPEND_ALIGNED_ELEMENT`; float, unorm,
  snorm, half and integer element formats) are matched to the vertex
  shader's signature by semantic.
* **Drawing**: `Draw`, `DrawIndexed` (16 / 32-bit indices, base vertex),
  `DrawInstanced`, `DrawIndexedInstanced` (start instance); point lists,
  line lists / strips, triangle lists / strips; 14 constant buffers, 32
  resource slots and 16 samplers per stage; viewport 0 and scissor 0;
  `ClearRenderTargetView`, `ClearDepthStencilView`; `ClearState`, `Flush`,
  the `*Get*` methods of everything that can be set (they add a reference).
  The context keeps what is bound alive, so a program may release a view it
  has bound.
* **Queries**: event, occlusion (answers 1), timestamp; `GetData` flushes.

## Not implemented (and how a program finds out)

* **Geometry, hull, domain and compute shaders**: `CreateGeometryShader`,
  `CreateGeometryShaderWithStreamOutput`, `CreateHullShader`,
  `CreateDomainShader`, `CreateComputeShader` return **`E_NOTIMPL`**;
  `CheckFeatureSupport(D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS)` says no
  compute shaders. Setting those stages to NULL is fine; their getters
  return NULL. Patch and adjacency topologies draw nothing.
* **Deferred contexts and command lists**: `CreateDeferredContext` returns
  **`E_NOTIMPL`**.
* Stream output, unordered access views, 1D / 3D / array / multisampled
  textures and buffer views (`E_NOTIMPL` / `E_INVALIDARG` from the Create
  call), class linkage, predication, counters, shared resources.
* In shaders (creation fails with `E_INVALIDARG`; the reason goes to the
  debug output): `switch`, subroutines / interfaces, `udiv`, the SM5
  bit-field instructions, `gather4`, sample offsets, clip / cull distances,
  doubles.
* Independent blend per render target (target 0's state applies to all),
  alpha-to-coverage, sample masks, dual-source blending, viewports and
  scissor rectangles other than the first, real float / integer render
  targets (see formats), BC4 - BC7, anisotropic filtering.
* **`d3dcompiler_47.dll` is not provided**: programs ship compiled byte code,
  which is all `Create*Shader` needs. `D3DCompile` and `D3DReflect` are
  absent (a program that imports them does not load); a reflection-only
  `d3dcompiler_47.dll` over the signature parser of `dxbc_ir.c` is the
  obvious next small step. Direct3D 10 (`d3d10.dll`) and `d3d11_1` interfaces
  (`ID3D11Device1`) are not there. `IDXGIFactory2` makes swap chains for windows
  only: none for composition or core windows, no stereo, no occlusion events.

## Conventions on the driver

As in d3d9.dll (images top row first with a flipped viewport, clip space z
in [0, w], first-vertex flat shading), but **without the half-pixel offset**:
Direct3D 10+ has pixel centres at .5 like the driver. Integer vertex
attributes and integer constants are bit patterns carried in the driver's
float streams and vec4 uniform slots; the IR's raw-integer instructions read
them as such.

## Tests (`tests/d3d/run.sh`, in `test.sh`'s extra tests; `D3D_TESTS=0` skips)

The test shaders are HLSL / shader assembly in `tests/d3d/shaders/`,
compiled **on the build host** to D3D9 byte code and DXBC with Wine's
`d3dcompiler_47.dll` (vkd3d-shader) by `tools/mkshaders.sh`; the result,
`shaders/gen/blobs.h`, is checked in, so the tests need no compiler. (The
compiler of this host has no `SV_InstanceID` and no `sin` in ps_2_0: those
are covered by the unit tests' own small assembler and by other shaders.)

1. **Translators** (host, `unit/`): `sm3test` - 78 checks, `dxbctest` - 53
   checks: each test shader is translated, run on 16 lanes through the IR
   interpreter **and the JIT**, and compared with the same computation in
   C; integers, system values, constant buffers, loops with breaks,
   discard, texture sampling, and the errors (geometry / hull / domain /
   compute byte code, unsupported instructions, broken containers).
2. **Scenes against OpenGL** (host): `scenes/d3d9scenes.c` and
   `scenes/d3d11scenes.c` are Windows programs (mingw) that render 256x256
   scenes off-screen with **our** `d3d9.dll` / `d3d11.dll` / `dxgi.dll` and
   write them out through `GetRenderTargetData` / a staging texture and
   `Map`. They run under Wine, which is only the process loader here (our
   DLLs are native overrides; no Wine Direct3D code runs). `scenes/glref.c`
   draws **the same scenes with OpenGL**, built twice: against Portals GL
   and against Mesa llvmpipe - an implementation that shares nothing with
   ours. `compare.py`: a scene passes when the share of pixels whose
   channels differ by more than its tolerance (6 - 12) stays under its limit
   (0.5 - 1.5 %). What differs between the APIs is handled in the twins and
   documented there (`glref.c`, `glref11.h`): Direct3D 9's half-pixel offset
   (the twin shifts its projection by half a pixel), clip-space z, y-down
   window coordinates, v = 0 at the top of a render target, compressed
   textures (the twin uploads pixels decoded by the test's own decoder).
   13 scenes:
   * Direct3D 9: `ff_cube` (lit, textured, mipmapped cube), `ff_states`
     (pre-transformed vertices, blending, alpha test, scissor, stencil,
     vertex fog), `ff_multitex` (two stages, texture matrix), `shader_sm3`
     and `shader_sm2` (per-pixel Phong: vs_3_0 + ps_3_0, vs_2_0 + ps_2_0),
     `rt` (render to texture, StretchRect, ColorFill), `ff_dxt` (DXT1 and
     DXT5 through LockRect);
   * Direct3D 11: `d11_triangle` (vertex colours, depth, viewport,
     scissor), `d11_cube` (vs_5_0 / ps_5_0 Phong, two constant buffers - one
     through Map, one through UpdateSubresource -, GenerateMips, base vertex
     and start index), `d11_instanced` (DrawIndexedInstanced: 9 cubes,
     three per-instance elements, start instance, 32-bit indices),
     `d11_blend` (alpha and additive blending, write masks, depth
     LESS_EQUAL, stencil replace / equal), `d11_rt` (render to a texture
     with a D32_FLOAT depth buffer, sample it, CopySubresourceRegion),
     `d11_bc` (BC1 with initial data, BC3 through UpdateSubresource, A8 and
     R8 through Map).
   Result: 13 of 13 against both references; no scene has more than 0.003 %
   of its pixels beyond tolerance. `d3d11scenes` also checks 32 things
   around the scenes: feature-level selection, a swap chain without a
   window (GetBuffer, Present with intervals, ResizeBuffers refused while a
   view is alive, then done), the DXGI chain device -> adapter -> factory ->
   output -> modes, `dxgi.dll`'s `CreateDXGIFactory1`, `E_NOTIMPL` from the
   five calls above, `CheckFormatSupport`, bound-but-released views, and
   that the last `Release` destroys the device.
3. **In QEMU** (`d3d-test.py`, 2 CPUs): `apps/d3d9cube.c` (a spinning cube:
   fixed-function transform and lighting, vertex / index buffers, an
   auto-mipmapped texture, a ps_2_0 pixel shader with a constant that
   changes per frame, a D24S8 depth buffer) and `apps/d3d11cubes.c`
   (`D3D11CreateDeviceAndSwapChain`, 27 cubes from one
   `DrawIndexedInstanced`, a dynamic constant buffer rewritten with Map
   every frame, a depth buffer): 20 checks on their serial output (adapter,
   modes, feature level, back buffer from the window, frame rate, Present
   flipping shared surfaces, no reference left at exit) and on a screenshot
   of each.

Frame rates at 640x480 in QEMU **without KVM** (TCG, 2 vCPUs on a shared
build host; every float operation is emulated, so these say little about
real hardware): d3d9cube 7 - 11 frames/s (fastest frame 66 ms), d3d11cubes
10 - 12 (51 ms). See `../opengl/README.md` ("Performance") for what the
software backend does natively.
