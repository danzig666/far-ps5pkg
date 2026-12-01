// ps5img c pkg: builds a PS5 fake package from a folder with Sony's prospero-pub-cmd.exe.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <utility>
#include <vector>

int pkg_make(const std::wstring& out_pkg, const std::wstring& src_dir,
             const std::vector<std::pair<std::wstring, std::wstring>>& opts);
