// AMDT: streaming transfer format on top of the AMDC-F block codec.
//
// Unlike the AMDF container (whole buffer, total size and one checksum at the end), AMDT is a sequence of
// independently decodable, individually checksummed frames. A sender can emit a frame as soon as one block of input
// exists; a receiver can decode and deliver it as soon as the frame has arrived. Memory use is O(block size x threads),
// never O(file size). Frames carry sequence numbers, so interrupted transfers resume at a block boundary and
// duplicated frames are ignored. See docs/AMDC-T_Transfer_Format.md for the byte-exact layout.
//
// Integrity checks detect corruption and truncation. They are NOT a MAC: use TLS (or another authenticated transport)
// underneath; AMDT never replaces transport security.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <vector>

namespace amdc1 {
namespace stream {

struct StreamError : std::runtime_error {
    explicit StreamError(const char* m) : std::runtime_error(m) {}
};

enum Codec : uint8_t {
    CODEC_RAW = 0,    // payload is the block, stored
    CODEC_LZ4 = 1,    // payload is one LZ4-format block (AMDC-F level 1/2), decodes to raw_len bytes
    CODEC_FILL = 2,   // payload is one byte, repeated raw_len times
    // 3..15 reserved for future built-in codecs (e.g. AMDC-F page levels, entropy-coded blocks)
    // 16..63 reserved for optional external backends, only ever sent after capability negotiation
    CODEC_ZSTD = 16,  // optional: payload = [nxf][nxf x (id, k)][zstd frame]; transforms undone after decoding (see docs)
};

constexpr uint32_t kCapLZ4 = 1u << CODEC_LZ4;
constexpr uint32_t kCapFill = 1u << CODEC_FILL;
constexpr uint32_t kCapRaw = 1u << CODEC_RAW;
constexpr uint32_t kCapZstd = 1u << CODEC_ZSTD;   // only ever advertised/agreed when built with the zstd backend
bool zstd_backend_available();                    // true when compiled with -DAMDT_HAVE_ZSTD
constexpr uint8_t kFormatVersion = 1;
constexpr uint64_t kUnknownLength = ~uint64_t(0);

// ---- capability negotiation ---------------------------------------------------------------------------------
// Each side sends a 12-byte Hello (any channel: an HTTP header, a QUIC/TLS extension, the first message of a custom
// protocol). negotiate() picks the common parameters or reports that the peer cannot be sent AMDT at all, in which
// case the sender MUST fall back to uncompressed or conventionally compressed transfer.
struct Hello {
    uint8_t min_version = kFormatVersion, max_version = kFormatVersion;
    uint8_t max_block_log2 = 22;      // largest block this side will buffer (2^n bytes), 12..24
    uint32_t codecs = kCapRaw | kCapLZ4 | kCapFill;   // bitmask of Codec ids this side can DECODE
    uint8_t max_level = 2;            // highest level the side is willing to run when it is the encoder
};
constexpr size_t kHelloSize = 12;
void hello_encode(const Hello& h, uint8_t out[kHelloSize]);
bool hello_decode(const uint8_t* in, size_t n, Hello& h);     // false: not an AMDT hello / malformed

struct Agreed {
    bool ok = false;                  // false: use the fallback, do not send AMDT
    uint8_t version = 0;
    uint8_t block_log2 = 0;
    uint32_t codecs = 0;              // codecs the sender may use
};
// `sender` = our Hello when we send, `receiver` = the peer's. Raw is always required so a stream can always be written.
Agreed negotiate(const Hello& sender, const Hello& receiver, uint8_t wanted_block_log2 = 18);

// ---- encoder ------------------------------------------------------------------------------------------------
struct EncoderParams {
    uint8_t block_log2 = 18;          // 12..24; 256 KiB default
    int level = 1;                    // AMDC-F block level: 1 fastest, 2 smaller
    unsigned threads = 1;             // >1: blocks are compressed in batches of `threads`, output order is preserved
    uint64_t total_length = kUnknownLength;   // if known, written in the header and verified by the decoder
    uint64_t stream_id = 0;           // identifies the stream across resumed sessions; 0 = pick from the clock
    uint32_t start_seq = 0;           // resume: the caller feeds input starting at byte start_seq << block_log2
    uint32_t codecs = kCapRaw | kCapLZ4 | kCapFill;   // negotiated set; only these are ever emitted
    bool probe_incompressible = true; // after a stored block, test a small sample before compressing the next one
    // zstd backend (only used when kCapZstd is in `codecs`; otherwise ignored):
    int zstd_level = 3;               // -5 (fastest) .. 22; with link_mbps > 0 this is the starting point
    bool transforms = true;           // per-block transform search (delta/shuffle/x86/word-delta chains)
    double link_mbps = 0;             // > 0: link-adaptive. Per block, pick RAW or a zstd level so that encoding keeps up
                                      // with a link of this speed (MB/s = 1e6 bytes/s). Output then depends on timing.
    int zstd_max_level = 19;          // ceiling for link-adaptive mode
};
using Sink = std::function<void(const uint8_t*, size_t)>;

class Encoder {
public:
    Encoder(const EncoderParams& p, Sink sink);
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;
    // Feed any amount of input. Complete blocks are compressed and handed to the sink; the rest is buffered.
    void push(const uint8_t* data, size_t n);
    // Flush the final partial block and write the END frame. The encoder is unusable afterwards.
    void finish();
    uint64_t stream_id() const;
    uint64_t bytes_in() const;        // raw bytes accepted so far in this session
    uint64_t bytes_out() const;       // bytes handed to the sink so far
private:
    struct Impl;
    Impl* impl_;
};

// ---- decoder ------------------------------------------------------------------------------------------------
struct DecoderLimits {
    uint8_t max_block_log2 = 22;      // reject streams whose declared block size is larger
    uint64_t max_total = uint64_t(1) << 40;   // reject streams (declared or actual) larger than this
};
using Output = std::function<void(const uint8_t*, size_t)>;

class Decoder {
public:
    explicit Decoder(const DecoderLimits& lim = DecoderLimits());
    ~Decoder();
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
    // Feed bytes exactly as received; chunk boundaries may fall anywhere. Decoded blocks are delivered to `out` in
    // order, as soon as the frame holding them is complete. Throws StreamError on any malformed, corrupt, oversized,
    // out-of-order (gap) or inconsistent input; after a throw the decoder must not be used again. Data delivered
    // before the throw was verified block by block.
    void feed(const uint8_t* data, size_t n, const Output& out);
    // Resume support: call on a fresh Decoder before feed(), with the values saved from the interrupted session.
    // The new session's header must carry the same stream_id and block size.
    void resume(uint64_t stream_id, uint32_t next_seq, uint64_t bytes_out);
    bool finished() const;            // END frame seen and verified
    uint32_t next_seq() const;        // first block not yet delivered (ask the sender to resume here)
    uint64_t bytes_out() const;       // total raw bytes delivered (including earlier sessions after resume())
    uint64_t stream_id() const;
    uint64_t duplicates_skipped() const;
private:
    struct Impl;
    Impl* impl_;
};

// Convenience: whole-buffer round trip through the streaming path (used by tests and tools).
std::vector<uint8_t> encode_all(const uint8_t* data, size_t n, const EncoderParams& p = EncoderParams());
std::vector<uint8_t> decode_all(const uint8_t* data, size_t n, const DecoderLimits& lim = DecoderLimits());

}  // namespace stream
}  // namespace amdc1
