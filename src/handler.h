#pragma once

#include "sz.h"

namespace ps5 {

enum FormatId : unsigned {
  kFmtUfs2 = 0,
  kFmtExfat,
  kFmtFfpfsc,
  kFmtPfs,
  kFmtPkg,
  kFmtCount
};

struct FormatInfo {
  const wchar_t* name;
  const wchar_t* ext;
  bool update;
  const unsigned char* sig;     // single signature, or multi-signature blob
  unsigned sig_len;
  unsigned sig_offset;
  bool multi_sig;
};

const FormatInfo& format_info(unsigned id);
// Creates a handler object for a format; returns an AddRef'ed IInArchive.
IInArchive* create_handler(unsigned id);

}  // namespace ps5
