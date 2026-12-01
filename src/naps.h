// PS5 "nwonly" inner image: pfs_image.dat stored as NAPS spans (Kraken or raw), described by
// naps_pkg_layout.dat. NapsImage exposes the decoded logical image as a random-access Source,
// decoding only the spans a read touches.
//
// SPDX-License-Identifier: GPL-3.0-or-later
// Layout parsing and span planning follow LibProsperoPkg's ProsperoNapsLayout / ProsperoNapsImage
// (drakmor/LibProsperoPKG, branch feature/full-ppr-pkg-roundtrip).
#pragma once

#include "source.h"

#include <list>
#include <unordered_map>

namespace ps5 {

class NapsImage : public Source {
 public:
  // stored: the raw (stored) bytes of pfs_image.dat; layout: naps_pkg_layout.dat contents.
  NapsImage(SourcePtr stored, const Bytes& layout);
  u64 size() const override { return size_; }
  void read(u64 off, void* buf, size_t n) override;

  // Logical start offsets of the NAPS files (the inner metadata is usually the last one).
  const std::vector<u64>& file_offsets() const { return file_offs_; }
  size_t span_count() const { return spans_.size(); }

  struct Span {
    u64 uoff;      // logical offset
    u64 stored;    // offset in pfs_image.dat
    u32 clen;      // compressed length
    u32 first;     // compressed length of the first 128 KiB half
    u32 ulen;      // logical length (<= 256 KiB)
    u8 even, odd;  // NAPS half modes
  };
  // For testing: the spans (sorted by logical offset), their stored bytes, and the Kraken
  // parameters of a span (false for zero-filled and stored spans, which need no decoder).
  const std::vector<Span>& spans() const { return spans_; }
  Bytes read_stored(const Span& s) const { return stored_->read_vec(s.stored, s.clen); }
  static bool kraken_params(const Span& s, int& flags, int& first);

 private:
  void decode(const Span& s, u8* out);
  const Bytes* get(size_t span_index);
  void prefetch(u64 off, size_t n);

  SourcePtr stored_;
  std::vector<Span> spans_;
  std::vector<u64> file_offs_;
  u64 size_ = 0;
  // LRU cache of decoded spans
  std::mutex mu_;
  std::list<std::pair<size_t, Bytes>> lru_;
  std::unordered_map<size_t, std::list<std::pair<size_t, Bytes>>::iterator> map_;
  size_t cache_max_ = 64;
};

}  // namespace ps5
