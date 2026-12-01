// PS4 (CNT) and PS5 debug (FIH) package files, read-only.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fs.h"

namespace ps5 {

class NapsImage;

bool pkg_probe(Source& s);

class PkgVolume : public Volume {
 public:
  static std::unique_ptr<PkgVolume> open(SourcePtr src);
  const std::vector<Entry>& entries() const override { return entries_; }
  SourcePtr open(size_t index) override;
  std::wstring kind() const override { return kind_; }
  u64 phys_size() const override { return phys_; }
  std::wstring content_id() const { return content_id_; }
  std::wstring note() const { return note_; }
  // The NAPS image behind a PS5 "nwonly" package (null for other layouts).
  std::shared_ptr<NapsImage> naps() const { return naps_; }
  // For testing: its inputs, the stored pfs_image.dat and naps_pkg_layout.dat.
  SourcePtr naps_stored() const { return naps_stored_; }
  SourcePtr naps_layout() const { return naps_layout_; }

 private:
  struct Item { SourcePtr src; size_t vol_index = 0; Volume* vol = nullptr; };
  void add(const Entry& e, Item it);
  void add_volume(std::unique_ptr<Volume> v, const std::wstring& prefix);

  SourcePtr src_;
  std::vector<Entry> entries_;
  std::vector<Item> items_;
  std::vector<std::unique_ptr<Volume>> vols_;
  std::shared_ptr<NapsImage> naps_;
  SourcePtr naps_stored_, naps_layout_;
  std::wstring kind_, content_id_, note_;
  u64 phys_ = 0;
};

}  // namespace ps5
