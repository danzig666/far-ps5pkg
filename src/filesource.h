// A read-only file as a Source, safe for concurrent reads (positioned reads, no shared file pointer).
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "source.h"

#include <string>

namespace ps5 {

class FileSource : public Source {
 public:
  // path: UTF-8 (converted to UTF-16 on Windows).
  explicit FileSource(const std::string& path);
  ~FileSource() override;
  FileSource(const FileSource&) = delete;
  FileSource& operator=(const FileSource&) = delete;
  u64 size() const override { return size_; }
  void read(u64 off, void* buf, size_t n) override;

 private:
  void* handle_ = nullptr;  // HANDLE on Windows
  int fd_ = -1;             // POSIX
  u64 size_ = 0;
};

}  // namespace ps5
