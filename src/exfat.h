// exFAT volume images (raw, no partition table), as used by PS5 backup images.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fs.h"

namespace ps5 {

bool exfat_probe(Source& s);

class ExfatVolume : public Volume {
 public:
  static std::unique_ptr<ExfatVolume> open(SourcePtr src);
  const std::vector<Entry>& entries() const override { return entries_; }
  SourcePtr open(size_t index) override;
  std::wstring kind() const override { return L"exFAT"; }
  u64 phys_size() const override { return phys_; }
  std::wstring label() const { return label_; }
  u32 cluster_size() const { return cs_; }

 private:
  struct FileRef { u32 first = 0; u64 size = 0, valid = 0; bool nochain = false; };
  std::vector<Extent> chain(u32 first, u64 len, bool nochain);
  Bytes read_dir(u32 first, u64 len, bool nochain);
  void walk(const Bytes& dir, const std::wstring& prefix, int depth);

  SourcePtr src_;
  u32 ss_ = 512, cs_ = 0;
  u64 heap_ = 0, phys_ = 0;
  u32 nclusters_ = 0;
  std::vector<u32> fat_;
  std::vector<Entry> entries_;
  std::vector<FileRef> files_;
  std::wstring label_;
};

struct ExfatOptions {
  u32 cluster_size = 65536;
  u32 sector_size = 512;
  std::wstring label;
  u64 extra_free = 0;  // spare bytes added to the volume
};

// Size the image will have for these items.
u64 exfat_image_size(const std::vector<WriteItem>& items, const ExfatOptions& o);
// Writes a complete exFAT image sequentially.
void exfat_write(const std::vector<WriteItem>& items, const ExfatOptions& o, Sink& out, Progress* prog);

}  // namespace ps5
