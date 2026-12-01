// PS5 "nwonly" inner image: pfs_image.dat stored as NAPS spans (Kraken or raw), described by
// naps_pkg_layout.dat. NapsImage exposes the decoded logical image as a random-access Source,
// decoding only the spans a read touches. Safe for concurrent reads.
//
// SPDX-License-Identifier: GPL-2.0-or-later
// Written from the format notes in docs/naps-kraken.md.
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
  using Block = std::shared_ptr<const Bytes>;
  void plan(const Bytes& layout);
  Bytes decode(const Span& s) const;
  Block cached(size_t i);
  void remember(size_t i, Block b);
  void decode_many(const std::vector<size_t>& todo);

  SourcePtr stored_;
  std::vector<Span> spans_;
  std::vector<u64> file_offs_;
  u64 size_ = 0;
  // LRU cache of decoded spans; decoding itself runs outside the lock
  std::mutex mu_;
  std::list<std::pair<size_t, Block>> lru_;
  std::unordered_map<size_t, std::list<std::pair<size_t, Block>>::iterator> map_;
  size_t cache_max_ = 64;
};

}  // namespace ps5
