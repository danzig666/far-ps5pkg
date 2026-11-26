// 7-Zip format plugin exports: CreateObject, GetNumberOfFormats, GetHandlerProperty2.
#include <windows.h>

#include "Common/MyInitGuid.h"

#include "handler.h"

using namespace ps5;

// {5D2A6C10-4E31-4B7A-9C58-7F0E3B5A11xx}: last byte = format index
static GUID format_clsid(unsigned id) {
  GUID g = {0x5D2A6C10, 0x4E31, 0x4B7A, {0x9C, 0x58, 0x7F, 0x0E, 0x3B, 0x5A, 0x11, (unsigned char)id}};
  return g;
}

static int format_from_clsid(const GUID* clsid) {
  for (unsigned i = 0; i < kFmtCount; i++) {
    GUID g = format_clsid(i);
    if (memcmp(&g, clsid, sizeof g) == 0) return (int)i;
  }
  return -1;
}

STDAPI CreateObject(const GUID* clsid, const GUID* iid, void** out) {
  *out = nullptr;
  int f = format_from_clsid(clsid);
  if (f < 0) return CLASS_E_CLASSNOTAVAILABLE;
  bool in = *iid == IID_IInArchive;
  bool outa = *iid == IID_IOutArchive;
  if (!in && !outa) return E_NOINTERFACE;
  if (outa && !format_info((unsigned)f).update) return E_NOINTERFACE;
  IInArchive* a = create_handler((unsigned)f);
  if (!a) return E_OUTOFMEMORY;
  HRESULT hr = a->QueryInterface(*iid, out);
  a->Release();
  return hr;
}

STDAPI GetNumberOfFormats(UINT32* n) {
  *n = kFmtCount;
  return S_OK;
}

STDAPI GetHandlerProperty2(UInt32 index, PROPID id, PROPVARIANT* v) {
  v->vt = VT_EMPTY;
  if (index >= kFmtCount) return E_INVALIDARG;
  const FormatInfo& f = format_info(index);
  switch (id) {
    case NArchive::NHandlerPropID::kName: prop_str(v, f.name); break;
    case NArchive::NHandlerPropID::kClassID: {
      GUID g = format_clsid(index);
      prop_bin(v, &g, sizeof g);
      break;
    }
    case NArchive::NHandlerPropID::kExtension: prop_str(v, f.ext); break;
    case NArchive::NHandlerPropID::kUpdate: prop_bool(v, f.update); break;
    case NArchive::NHandlerPropID::kKeepName: prop_bool(v, false); break;
    case NArchive::NHandlerPropID::kSignature:
      if (!f.multi_sig) prop_bin(v, f.sig, f.sig_len);
      break;
    case NArchive::NHandlerPropID::kMultiSignature:
      if (f.multi_sig) prop_bin(v, f.sig, f.sig_len);
      break;
    case NArchive::NHandlerPropID::kSignatureOffset: prop_u32(v, f.sig_offset); break;
    case NArchive::NHandlerPropID::kFlags: {
      UInt32 fl = NArcInfoFlags::kMTime | NArcInfoFlags::kMTime_Default;
      if (f.multi_sig) fl |= NArcInfoFlags::kMultiSignature;
      prop_u32(v, fl);
      break;
    }
    case NArchive::NHandlerPropID::kTimeFlags: break;
  }
  return S_OK;
}

STDAPI GetHandlerProperty(PROPID id, PROPVARIANT* v) { return GetHandlerProperty2(0, id, v); }

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
