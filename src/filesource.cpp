// SPDX-License-Identifier: GPL-2.0-or-later
#include "filesource.h"

#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ps5 {

#ifdef _WIN32

FileSource::FileSource(const std::string& path) {
  std::wstring w = utf8_to_wide(path);
  HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) throw IoError("cannot open " + path, (long)GetLastError());
  LARGE_INTEGER sz;
  if (!GetFileSizeEx(h, &sz)) {
    CloseHandle(h);
    throw IoError("cannot read the size of " + path);
  }
  handle_ = h;
  size_ = (u64)sz.QuadPart;
}

FileSource::~FileSource() {
  if (handle_) CloseHandle((HANDLE)handle_);
}

void FileSource::read(u64 off, void* buf, size_t n) {
  if (off > size_ || n > size_ - off) throw FormatError("read past end of file");
  u8* p = (u8*)buf;
  while (n) {
    OVERLAPPED ov{};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD want = (DWORD)std::min<size_t>(n, 1u << 30), got = 0;
    if (!ReadFile((HANDLE)handle_, p, want, &got, &ov) || got == 0) throw IoError("file read failed");
    p += got;
    off += got;
    n -= got;
  }
}

#else

FileSource::FileSource(const std::string& path) {
  fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd_ < 0) throw IoError("cannot open " + path);
  struct stat st;
  if (fstat(fd_, &st) != 0) {
    ::close(fd_);
    throw IoError("cannot read the size of " + path);
  }
  size_ = (u64)st.st_size;
}

FileSource::~FileSource() {
  if (fd_ >= 0) ::close(fd_);
}

void FileSource::read(u64 off, void* buf, size_t n) {
  if (off > size_ || n > size_ - off) throw FormatError("read past end of file");
  u8* p = (u8*)buf;
  while (n) {
    ssize_t got = ::pread(fd_, p, std::min<size_t>(n, 1u << 30), (off_t)off);
    if (got <= 0) throw IoError("file read failed");
    p += got;
    off += (u64)got;
    n -= (size_t)got;
  }
}

#endif

}  // namespace ps5
