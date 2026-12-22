# COM, the shell and the common controls

> [!WARNING]
> Early development. Test it in a virtual machine only.

The user-mode DLLs that Windows programs expect next to user32: COM, OLE
Automation, shell32, the common controls and the common dialogs. Like
user32 they live inside `portals.dll` (`build.sh` compiles every
`win32/*/user/` folder into it; `USER_DLL` registers each export table), so a
program's imports of `ole32.dll`, `oleaut32.dll`, `combase.dll`,
`shell32.dll`, `comctl32.dll`, `comdlg32.dll` (and a few `shlwapi.dll`,
`rpcrt4.dll`, `shcore.dll` and `kernel32.dll` functions) are served by them.
The API-set names `api-ms-win-core-com-*` map to combase (`src/user/ldr.c`).

| Folder | What it is |
| --- | --- |
| `ole32/com.h` | GUIDs, HRESULTs, IUnknown/IClassFactory, `DLLFN` (call another built-in DLL's function by name) |
| `ole32/user/remote.c` | marshaling, proxies and stubs (IUnknown, IClassFactory, IDispatch, `PortalsRegisterProxyStub`), apartments' message ports, LocalServer32 |
| `ole32/user/ole32.c` | ole32 / combase: apartments, CoCreateInstance(Ex), CoGetClassObject, CoRegisterClassObject, task memory, IMalloc, GUID strings, ProgIDs, a memory IStream, PROPVARIANT, error info, rpcrt4 UUIDs |
| `ole32/user/oledd.c` | OLE drag and drop (DoDragDrop, RegisterDragDrop, drop targets in other processes), the OLE clipboard, our IDataObject / IEnumFORMATETC |
| `ole32/user/oleaut32.c` | BSTR, VARIANT (+ VariantChangeType), SAFEARRAY, dates, the oleaut32 ordinal table |
| `ole32/apps/regsvr32.c` | `regsvr32 [/u] [/s] [/i] dll` (built by `build.sh` into `\PORTALS\APPS`) |
| `shell32/user/shell32.c` | known folders, ShellExecute(Ex), CommandLineToArgvW, SHFileOperation, SHCreateDirectoryEx, SHBrowseForFolder, item ID lists, SHGetFileInfo, stubs; shlwapi path helpers |
| `shell32/user/drop.c` | DragAcceptFiles, DragQueryFile(A/W), DragQueryPoint, DragFinish (WM_DROPFILES), SHCreateDataObject |
| `shell32/user/filedialog.c` | CLSID_FileOpenDialog / CLSID_FileSaveDialog (IFileDialog, IFileOpenDialog, IFileSaveDialog), IShellItem(Array), SHCreateItemFromParsingName |
| `shell32/user/lstr.c` | kernel32 `lstr*` and `MulDiv` |
| `comctl32/user/*.c` | progress, trackbar, up-down, status bar, tooltips, tab control, list view, tree view, image lists, window subclassing, TaskDialog(Indirect) |
| `comdlg32/user/filedlg.c` | GetOpenFileName / GetSaveFileName (W and A) on our own file dialog; `pfd.h` lets shell32 use the same dialog |
| `comdlg32/user/colordlg.c` | ChooseColor, ChooseFont (minimal) |

user32's ListBox, ComboBox and ScrollBar controls and the standard scroll
bars are in `win32/gui/user/controls2.c` (see `win32/gui/README.md`).

## COM (ole32 / combase)

* **Apartments**: `CoInitialize(Ex)`, `OleInitialize`, `CoUninitialize` keep
  per-thread bookkeeping: STA or MTA, counts, `S_FALSE` for repeated calls,
  `RPC_E_CHANGED_MODE` when a thread asks for the other model,
  `CoGetApartmentType` (also the implicit MTA).
* **Marshaling** (`user/remote.c`): `CoMarshalInterface` /
  `CoUnmarshalInterface`, `CoMarshalInterThreadInterfaceInStream` /
  `CoGetInterfaceAndReleaseStream`, `CoReleaseMarshalData`. The stream gets an
  object reference of our own (process, apartment, object id, IID); unmarshaled
  in the object's own apartment it is the object itself, anywhere else a
  **proxy**. Every apartment that exported an object has a message port
  (`src/lpc.c`, `\COM\A-<pid>-<apartment>`) and a listener thread: an MTA runs
  each incoming call on a worker thread; an **STA runs them on its own thread**
  - when its message loop dispatches the note our hidden window
  (`OleMainThreadWndClass`, a message-only window) gets, while the thread waits
  in an outgoing call (so a server can call back the client that is calling
  it), or in `CoWaitForMultipleHandles`. A GUI STA thread does not pump its
  other window messages while it waits in an outgoing call yet.
* **Proxies and stubs.** One proxy manager per remote object keeps the object's
  identity (the same `IUnknown` pointer for every `QueryInterface`, the same
  proxy when it is unmarshaled twice, the original object when a proxy travels
  back to its server) and exactly one reference on the server per client
  process; `QueryInterface` asks the server. Built in: `IUnknown`,
  `IClassFactory` (`CreateInstance`, `LockServer`) and **`IDispatch`**:
  `GetIDsOfNames` and `Invoke` with `VARIANT` arguments and results of type
  `VT_EMPTY/NULL`, `VT_I1..I8`, `VT_UI1..UI8`, `VT_INT/UINT`, `VT_R4/R8`,
  `VT_CY`, `VT_DATE`, `VT_BOOL`, `VT_ERROR`, `VT_BSTR`, `VT_DISPATCH`,
  `VT_UNKNOWN` (interface pointers are marshaled in turn), `EXCEPINFO` for
  `DISP_E_EXCEPTION`. Not yet: `VT_BYREF` arguments, `VT_ARRAY` (SAFEARRAYs),
  `GetTypeInfo` (`E_NOTIMPL` across apartments).
* **Other interfaces: a hand-written proxy/stub table, not NDR.** There is no
  MIDL-generated proxy DLL support, no `rpcrt4` NDR engine and no type-library
  marshaler. An interface is made remotable with `PortalsRegisterProxyStub`
  (exported from ole32.dll / combase.dll, found with `GetProcAddress`):

  ```c
  typedef struct { BYTE *data; DWORD len, cap, pos; HRESULT err; } PORTALS_BUF;
  typedef struct {
      DWORD cbSize, methods;            /* vtable slots, IUnknown's 3 included */
      const void *const *proxy_vtbl;    /* slots 3.. : your proxy functions (0..2 are replaced by ours) */
      HRESULT (WINAPI *stub)(IUnknown *itf, DWORD method, PORTALS_BUF *in, PORTALS_BUF *out);
  } PORTALS_PS;
  HRESULT PortalsRegisterProxyStub(REFIID iid, const PORTALS_PS *ps);   /* in both processes */
  HRESULT PortalsProxyCall(void *this_, DWORD method, PORTALS_BUF *in, PORTALS_BUF *out);
  void PortalsBufInit / PortalsBufFree(PORTALS_BUF *);
  void PortalsBufWrite / PortalsBufRead(PORTALS_BUF *, void *, DWORD);
  void PortalsBufWriteBSTR(PORTALS_BUF *, BSTR);       BSTR PortalsBufReadBSTR(PORTALS_BUF *);
  void PortalsBufWriteVariant(PORTALS_BUF *, const VARIANT *);   void PortalsBufReadVariant(PORTALS_BUF *, VARIANT *);
  void PortalsBufWriteInterface(PORTALS_BUF *, REFIID, IUnknown *);
  HRESULT PortalsBufReadInterface(PORTALS_BUF *, REFIID, void **);
  ```

  A proxy function packs its `[in]` arguments into a buffer, calls
  `PortalsProxyCall(this, slot, &in, &out)` (the method's HRESULT comes back)
  and unpacks the results; the stub function does the reverse on the server
  and calls the real method. `IClassFactory` and `IDispatch` in `remote.c` are
  written exactly this way and serve as the examples.
* **Classes**: `CoCreateInstance(Ex)` / `CoGetClassObject` look in this order
  at classes registered by the process (`CoRegisterClassObject`, single and
  multiple use), Portals' built-in classes (shell32's file dialogs; other
  folders register theirs with `BUILTIN_CLASS_PROVIDER(fn)` from `com.h`,
  collected by the linker: `CLSID_MMDeviceEnumerator`, `CLSID_DirectSound(8)`), then
  **in-process servers from the registry**:
  `HKCR\CLSID\{clsid}\InprocServer32` (default value, `REG_EXPAND_SZ` too,
  `TreatAs` followed) -> `LoadLibrary` -> `DllGetClassObject` ->
  `IClassFactory::CreateInstance`. `ThreadingModel` is read and logged but not
  enforced. `CoFreeUnusedLibraries` asks `DllCanUnloadNow`.
* **Out-of-process servers**: `CoRegisterClassObject(CLSCTX_LOCAL_SERVER,
  REGCLS_MULTIPLEUSE / REGCLS_SINGLEUSE [| REGCLS_SUSPENDED])` +
  `CoResumeClassObjects` publish a class object on the port
  `\COM\CLS-{clsid}`; `CoGetClassObject` / `CoCreateInstance(CLSCTX_LOCAL_SERVER)`
  connect to it and, when nobody listens, start the program named by
  `HKCR\CLSID\{clsid}\LocalServer32` with ` -Embedding` and wait (30 s) for it
  to register. The class factory's calls run in the apartment that registered
  it. When a client process ends, the kernel tells the server and the client's
  references are dropped, so a server that leaves on its last `Release` also
  leaves when its clients crash. `CoAddRefServerProcess` /
  `CoReleaseServerProcess` count. Not yet: the running object table
  (`GetRunningObjectTable`), `AppID` / `RunAs` / launch permissions (any user
  may start a registered server; it runs with the client's token), DCOM.
* `CoTaskMemAlloc/Realloc/Free` (the process heap), `CoGetMalloc` (IMalloc),
  `StringFromGUID2`, `StringFromCLSID/IID`, `CLSIDFromString` (also ProgIDs),
  `IIDFromString`, `CLSIDFromProgID`, `ProgIDFromCLSID`, `CoCreateGuid`
  (version 4, from advapi32's random generator; rpcrt4's `UuidCreate`,
  `UuidToString`, `UuidFromString`), `CreateStreamOnHGlobal` /
  `SHCreateMemStream` (an IStream in memory), `PropVariantClear/Copy`,
  `Get/SetErrorInfo`, and stubs that succeed for security
  (`CoInitializeSecurity`, `CoSetProxyBlanket`) and message filters.
* **Drag and drop and the OLE clipboard** (`user/oledd.c`): `DoDragDrop`,
  `RegisterDragDrop` / `RevokeDragDrop` (also between processes, through
  the kernel's broker), `OleSetClipboard` / `OleGetClipboard` /
  `OleFlushClipboard` / `OleIsCurrentClipboard` on the system clipboard,
  `ReleaseStgMedium`, a data object of our own (`SHCreateDataObject`,
  `SHCreateStdEnumFmtEtc`). How it works: `win32/gui/README.md`,
  "Clipboard and drag and drop".
* Messages: `[com] ...` lines in the kernel log (OutputDebugString) for every
  in-process server loaded and every class that was not found.

**regsvr32**: a small console program (`win32/ole32/apps/regsvr32.c`) that
loads the DLL and calls `DllRegisterServer` (`/u` `DllUnregisterServer`, `/i`
`DllInstall`, `/n` no registration); it prints the result instead of showing a
message box, so it can run from `STARTUP.TXT`.

## OLE Automation (oleaut32)

* BSTR with the length prefix (`SysAllocString(Len/ByteLen)`,
  `SysReAllocString(Len)`, `SysFreeString`, `SysStringLen`, `SysStringByteLen`).
* VARIANT: `VariantInit/Clear/Copy/CopyInd`, `VariantChangeType(Ex)` between
  EMPTY, NULL, I1..I8, UI1..UI8, INT/UINT, R4, R8, CY, DATE, BOOL, BSTR, ERROR
  and interfaces, with banker's rounding, `DISP_E_OVERFLOW` and
  `DISP_E_TYPEMISMATCH` like Windows; en-US text forms (`"True"`, `"12.3456"`,
  `"12/13/2026 3:04:05 PM"`). `VarBstrCat/Cmp`, `SystemTimeToVariantTime`,
  `VariantTimeToSystemTime`, DOS date helpers, a few `Var*From*`.
* SAFEARRAY: create (any dimensions, vectors), descriptors and data,
  bounds, element size and `VARTYPE`, lock/access, `Get/PutElement` (deep
  copies of BSTR, VARIANT and interfaces), `PtrOfIndex`, `Copy`, `Redim`,
  `Destroy` (refused while locked).
* Not yet: type libraries (`LoadTypeLib` returns `TYPE_E_CANTLOADLIBRARY`),
  `IDispatch` helpers beyond `DispGetParam`, DECIMAL arithmetic, `IRecordInfo`.
* Programs that import oleaut32 **by ordinal** (common with older compilers)
  are served through a table of the usual ordinals (`builtin_ordinal_name`).

## shell32

* **Known folders** from the registry the configuration manager creates
  (`HKCU\...\Explorer\User Shell Folders` / `Shell Folders`, HKLM for the
  common ones): `SHGetKnownFolderPath` (about 30 `FOLDERID_*`),
  `SHGetFolderPath(W/A)`, `SHGetFolderPathAndSubDir`,
  `SHGetSpecialFolderPath`, `SHGetSpecialFolderLocation` /
  `SHGetFolderLocation` / `SHGetKnownFolderIDList` with
  `SHGetPathFromIDList`, `CSIDL_FLAG_CREATE` / `KF_FLAG_CREATE`.
* **ShellExecute(W/A)**, **ShellExecuteEx(W/A)** (`SEE_MASK_NOCLOSEPROCESS`,
  `SEE_MASK_CLASSNAME`, ID lists), `FindExecutable`: a program is started
  directly (searched in the given folder, the current one,
  `C:\PORTALS\APPS`, `C:\PORTALS\SYSTEM`); a document through its file type:
  `HKCR\.ext` -> ProgID -> `shell\<verb or default>\command`, with `%1`/`%L`
  and `%*` replaced. Protocols (`http:`) work the same way when registered.
  Folders cannot be opened yet (there is no Explorer): `SE_ERR_NOASSOC`.
* `CommandLineToArgvW` (Windows' rules for quotes and backslashes, one
  `LocalFree` block), `SHFileOperation(W/A)` (copy, move, rename, delete;
  wildcards; folders recursively; no confirmation or progress UI),
  `SHCreateDirectory(Ex)`, `SHBrowseForFolder(W/A)` (the file dialog in folder
  mode), ID lists for paths (`ILCreateFromPath`, `ILClone`, `ILFree`,
  `ILGetSize`, `ILIsEqual`, `SHParseDisplayName`), `SHGetFileInfoW` (names,
  type names, attributes; no icons yet), `IsUserAnAdmin`, `ShellAbout`.
* `IFileDialog`: `CoCreateInstance(CLSID_FileOpenDialog / FileSaveDialog)`
  returns objects that show the same dialog as GetOpenFileName (types, index,
  options incl. `FOS_PICKFOLDERS` and `FOS_ALLOWMULTISELECT`, folders, file
  name, title, OK label, default extension, `GetResult(s)` as `IShellItem`s).
  Events (`Advise`) and property stores are accepted but not used.
* Files dropped on windows (`user/drop.c`): `DragAcceptFiles`
  (WS_EX_ACCEPTFILES -> WM_DROPFILES), `DragQueryFile(A/W)`,
  `DragQueryPoint`, `DragFinish`, `SHCreateDataObject`.
* Stubs: `Shell_NotifyIcon` (no notification area yet: logged once, returns TRUE),
  `SHChangeNotify`, `SHAddToRecentDocs`, the recycle bin.

## comctl32 (version 6 subset) and comdlg32

Windows 11 look in the Portals brown theme; the classes are registered with
user32's built-in ones in every GUI process (so dialog templates can use
them without `InitCommonControls`).

* `msctls_progress32` (range, step, marquee, state colours, vertical),
  `msctls_trackbar32` (ticks, page/line, keyboard, `WM_HSCROLL`/`WM_VSCROLL`),
  `msctls_updown32` (buddy, `UDS_SETBUDDYINT`, `UDS_ALIGNRIGHT`,
  `UDS_ARROWKEYS`, wrap, acceleration not yet), `msctls_statusbar32` (parts,
  simple mode, size grip), `tooltips_class32` (tools by window or rectangle,
  shown after the pointer rests 0.5 s; text callbacks; tracking tooltips),
  `SysTabControl32` (text and images, `TCN_SELCHANGING/SELCHANGE`,
  `TCM_ADJUSTRECT`), `SysListView32` (report view with header, sizing and
  `LVN_COLUMNCLICK`; sub-items, small icons, selection, full-row select, grid
  lines, text callbacks, sorting, find; the icon views are shown as a list),
  `SysTreeView32` (expand/collapse with chevrons, images, lines, keyboard,
  sorting, callbacks), image lists (`ImageList_Create/Add/AddMasked/
  ReplaceIcon/Draw(Ex)/Remove/...`, 32-bit with alpha), `SetWindowSubclass`
  and friends, `TaskDialog` / `TaskDialogIndirect` (common and custom buttons,
  command links as wide buttons, radio buttons, verification box, footer,
  callback; no progress bar, expandable area or hyperlinks yet).
  Not yet: toolbar, rebar, header as a separate control, date/time picker,
  month calendar, IP address, hot key, animation, property sheets.
* comdlg32: **GetOpenFileName / GetSaveFileName (W and A)** on our own
  dialog (navigation pane with the known folders, This PC and the drives;
  address bar; list view with name, date, type, size; file type filter;
  default extension; overwrite prompt; must-exist checks; multi-selection;
  every file access through the Win32 files API), `ChooseColor`,
  `ChooseFont` (faces, styles, sizes, sample), `CommDlgExtendedError`,
  `GetFileTitle`. Printing and Find/Replace dialogs are not there yet
  (`PDERR_NODEFAULTPRN`).

## Tests

* `tests/com/run.sh` (part of `test.sh`'s extra tests): boots QEMU with
  `regsvr32 comsrv.dll` (a mingw-built in-process server), `comtest` (57
  checks: apartments, GUIDs, task memory, CoCreateInstance through the
  registry and its methods with BSTR / VARIANT / SAFEARRAY arguments,
  CoRegisterClassObject, the file dialog class, BSTR, VARIANT conversions,
  SAFEARRAYs), `shtest` (known folders incl.
  `SHGetKnownFolderPath(FOLDERID_Documents)`, CommandLineToArgvW,
  SHCreateDirectoryEx, SHFileOperation, ShellExecuteEx of a `.txt`
  registered for `tnote.exe`, a small notepad that opens it), then
  `regsvr32 /u` and checks the class is gone. About 10 seconds of QEMU.
* `tests/gui/gcontrols.c` and `tests/gui/gfiledlg.c` in the GUI suite
  (`tests/gui/run.sh`, `GUI_ONLY=controls,filedlg` runs just these):
  every control clicked through the PS/2 mouse, a dialog template with
  LISTBOX/COMBOBOX/SCROLLBAR, the Save dialog (Documents in the navigation
  pane, a typed name, the file is written), the overwrite prompt, the Open
  dialog (ANSI), TaskDialogIndirect and ChooseColor; screenshots
  `21-controls.png` ... `30-choosecolor.png`.

* `tests/security/run.sh` (with the security and services tests): `comlsrv.exe`
  (a LocalServer32 STA server with a message loop, `/RegServer`) and
  `comlocal.exe`: `CoCreateInstance(CLSCTX_LOCAL_SERVER)` starts the server;
  IDispatch calls with integers, 64-bit integers, doubles, booleans, Unicode
  BSTRs; `DISP_E_EXCEPTION` with `EXCEPINFO`; a callback object of the client
  that the server calls 21 times while the client waits; objects as results and
  arguments in both directions (identity kept); a second client call reuses the
  server; the server ends after the last `Release` (exit code 0) and after a
  client that dies holding a reference; an STA object marshaled to an MTA
  thread, called through `CoWaitForMultipleHandles` and through the message
  loop.

## Next

Type libraries and `IDispatch::GetTypeInfo`, `VT_BYREF` / SAFEARRAY arguments,
the running object table, NDR-compatible proxies for MIDL interfaces,
then the COM-based APIs programs ask for: DXGI/Direct3D (on the graphics
drivers), WASAPI / MMDevice (`IAudioClient` over the audio driver that winmm
uses), `IShellLink` / `IPersistFile` (shortcuts), WIC (images). There is no
web browser engine: IE's `WebBrowser` control and WebView2 are not planned.
