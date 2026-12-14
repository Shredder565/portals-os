/* calc.h - the interface of the COM test server (comsrv.dll) shared with comtest.exe */
#ifndef CALC_H
#define CALC_H
#include <windows.h>
#include <oleauto.h>

/* {6E1A5B0C-2D4F-4E8A-9C3B-5F7D1A2B3C4D}  CLSID_PortalsCalc, ProgID "Portals.Calculator" */
static const GUID CLSID_PortalsCalc = { 0x6E1A5B0C, 0x2D4F, 0x4E8A, { 0x9C, 0x3B, 0x5F, 0x7D, 0x1A, 0x2B, 0x3C, 0x4D } };
/* {A1B2C3D4-0001-4000-8000-00AA00BB00CC}  IID_ICalc */
static const GUID IID_ICalc = { 0xA1B2C3D4, 0x0001, 0x4000, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0xBB, 0x00, 0xCC } };

typedef struct ICalc ICalc;
typedef struct {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ICalc *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ICalc *);
    ULONG (STDMETHODCALLTYPE *Release)(ICalc *);
    HRESULT (STDMETHODCALLTYPE *Add)(ICalc *, int a, int b, int *out);
    HRESULT (STDMETHODCALLTYPE *Concat)(ICalc *, BSTR a, BSTR b, BSTR *out);
    HRESULT (STDMETHODCALLTYPE *Describe)(ICalc *, VARIANT in, VARIANT *out);     /* the value as text */
    HRESULT (STDMETHODCALLTYPE *Sum)(ICalc *, SAFEARRAY *values, double *out);     /* a SAFEARRAY of VARIANTs */
    HRESULT (STDMETHODCALLTYPE *Objects)(ICalc *, int *out);                       /* live objects in the server */
} ICalcVtbl;
struct ICalc { const ICalcVtbl *lpVtbl; };
#endif
