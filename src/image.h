// Opens any package or image the readers support, by looking at its contents.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fs.h"

namespace ps5 {

enum class ImageKind {
  Pkg,     // PS4 fake / PS5 debug or fake package (.pkg)
  Ffpfsc,  // PFS container holding one (usually PFSC-compressed) exFAT, UFS2 or PFS image (.ffpfsc)
  Pfs,     // PFS image (.ffpfs)
  Ufs2,    // UFS2 image (.ffpkg)
  Exfat,   // exFAT image (.exfat)
};

const char* image_kind_name(ImageKind k);

// Throws FormatError when the data is none of the above. For .ffpfsc the returned volume lists the
// inner image's files and keeps the container open.
VolumePtr open_image(SourcePtr src, ImageKind* kind = nullptr);

}  // namespace ps5
