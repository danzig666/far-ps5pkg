// SPDX-License-Identifier: GPL-2.0-or-later
#include "image.h"

#include "exfat.h"
#include "pfs.h"
#include "pkg.h"
#include "ufs2.h"

namespace ps5 {

namespace {

// The image inside a PFS container: its files, with the container kept alive for its reads.
class ContainedVolume : public Volume {
 public:
  ContainedVolume(VolumePtr outer, VolumePtr inner) : outer_(std::move(outer)), inner_(std::move(inner)) {}
  const std::vector<Entry>& entries() const override { return inner_->entries(); }
  SourcePtr open(size_t index) override { return inner_->open(index); }
  std::wstring kind() const override { return inner_->kind() + L" in a PFS container"; }
  u64 phys_size() const override { return outer_->phys_size(); }

 private:
  VolumePtr outer_;
  VolumePtr inner_;
};

}  // namespace

const char* image_kind_name(ImageKind k) {
  switch (k) {
    case ImageKind::Pkg: return "pkg";
    case ImageKind::Ffpfsc: return "ffpfsc";
    case ImageKind::Pfs: return "ffpfs";
    case ImageKind::Ufs2: return "ffpkg";
    case ImageKind::Exfat: return "exfat";
  }
  return "?";
}

VolumePtr open_image(SourcePtr src, ImageKind* kind) {
  auto set = [kind](ImageKind k) {
    if (kind) *kind = k;
  };
  if (pkg_probe(*src)) {
    set(ImageKind::Pkg);
    return PkgVolume::open(src);
  }
  if (pfs_probe(*src)) {
    auto pfs = PfsVolume::open(src);
    if (pfs->entries().size() == 1 && !pfs->entries()[0].dir) {
      SourcePtr inner = pfs->open(0);
      VolumePtr image;
      if (exfat_probe(*inner))
        image = ExfatVolume::open(inner);
      else if (ufs2_probe(*inner))
        image = Ufs2Volume::open(inner);
      else if (pfs_probe(*inner))
        image = PfsVolume::open(inner);
      if (image) {
        set(ImageKind::Ffpfsc);
        return std::make_unique<ContainedVolume>(std::move(pfs), std::move(image));
      }
    }
    set(ImageKind::Pfs);
    return pfs;
  }
  if (ufs2_probe(*src)) {
    set(ImageKind::Ufs2);
    return Ufs2Volume::open(src);
  }
  if (exfat_probe(*src)) {
    set(ImageKind::Exfat);
    return ExfatVolume::open(src);
  }
  throw FormatError("not a supported package or image (PKG, ffpfsc, ffpfs, ffpkg or exFAT)");
}

}  // namespace ps5
