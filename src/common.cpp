// SPDX-License-Identifier: GPL-2.0-or-later
#include "fs.h"

#include <windows.h>
#include <algorithm>
#include <map>

namespace ps5 {

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

std::string wide_to_utf8(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

std::vector<std::wstring> split_path(const std::wstring& p) {
  std::vector<std::wstring> out;
  std::wstring cur;
  for (wchar_t c : p) {
    if (c == L'/' || c == L'\\') {
      if (!cur.empty() && cur != L".") out.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty() && cur != L".") out.push_back(cur);
  return out;
}

void ExtentSource::read(u64 off, void* buf, size_t n) {
  if (off > size_ || n > size_ - off) throw FormatError("read past end of file");
  u8* out = (u8*)buf;
  // binary search first extent with logical+length > off
  auto it = std::upper_bound(ext_.begin(), ext_.end(), off,
                             [](u64 v, const Extent& e) { return v < e.logical + e.length; });
  while (n) {
    if (it == ext_.end() || off < it->logical) {
      // hole
      u64 end = (it == ext_.end()) ? size_ : it->logical;
      size_t k = (size_t)std::min<u64>(n, end - off);
      memset(out, 0, k);
      out += k; off += k; n -= k;
      continue;
    }
    u64 in = off - it->logical;
    size_t k = (size_t)std::min<u64>(n, it->length - in);
    if (it->zero) memset(out, 0, k);
    else base_->read(it->physical + in, out, k);
    out += k; off += k; n -= k;
    ++it;
  }
}

void Sink::zeros(u64 n) {
  static const u8 z[65536] = {};
  while (n) {
    size_t k = (size_t)std::min<u64>(n, sizeof z);
    write(z, k);
    n -= k;
  }
}

static bool name_less(const std::wstring& a, const std::wstring& b, bool ci) {
  if (!ci) return a < b;
  int r = CompareStringOrdinal(a.data(), (int)a.size(), b.data(), (int)b.size(), TRUE);
  if (r == CSTR_EQUAL) return a < b;
  return r == CSTR_LESS_THAN;
}

std::unique_ptr<TreeNode> build_tree(const std::vector<WriteItem>& items, bool ci) {
  auto root = std::make_unique<TreeNode>();
  // map of path (lowercase) -> node, to merge duplicates and parents
  std::map<std::wstring, TreeNode*> index;
  auto key_of = [&](const std::wstring& s) {
    std::wstring k = s;
    if (ci) CharLowerBuffW(k.data(), (DWORD)k.size());
    return k;
  };
  for (const auto& it : items) {
    auto parts = split_path(it.path);
    if (parts.empty()) continue;
    TreeNode* cur = root.get();
    std::wstring acc;
    for (size_t i = 0; i < parts.size(); i++) {
      acc += (i ? L"/" : L"") + parts[i];
      bool last = i + 1 == parts.size();
      auto k = key_of(acc);
      auto f = index.find(k);
      if (f != index.end()) {
        cur = f->second;
        if (last) {
          // later item wins (e.g. a replaced file)
          cur->item = &it;
          cur->dir = it.dir;
          cur->name = parts[i];
        } else if (!cur->dir) {
          throw IoError("path conflict: file used as directory: " + wide_to_utf8(acc));
        }
        continue;
      }
      auto n = std::make_unique<TreeNode>();
      n->name = parts[i];
      n->parent = cur;
      n->dir = last ? it.dir : true;
      if (last) n->item = &it;
      TreeNode* raw = n.get();
      cur->kids.push_back(std::move(n));
      index[k] = raw;
      cur = raw;
    }
  }
  // sort recursively
  std::function<void(TreeNode*)> sort_rec = [&](TreeNode* n) {
    std::sort(n->kids.begin(), n->kids.end(), [&](const auto& a, const auto& b) {
      return name_less(a->name, b->name, ci);
    });
    for (auto& k : n->kids) if (k->dir) sort_rec(k.get());
  };
  sort_rec(root.get());
  return root;
}

}  // namespace ps5
