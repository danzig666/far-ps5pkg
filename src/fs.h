// Filesystem/container model shared by readers and writers.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "source.h"

namespace ps5 {

struct Entry {
  std::wstring path;  // '/'-separated, no leading slash
  bool dir = false;
  u64 size = 0;       // logical size
  u64 pack_size = 0;  // stored size (compressed), 0 = same as size
  u64 mtime = 0;      // FILETIME ticks, 0 = unknown
  u64 ctime = 0;
  u64 atime = 0;
  u32 attrib = 0;     // Windows attributes (FILE_ATTRIBUTE_*), 0 = derive from dir
  u32 unix_mode = 0;  // POSIX mode bits incl. type, 0 = unknown
  std::wstring comment;
};

// A readable volume (filesystem image or package).
class Volume {
 public:
  virtual ~Volume() = default;
  virtual const std::vector<Entry>& entries() const = 0;
  // Opens a file entry's contents.
  virtual SourcePtr open(size_t index) = 0;
  // Short description shown as archive properties.
  virtual std::wstring kind() const = 0;
  virtual u64 phys_size() const = 0;
};
using VolumePtr = std::unique_ptr<Volume>;

// Item for writers: either a directory or a file with a content provider.
struct WriteItem {
  std::wstring path;  // '/'-separated
  bool dir = false;
  u64 size = 0;
  u64 mtime = 0;      // FILETIME ticks
  u32 unix_mode = 0;  // optional permission bits
  // Opens the item's data (called once, in layout order).
  std::function<std::unique_ptr<SeqReader>()> open;
};

// Output sink for writers. Writers emit the image strictly sequentially,
// except where noted (seek support is optional).
class Sink {
 public:
  virtual ~Sink() = default;
  virtual void write(const void* p, size_t n) = 0;
  virtual bool can_seek() const { return false; }
  virtual void seek(u64 /*pos*/) { throw IoError("output stream is not seekable"); }
  virtual u64 pos() const = 0;
  void zeros(u64 n);
};

// Progress / cancellation hook used by long operations.
struct Progress {
  std::function<void(u64 done, u64 total)> report;  // may throw Cancelled
  u64 total = 0, done = 0;
  void add(u64 n) { done += n; if (report) report(done, total); }
};

// Recursively collect a tree from WriteItems: sorts, adds missing parent dirs.
struct TreeNode {
  std::wstring name;
  bool dir = true;
  const WriteItem* item = nullptr;  // null for synthesized dirs/root
  std::vector<std::unique_ptr<TreeNode>> kids;
  TreeNode* parent = nullptr;
  // writer scratch
  u64 id = 0, a = 0, b = 0, c = 0;
  Bytes blob;
};
std::unique_ptr<TreeNode> build_tree(const std::vector<WriteItem>& items, bool case_insensitive_sort = true);

}  // namespace ps5
