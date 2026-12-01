// Kraken (Oodle newLZ) decoder for PS5 NAPS spans.
//
// SPDX-License-Identifier: GPL-2.0-or-later
// A new implementation (see kraken.cpp and docs/kraken.md). Supports stored and Huffman entropy
// arrays, both literal models, the trailing long-length substream and the two-half (2 x 128 KiB)
// NAPS span framing. tANS, RLE and multi-part arrays and scaled offsets are implemented but
// refused unless KRAKEN_UNTESTED_PATHS is defined, because no real data exercised them.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ps5 {

enum class KrakenStatus { Success = 0, Malformed = 1, UnsupportedEntropy = 2 };

// flags: 0x02 chunk0 newLZ, 0x01 chunk0 sub literals, 0x20 chunk1 newLZ, 0x10 chunk1 sub literals.
// first_chunk_comp: compressed length of the first 128 KiB half (only when out_n > 0x20000).
KrakenStatus kraken_decode_block(const uint8_t* payload, size_t payload_n, int flags, int first_chunk_comp,
                                 uint8_t* out, size_t out_n);

}  // namespace ps5
