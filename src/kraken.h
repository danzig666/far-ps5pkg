// Kraken (Oodle newLZ) decoder for PS5 NAPS spans.
// C++ translation of LibProsperoPkg's KrakenDecoder (GPL-3.0-or-later), itself an index-based
// translation of the ooz decompressor. Supports raw and Huffman entropy arrays, both literal
// models, and the two-half (2 x 128 KiB) NAPS span framing.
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
