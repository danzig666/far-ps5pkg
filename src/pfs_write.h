#pragma once

#include "fs.h"

namespace ps5 {

struct PfsWriteOptions {
  u32 block_size = 0x10000;
  u64 version = 2;  // 2 = PS5, 1 = PS4
  bool case_insensitive = true;
  int zlib_level = 6;
  unsigned threads = 0;  // 0 = hardware concurrency
};

// Plain (unsigned, unencrypted, uncompressed) PFS image of a file tree (.ffpfs).
u64 pfs_tree_image_size(const std::vector<WriteItem>& items, const PfsWriteOptions& o);
void pfs_write_tree(const std::vector<WriteItem>& items, const PfsWriteOptions& o, Sink& out, Progress* prog);

// PFS image holding a single file `inner_name` whose content (raw_size bytes) is produced
// by `produce` into the given sink. With compress=true the file is stored PFSC-compressed
// (.ffpfsc); this needs a seekable output.
void pfs_write_single(const std::wstring& inner_name, u64 raw_size,
                      const std::function<void(Sink&)>& produce, bool compress,
                      const PfsWriteOptions& o, Sink& out, Progress* prog);

}  // namespace ps5
