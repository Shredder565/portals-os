# Direct2D (d2d1.dll)

> [!WARNING]
> Early development. Test it in a virtual machine only.

Direct2D 1.0 and the drawing half of 1.1, drawn in software onto 32-bit
pictures. Own code, C++ without a runtime library, an ordinary mingw-w64 DLL
in `C:\PORTALS\SYSTEM`.

| File | What it is |
| --- | --- |
| `path.h` | geometry without Windows: lines and cubic curves, flattening, strokes, the band sweep behind outlines, combining, areas and triangles |
| `raster.h` | polygons to coverage (16 sample lines in a pixel row, exact along the row), blending, colour sources |
| `resource.h` | bitmaps, gradients, brushes, stroke styles, geometries, meshes, layers, state blocks |
| `canvas.h` | the state of a render target and its drawing calls, the glyph cache |
| `d2d1.cpp` | the render targets, the device, the factory, the exported functions |
| `vec.h`, `comobj.h` | a growing array; the base of COM objects (also for `../dwrite` and `../wincodec`) |

## What works

* **Targets**: `ID2D1HwndRenderTarget`, `ID2D1DCRenderTarget` (it draws on what
  the DC shows), WIC bitmaps, DXGI surfaces, compatible targets, and an
  `ID2D1DeviceContext` on a bitmap of a swap chain's back buffer
  (`D3D11CreateDevice`, `IDXGIFactory2::CreateSwapChainForHwnd`,
  `ID2D1Factory1::CreateDevice`). The 1.0 targets also answer for
  `ID2D1DeviceContext` and `ID2D1GdiInteropRenderTarget`. Formats: B8G8R8A8,
  B8G8R8X8, R8G8B8A8, A8; premultiplied or ignored alpha.
* **Shapes**: lines, rectangles, rounded rectangles, ellipses, path, group and
  transformed geometries, meshes; filled (both rules) or stroked with caps,
  joins, dashes and the fixed and hairline kinds; antialiased or not; any
  transformation; an opacity brush.
* **Brushes**: solid, linear, radial (with an origin offset), bitmap and image
  brushes (clamp, wrap, mirror; nearest or linear), opacity and transform.
* **Clips and layers**: axis-aligned clips, layers with opacity, geometric
  mask and opacity brush, `INITIALIZE_FROM_BACKGROUND`.
* **Bitmaps**: from memory, WIC, DXGI surfaces, shared; `DrawBitmap`,
  `FillOpacityMask`, `DrawImage` with the composite modes, `Map` of CPU-readable
  bitmaps, primitive blends.
* **Text**: `DrawText`, `DrawTextLayout`, `DrawGlyphRun` through `dwrite.dll`:
  grey antialiasing with quarter-pixel positions, baselines on whole pixels;
  turned, stretched and very large text as shapes; brushes as drawing effects.
* **Geometry answers**: bounds, widened bounds, hit tests, `Simplify`, `Outline`,
  `CombineWithGeometry`, `CompareWithGeometry`, `Tessellate`, `Widen`, area,
  length, point at a length.
* Errors with their tags at `EndDraw`, state blocks, DPI, pixel units.

## What does not

* Effects, command lists, colour contexts, printing, GDI metafiles, and
  `ID2D1Factory2` and later: `E_NOTIMPL` or "not registered".
* ClearType: always grey antialiasing (as GDI text on Portals). Text rendering
  parameters are kept, not used.
* Cubic, anisotropic and high-quality scaling: linear. No perspective.
* `Simplify` gives cubic curves or lines as asked; `Outline`, `Widen` and
  `CombineWithGeometry` always give lines.
* Drawing is not serialised between threads: a multithreaded factory offers
  `ID2D1Multithread`, but two threads must not use one target at once.
* Everything is drawn by the CPU, by the thread that calls. While a DXGI
  surface is the target (`BeginDraw` to `EndDraw`) Direct3D must not draw on it.

Tests: `tests/d2d/run.sh`.
