// Minimal C++ integration of AMDT: encode, decode with hard limits, and resume an interrupted transfer.
// Build:  make examples        Run: ./build/amdt_cpp_example
#include <cstdio>
#include <cstring>
#include <vector>

#include "stream.hpp"

using namespace amdc1::stream;
using Bytes = std::vector<uint8_t>;

int main() {
    // some compressible application data: 16-byte records with slowly changing fields
    Bytes data(1 << 20);
    for (size_t i = 0; i + 16 <= data.size(); i += 16) { data[i] = uint8_t(i >> 4); data[i + 1] = uint8_t(i >> 12); data[i + 8] = uint8_t((i >> 4) % 7); }

    // 1. ENCODE. Parameters are fixed for the life of one stream: remember them if you may need to resume.
    EncoderParams p;
    p.block_log2 = 18;                  // 256 KiB blocks (the unit of verification, resume and parallelism)
    p.stream_id = 0x1234;               // any 64-bit id; a resumed stream must carry the same one
    if (zstd_backend_available()) {     // optional backend (codec 16); the peer must be able to decode it (see negotiate())
        p.codecs |= kCapZstd;
        p.zstd_level = 3;
    }
    Bytes stream;
    {
        Encoder enc(p, [&](const uint8_t* d, size_t n) { stream.insert(stream.end(), d, d + n); });   // sink gets stream bytes
        enc.push(data.data(), data.size());                                                          // call as often as you like
        enc.finish();                                                                                // writes the end frame
    }
    std::printf("encoded %zu -> %zu bytes\n", data.size(), stream.size());

    // 2. DECODE with limits. Always set them when the stream comes from outside your trust boundary.
    DecoderLimits lim;
    lim.max_total = 64u << 20;          // refuse to produce more than 64 MiB
    lim.max_block_log2 = 20;            // refuse blocks larger than 1 MiB (bounds the decoder's memory)
    Bytes out;
    try {
        Decoder dec(lim);
        // feed() accepts ANY chunking, including one byte at a time; the callback receives verified bytes only
        for (size_t i = 0; i < stream.size(); i += 4096)
            dec.feed(stream.data() + i, std::min<size_t>(4096, stream.size() - i), [&](const uint8_t* d, size_t n) { out.insert(out.end(), d, d + n); });
        if (!dec.finished()) { std::fprintf(stderr, "stream ended early\n"); return 1; }   // complete only after the end frame
    } catch (const StreamError& e) {
        std::fprintf(stderr, "bad stream: %s\n", e.what());   // corrupt / truncated / over limit; `out` still holds only verified bytes
        return 1;
    }
    if (out != data) { std::fprintf(stderr, "MISMATCH\n"); return 1; }
    std::printf("decoded %zu bytes, identical\n", out.size());

    // 3. RESUME an interrupted transfer. Pretend the connection died after 40% of the stream.
    Bytes stored;                       // what the receiver has durably stored so far (verified bytes only)
    Decoder first(lim);
    const size_t cut = stream.size() * 2 / 5;
    first.feed(stream.data(), cut, [&](const uint8_t* d, size_t n) { stored.insert(stored.end(), d, d + n); });
    const uint64_t rb = first.bytes_out() >> p.block_log2;           // last block boundary at or below what was delivered
    const uint64_t offset = rb << p.block_log2;
    stored.resize(offset);              // drop a delivered short final block, if any (it will be sent again)
    std::printf("interrupted: %zu verified bytes delivered, resuming at block %llu (byte %llu)\n", first.bytes_out(), (unsigned long long)rb, (unsigned long long)offset);

    EncoderParams q = p;                // the SENDER re-encodes the rest with the SAME parameters ...
    q.start_seq = uint32_t(rb);         // ... starting at that block
    Bytes rest;
    {
        Encoder enc(q, [&](const uint8_t* d, size_t n) { rest.insert(rest.end(), d, d + n); });
        enc.push(data.data() + offset, data.size() - offset);
        enc.finish();
    }
    Decoder second(lim);
    second.resume(first.stream_id(), uint32_t(rb), offset);          // the RECEIVER continues where it stopped
    second.feed(rest.data(), rest.size(), [&](const uint8_t* d, size_t n) { stored.insert(stored.end(), d, d + n); });
    if (!second.finished() || stored != data) { std::fprintf(stderr, "RESUME FAILED\n"); return 1; }
    std::printf("resumed transfer reassembled %zu bytes, identical (sent %zu of %zu stream bytes after the interruption)\n", stored.size(), rest.size(), stream.size());
    return 0;
}
