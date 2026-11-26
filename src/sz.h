// 7-Zip interface headers and small PROPVARIANT helpers.
#pragma once

#include <windows.h>
#include <string>

#include "Common/MyWindows.h"
#include "Common/MyCom.h"
#include "7zip/Archive/IArchive.h"
#include "7zip/IStream.h"
#include "7zip/PropID.h"

namespace ps5 {

inline void prop_str(PROPVARIANT* v, const std::wstring& s) {
  v->vt = VT_BSTR;
  v->bstrVal = SysAllocStringLen(s.data(), (UINT)s.size());
}
inline void prop_bin(PROPVARIANT* v, const void* p, size_t n) {
  v->vt = VT_BSTR;
  v->bstrVal = SysAllocStringByteLen((const char*)p, (UINT)n);
}
inline void prop_u64(PROPVARIANT* v, unsigned long long x) { v->vt = VT_UI8; v->uhVal.QuadPart = x; }
inline void prop_u32(PROPVARIANT* v, unsigned x) { v->vt = VT_UI4; v->ulVal = x; }
inline void prop_bool(PROPVARIANT* v, bool b) { v->vt = VT_BOOL; v->boolVal = b ? VARIANT_TRUE : VARIANT_FALSE; }
inline void prop_time(PROPVARIANT* v, unsigned long long ft) {
  v->vt = VT_FILETIME;
  v->filetime.dwLowDateTime = (DWORD)ft;
  v->filetime.dwHighDateTime = (DWORD)(ft >> 32);
}

}  // namespace ps5
