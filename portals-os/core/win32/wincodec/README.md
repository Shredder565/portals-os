# Windows Imaging Component (windowscodecs.dll)

> [!WARNING]
> Early development. Test it in a virtual machine only.

`wincodec.cpp` has the COM objects, `codecs.c` the picture files. PNG and JPEG are
read by the decoders that Portals already had (`../gui/user/png.c`,
`../mf/user/jpegdec.c`). `user/wiccls.c`, inside `portals.dll`, lets
`CoCreateInstance(CLSID_WICImagingFactory)` find the DLL.

* **Works**: `IWICImagingFactory` (1 and 2); decoding PNG (every kind; 16 bits
  become 8), baseline JPEG and BMP (1 to 32 bits) from files, handles, streams
  and memory; `IWICStream`; bitmaps in memory with `Lock`; from HBITMAP and
  HICON; `IWICFormatConverter` between 18 formats (8 to 64 bits; nothing to
  indexed colour); scaler (nearest, else a triangle filter), clipper, flip and
  rotate; palettes (fixed and custom); writing **PNG** (grey, RGB, RGBA);
  `IWICPixelFormatInfo`; `WICConvertBitmapSource`.
* **Differs**: a PNG with a palette or with 1, 2, 4 or 16 bits is offered as
  24bppBGR, 32bppBGRA or 8bppGray, not in its own format.
* **Does not**: GIF, TIFF, ICO, HEIF, progressive JPEG, BMP with RLE; writing
  anything but PNG; metadata (also the EXIF rotation), thumbnails, colour
  profiles (read as "none", never applied), choosing a palette for a picture,
  dithering, listing the codecs.

Tests: `tests/d2d/run.sh`.
