// Optional zstd backend for AMDT (codec id 16, see docs/AMDC-T_Transfer_Format.md).
// A block is optionally passed through a short chain of reversible byte transforms (delta / xor / byte-plane shuffle /
// x86 call filter / word delta) chosen per block, then compressed as one zstd frame. Compiled only with -DAMDT_HAVE_ZSTD
// (vendored in third_party/zstd); without it available() is false and AMDT behaves exactly as before.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace amdc1 {
namespace stream {
namespace zb {

bool available();

// Compress one block. Payload layout: [nxf u8][nxf x (id u8, k u16 LE)][zstd frame of the transformed block].
// Returns false when the block does not compress (caller should store it). Thread-safe.
bool encode_block(const uint8_t* raw, size_t len, int level, bool transforms, std::vector<uint8_t>& payload);

// Decode a payload into exactly raw_len bytes at out. Returns false on any malformed or corrupt input. Thread-safe.
bool decode_block(const uint8_t* payload, size_t plen, uint8_t* out, size_t raw_len);

// Measures how fast the backend compresses a sample at `level` (bytes/second, single thread). 0 if unavailable.
double probe_speed(const uint8_t* raw, size_t len, int level);

}  // namespace zb
}  // namespace stream
}  // namespace amdc1
