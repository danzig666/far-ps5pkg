// Random-access byte sources, layered (sub-range, decrypting, decompressing).
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common.h"
#include <mutex>

namespace ps5 {

class Source {
 public:
  virtual ~Source() = default;
  virtual u64 size() const = 0;
  // Reads exactly n bytes at off; throws on short read.
  virtual void read(u64 off, void* buf, size_t n) = 0;

  Bytes read_vec(u64 off, size_t n) { Bytes b(n); if (n) read(off, b.data(), n); return b; }
};
using SourcePtr = std::shared_ptr<Source>;

// A window [off, off+len) of another source.
class SubSource : public Source {
 public:
  SubSource(SourcePtr base, u64 off, u64 len) : base_(std::move(base)), off_(off), len_(len) {}
  u64 size() const override { return len_; }
  void read(u64 off, void* buf, size_t n) override {
    if (off > len_ || n > len_ - off) throw FormatError("read past end of sub-range");
    base_->read(off_ + off, buf, n);
  }
 private:
  SourcePtr base_;
  u64 off_, len_;
};

// Bytes held in memory.
class MemSource : public Source {
 public:
  explicit MemSource(Bytes b) : b_(std::move(b)) {}
  u64 size() const override { return b_.size(); }
  void read(u64 off, void* buf, size_t n) override {
    if (off > b_.size() || n > b_.size() - off) throw FormatError("read past end of buffer");
    memcpy(buf, b_.data() + off, n);
  }
 private:
  Bytes b_;
};

// A source made of extents (logical offset -> physical offset in base). Gaps read as zeros.
struct Extent { u64 logical, physical, length; bool zero = false; };
class ExtentSource : public Source {
 public:
  ExtentSource(SourcePtr base, std::vector<Extent> ext, u64 size)
      : base_(std::move(base)), ext_(std::move(ext)), size_(size) {}
  u64 size() const override { return size_; }
  void read(u64 off, void* buf, size_t n) override;
 private:
  SourcePtr base_;
  std::vector<Extent> ext_;  // sorted by logical
  u64 size_;
};

// Sequential reader used by writers for file contents.
class SeqReader {
 public:
  virtual ~SeqReader() = default;
  // Returns bytes read (0 = end).
  virtual size_t read(void* buf, size_t n) = 0;
  // Fills n bytes; zero-fills past end of data. Returns bytes actually from the stream.
  size_t read_full(void* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
      size_t r = read((u8*)buf + got, n - got);
      if (!r) break;
      got += r;
    }
    if (got < n) memset((u8*)buf + got, 0, n - got);
    return got;
  }
};

class SourceSeqReader : public SeqReader {
 public:
  explicit SourceSeqReader(SourcePtr s) : s_(std::move(s)) {}
  size_t read(void* buf, size_t n) override {
    u64 left = s_->size() - pos_;
    if (n > left) n = (size_t)left;
    if (n) s_->read(pos_, buf, n);
    pos_ += n;
    return n;
  }
 private:
  SourcePtr s_;
  u64 pos_ = 0;
};

}  // namespace ps5
