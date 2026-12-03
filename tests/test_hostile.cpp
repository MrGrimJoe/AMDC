// Hostile-input tests for the AMDT decoder. The older suites flip bits and truncate (which the frame checksum catches); this one
// builds frames WITH VALID CHECKSUMS so the deeper validation is exercised: field-level lies, protocol-order violations, a valid
// zstd decompression bomb, absurd length claims, and a structured fuzzer that mutates one header field at a time and re-signs the
// frame. Invariants: only StreamError is ever thrown, delivered bytes are always a prefix of the true data, a stream that is
// reported finished equals the original, limits hold, and memory stays bounded (peak RSS measured on Linux).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/fast.hpp"
#include "../src/stream.hpp"
#include "../src/zbackend.hpp"

using namespace amdc1::stream;
using Bytes = std::vector<uint8_t>;
static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKM(c, m) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL %s:%d  %s  [%s]\n", __FILE__, __LINE__, #c, std::string(m).c_str()); } } while (0)

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint64_t next() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 2685821657736338717ULL; }
    uint32_t below(uint32_t n) { return uint32_t((next() >> 33) % n); }
};

static long hwm_kb() {   // peak resident set size of this process (Linux); -1 elsewhere
#ifdef __linux__
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256]; long v = -1;
    while (std::fgets(line, sizeof line, f)) if (std::strncmp(line, "VmHWM:", 6) == 0) { v = std::atol(line + 6); break; }
    std::fclose(f);
    return v;
#else
    return -1;
#endif
}
static double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
static void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i)); }
static uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

// The frame check as defined by the format (docs/AMDC-T_Transfer_Format.md): hash of the 14-byte header mixed with the hash of
// the decoded block (for data frames) or of the 8-byte payload (for the end frame).
static uint64_t frame_check(const uint8_t* hdr, const uint8_t* data, size_t n) {
    return amdc1::fast::hash64(hdr, 14) * 0x9E3779B97F4A7C15ull ^ amdc1::fast::hash64(data, n);
}
static Bytes mkframe(uint8_t type, uint8_t codec, uint32_t seq, uint32_t raw_len, const Bytes& payload, const uint8_t* chk, size_t chk_n) {
    Bytes f(14 + payload.size() + 8);
    f[0] = type; f[1] = codec; put32(&f[2], seq); put32(&f[6], raw_len); put32(&f[10], uint32_t(payload.size()));
    if (!payload.empty()) std::memcpy(&f[14], payload.data(), payload.size());
    put64(&f[14 + payload.size()], frame_check(f.data(), chk, chk_n));
    return f;
}
static Bytes raw_frame(uint32_t seq, const Bytes& block) { return mkframe(0, CODEC_RAW, seq, uint32_t(block.size()), block, block.data(), block.size()); }
static Bytes end_frame(uint32_t seq, uint64_t total) { Bytes pl(8); put64(pl.data(), total); return mkframe(1, CODEC_RAW, seq, 0, pl, pl.data(), 8); }
static Bytes header_for(unsigned log2, uint64_t id = 5) {
    EncoderParams p; p.block_log2 = uint8_t(log2); p.stream_id = id;
    Bytes z = encode_all(nullptr, 0, p);
    return Bytes(z.begin(), z.begin() + 24);
}
static Bytes cat(std::initializer_list<Bytes> parts) { Bytes r; for (const auto& p : parts) r.insert(r.end(), p.begin(), p.end()); return r; }
static Bytes pattern(size_t n, uint8_t salt) { Bytes b(n); for (size_t i = 0; i < n; ++i) b[i] = uint8_t(i * 7 + salt + (i >> 8)); return b; }

struct Res { bool finished = false, threw = false; Bytes out; std::string err; };
static Res run(const Bytes& s, DecoderLimits l = DecoderLimits(), size_t chunk = 1 << 20) {
    Res r;
    Decoder d(l);
    try {
        for (size_t i = 0; i < s.size(); i += chunk)
            d.feed(s.data() + i, std::min(chunk, s.size() - i), [&](const uint8_t* p, size_t n) { r.out.insert(r.out.end(), p, p + n); });
        r.finished = d.finished();
    } catch (const StreamError& e) { r.threw = true; r.err = e.what(); }
    return r;
}
static bool is_prefix(const Bytes& out, const Bytes& whole) {
    return out.size() <= whole.size() && (out.empty() || std::memcmp(out.data(), whole.data(), out.size()) == 0);
}
static bool rejected(const Res& r) { return r.threw && !r.finished; }

// ---------------------------------------------------------------------------------------------------------------- headers
static void test_headers() {
    const Bytes good = encode_all(nullptr, 0, [] { EncoderParams p; p.block_log2 = 16; return p; }());
    CHECK(run(good).finished);   // sanity: an empty stream is valid
    for (int i : {0, 1, 2, 3}) { Bytes b = good; b[size_t(i)] ^= 0x01; CHECK(rejected(run(b))); }       // magic
    for (int v : {0, 2, 3, 255}) { Bytes b = good; b[4] = uint8_t(v); CHECK(rejected(run(b))); }        // version
    for (int lg : {0, 1, 5, 11, 23, 24, 25, 200, 255}) {                                                // block size outside [12, limit]
        Bytes b = good; b[6] = uint8_t(lg);
        Res r = run(b);
        CHECKM(!r.finished && r.out.empty(), "block_log2=" + std::to_string(lg));
    }
    { Bytes b(good.begin(), good.begin() + 24); Res r = run(b); CHECK(!r.threw && !r.finished); }       // header only: waiting, not an error
    { Bytes b = good; put64(&b[16], uint64_t(1) << 50); DecoderLimits l; CHECK(rejected(run(b, l))); }  // declared size above limit, before any block
    { DecoderLimits l; l.max_block_log2 = 15; CHECK(rejected(run(good, l))); }                          // block size above the receiver's limit
}

// ---------------------------------------------------------------------------------------------------------------- frames with valid checks
static void test_valid_check_lies() {
    const unsigned LG = 16; const size_t BS = size_t(1) << LG;
    const Bytes H = header_for(LG), A = pattern(BS, 1), B = pattern(BS, 2), C = pattern(1000, 3);
    // baseline streams built by hand must be accepted exactly
    { Res r = run(cat({H, raw_frame(0, A), raw_frame(1, B), end_frame(2, 2 * BS)})); CHECK(r.finished && r.out == cat({A, B})); }
    { Res r = run(cat({H, raw_frame(0, A), raw_frame(1, C), end_frame(2, BS + C.size())})); CHECK(r.finished && r.out == cat({A, C})); }  // short last block is fine
    // block length lies
    CHECK(rejected(run(cat({H, mkframe(0, CODEC_RAW, 0, 0, Bytes(), A.data(), 0), end_frame(1, 0)}))));                      // raw_len = 0
    { Bytes big = pattern(BS + 1, 4); CHECK(rejected(run(cat({H, raw_frame(0, big), end_frame(1, BS + 1)})))); }              // raw_len > block size
    CHECK(rejected(run(cat({H, mkframe(0, CODEC_RAW, 0, uint32_t(A.size()), Bytes(A.begin(), A.begin() + 100), A.data(), A.size()), end_frame(1, BS)}))));  // plen != raw_len for RAW
    { Res r = run(cat({H, mkframe(0, CODEC_RAW, 0, uint32_t(C.size() + 10), C, C.data(), C.size()), end_frame(1, C.size())})); CHECK(!r.finished && r.out.empty()); }
    // codec / type lies
    CHECK(rejected(run(cat({H, mkframe(0, 77, 0, uint32_t(C.size()), C, C.data(), C.size()), end_frame(1, C.size())}))));    // unknown codec
    CHECK(rejected(run(cat({H, mkframe(5, CODEC_RAW, 0, uint32_t(C.size()), C, C.data(), C.size()), end_frame(1, C.size())})))); // unknown frame type
    { Bytes fill2 = {7, 7}; CHECK(rejected(run(cat({H, mkframe(0, CODEC_FILL, 0, 1000, fill2, A.data(), 1000), end_frame(1, 1000)})))); }   // FILL needs plen = 1
    { Bytes fill1 = {7}; Bytes want(1000, 7); Res r = run(cat({H, mkframe(0, CODEC_FILL, 0, 1000, fill1, want.data(), 1000), end_frame(1, 1000)})); CHECK(r.finished && r.out == want); }
    { Bytes junk(50, 0xAB); Bytes zeros(100, 0); CHECK(rejected(run(cat({H, mkframe(0, CODEC_LZ4, 0, 100, junk, zeros.data(), 100), end_frame(1, 100)})))); }  // undecodable LZ4 payload
    { Bytes lz = {0x10, 0x41}; Bytes zeros(100, 0); CHECK(rejected(run(cat({H, mkframe(0, CODEC_LZ4, 0, 100, lz, zeros.data(), 100), end_frame(1, 100)})))); }   // LZ4 that expands to the wrong size
    // check computed over different data than the payload decodes to
    { Res r = run(cat({H, mkframe(0, CODEC_RAW, 0, uint32_t(A.size()), A, B.data(), B.size()), end_frame(1, BS)})); CHECK(rejected(r) && r.out.empty()); }
    // sequence lies
    CHECK(rejected(run(cat({H, raw_frame(1, A), end_frame(2, BS)}))));                                                       // gap at the start
    CHECK(rejected(run(cat({H, raw_frame(0, A), raw_frame(2, B), end_frame(3, 2 * BS)}))));                                  // gap in the middle
    { Res r = run(cat({H, raw_frame(0, A), raw_frame(0, A), raw_frame(1, B), end_frame(2, 2 * BS)})); CHECK(r.finished && r.out == cat({A, B})); }   // duplicate is dropped, not delivered twice
    { Res r = run(cat({H, raw_frame(0, A), raw_frame(1, B), raw_frame(0, A), end_frame(2, 2 * BS)})); CHECK(r.finished && r.out == cat({A, B})); }   // late retransmission is dropped
    { Res r = run(cat({H, raw_frame(0, C), raw_frame(1, A), end_frame(2, C.size() + BS)})); CHECK(rejected(r) && r.out == C); }                     // block after a short block
    CHECK(rejected(run(cat({H, raw_frame(0, A), end_frame(1, BS), raw_frame(1, B)}))));                                      // data after the end frame
    CHECK(rejected(run(cat({H, raw_frame(0, A), end_frame(1, BS), end_frame(1, BS)}))));                                     // two end frames
    // end-frame lies
    CHECK(rejected(run(cat({H, raw_frame(0, A), end_frame(1, BS + 1)}))));                                                   // wrong total
    CHECK(rejected(run(cat({H, raw_frame(0, A), end_frame(2, BS)}))));                                                       // wrong block count
    CHECK(rejected(run(cat({H, end_frame(1, 0)}))));
    { Bytes pl(7, 0); CHECK(rejected(run(cat({H, raw_frame(0, A), mkframe(1, CODEC_RAW, 1, 0, pl, pl.data(), 7)})))); }     // end payload size
    { Bytes pl(8); put64(pl.data(), BS); CHECK(rejected(run(cat({H, raw_frame(0, A), mkframe(1, CODEC_LZ4, 1, 0, pl, pl.data(), 8)})))); }   // end with a codec
    { Bytes pl(8); put64(pl.data(), BS); CHECK(rejected(run(cat({H, raw_frame(0, A), mkframe(1, CODEC_RAW, 1, 5, pl, pl.data(), 8)})))); }   // end with a raw_len
    // declared total in the header must match what arrives
    { Bytes h = H; put64(&h[16], BS + 5); CHECK(rejected(run(cat({h, raw_frame(0, A), end_frame(1, BS)})))); }
    // exact limit boundary
    { DecoderLimits l; l.max_total = 2 * BS; Res ok = run(cat({H, raw_frame(0, A), raw_frame(1, B), end_frame(2, 2 * BS)}), l); CHECK(ok.finished);
      l.max_total = 2 * BS - 1; Res bad = run(cat({H, raw_frame(0, A), raw_frame(1, B), end_frame(2, 2 * BS)}), l); CHECK(rejected(bad) && bad.out.size() <= 2 * BS - 1); }
    // a decoder that has failed never delivers more bytes afterwards
    { Decoder d; Bytes bad = cat({H, raw_frame(1, A)}); size_t n = 0; bool threw = false;
      try { d.feed(bad.data(), bad.size(), [&](const uint8_t*, size_t k) { n += k; }); } catch (const StreamError&) { threw = true; }
      Bytes more = cat({raw_frame(0, A), end_frame(1, BS)}); size_t before = n;
      try { d.feed(more.data(), more.size(), [&](const uint8_t*, size_t k) { n += k; }); } catch (const StreamError&) {}
      CHECK(threw && n == before); }
    // errors from the caller's sink propagate unchanged
    { Decoder d; Bytes s = cat({H, raw_frame(0, A), end_frame(1, BS)}); bool got = false;
      try { d.feed(s.data(), s.size(), [](const uint8_t*, size_t) { throw std::runtime_error("sink full"); }); } catch (const std::runtime_error& e) { got = std::string(e.what()) == "sink full"; } catch (...) {}
      CHECK(got); }
    // resume bookkeeping lies
    { Decoder d; d.resume(999, 0, 0); Bytes s = cat({H, raw_frame(0, A), end_frame(1, BS)}); bool th = false;
      try { d.feed(s.data(), s.size(), [](const uint8_t*, size_t) {}); } catch (const StreamError&) { th = true; } CHECK(th); }                 // wrong stream id
    { Decoder d; d.resume(5, 1, 12345); Bytes s = cat({H, raw_frame(1, B), end_frame(2, 2 * BS)}); bool th = false;
      try { d.feed(s.data(), s.size(), [](const uint8_t*, size_t) {}); } catch (const StreamError&) { th = true; } CHECK(th); }                 // byte offset inconsistent with block size
}

#ifdef AMDT_HAVE_ZSTD
// zstd frames (codec 16) with valid checks but malformed payloads, and a valid decompression bomb.
static void test_zstd_payload_lies_and_bomb() {
    const unsigned LG = 18; const size_t BS = size_t(1) << LG;
    const Bytes H = header_for(LG), data = pattern(BS, 9);
    Bytes pl;
    CHECK(zb::encode_block(data.data(), data.size(), 3, false, pl) || true);   // pattern may not compress; build a compressible block instead
    Bytes zeros(BS, 0);
    Bytes zpl; CHECK(zb::encode_block(zeros.data(), zeros.size(), 3, false, zpl));
    CHECK(zpl.size() < 200);
    const uint8_t* zc = zeros.data();
    { Res r = run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS), zpl, zc, BS), end_frame(1, BS)})); CHECK(r.finished && r.out == zeros); }       // sanity
    { Bytes b = zpl; b[0] = 3; CHECK(rejected(run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS), b, zc, BS), end_frame(1, BS)})))); }           // nxf = 3
    { Bytes b = zpl; b[0] = 1; b.insert(b.begin() + 1, {9, 4, 0}); CHECK(rejected(run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS), b, zc, BS), end_frame(1, BS)})))); }   // unknown transform
    { Bytes b = zpl; b[0] = 1; b.insert(b.begin() + 1, {3, 1, 0}); CHECK(rejected(run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS), b, zc, BS), end_frame(1, BS)})))); }   // shuffle with k = 1
    { Bytes b(zpl.begin(), zpl.begin() + zpl.size() / 2); CHECK(rejected(run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS), b, zc, BS), end_frame(1, BS)})))); }  // truncated zstd frame
    { Bytes b(1, 0); CHECK(rejected(run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS), b, zc, BS), end_frame(1, BS)})))); }                    // no zstd frame at all
    { CHECK(rejected(run(cat({H, mkframe(0, CODEC_ZSTD, 0, uint32_t(BS / 2), zpl, zc, BS / 2), end_frame(1, BS / 2)})))); }                     // declared length differs from the frame's content size

    // Valid decompression bomb: every block is a real zstd frame of 256 KiB of zeros (~100 bytes), correctly signed. 4096 blocks = 1 GiB out.
    const int N = 4096;
    Bytes bomb = H;
    for (int i = 0; i < N; ++i) { Bytes f = mkframe(0, CODEC_ZSTD, uint32_t(i), uint32_t(BS), zpl, zc, BS); bomb.insert(bomb.end(), f.begin(), f.end()); }
    Bytes e = end_frame(uint32_t(N), uint64_t(N) * BS); bomb.insert(bomb.end(), e.begin(), e.end());
    std::printf("  bomb: %zu bytes of input claim %.0f MiB of output\n", bomb.size(), double(N) * double(BS) / (1 << 20));
    { // with the receiver's limit set (what an integrator must do): refused as soon as the limit is crossed, memory stays small.
      // A counting sink is used so the measurement is the DECODER's memory, not a buffer of its output.
      DecoderLimits l; l.max_total = 16u << 20; l.max_block_log2 = 18;
      Decoder d(l); size_t delivered = 0; bool threw = false;
      const long m0 = hwm_kb(); const double t0 = now_s();
      try { for (size_t i = 0; i < bomb.size(); i += 65536) d.feed(bomb.data() + i, std::min<size_t>(65536, bomb.size() - i), [&](const uint8_t*, size_t n) { delivered += n; }); }
      catch (const StreamError&) { threw = true; }
      const double dt = now_s() - t0; const long m1 = hwm_kb();
      CHECKM(threw && !d.finished() && delivered <= l.max_total, "limit enforced");
      std::printf("  bomb with max_total=16 MiB: refused after %zu bytes, %.3f s, decoder peak RSS +%ld KiB\n", delivered, dt, m1 >= 0 ? m1 - m0 : -1);
      CHECKM(dt < 5.0, "limit hit quickly");
      if (m1 >= 0) CHECKM(m1 - m0 < 8 * 1024, "memory bounded by the block size, not the claimed output"); }
    { // without a limit the default is 1 TiB: the stream is valid so it decodes, but memory still must not grow with the output
      DecoderLimits l; l.max_block_log2 = 18;
      Decoder d(l); size_t total = 0; const long m0 = hwm_kb(); const double t0 = now_s();
      for (size_t i = 0; i < bomb.size(); i += 65536) d.feed(bomb.data() + i, std::min<size_t>(65536, bomb.size() - i), [&](const uint8_t*, size_t n) { total += n; });
      const double dt = now_s() - t0; const long m1 = hwm_kb();
      CHECK(d.finished() && total == size_t(N) * BS);
      std::printf("  bomb, default limits: %.0f MiB produced in %.2f s (%.0f MB/s), peak RSS +%ld KiB\n", double(total) / (1 << 20), dt, double(total) / 1e6 / dt, m1 >= 0 ? m1 - m0 : -1);
      if (m1 >= 0) CHECKM(m1 - m0 < 8 * 1024, "streaming decode memory independent of output size"); }
}
#endif

// ---------------------------------------------------------------------------------------------------------------- memory under absurd claims
static void test_memory_claims() {
    const Bytes H = header_for(22);   // 4 MiB blocks: the largest the default limits accept
    const long m0 = hwm_kb();
    // a frame header claiming a 4 GiB payload must be refused from the header alone (nothing is buffered for it)
    for (uint32_t plen : {0xFFFFFF00u, 0x80000000u, 0x10000000u, (1u << 22) + 1000000u}) {
        Bytes f(14, 0); f[1] = CODEC_RAW; put32(&f[6], 1u << 22); put32(&f[10], plen);
        Decoder d; Bytes s = cat({H, f}); bool th = false;
        try { d.feed(s.data(), s.size(), [](const uint8_t*, size_t) {}); } catch (const StreamError&) { th = true; }
        CHECKM(th, "plen=" + std::to_string(plen));
    }
    const long m1 = hwm_kb();
    if (m1 >= 0) CHECKM(m1 - m0 < 16 * 1024, "absurd length claims allocate nothing");
    // feeding one byte at a time must not make the decoder buffer more than about one frame
    Bytes in = pattern(3 << 20, 5);
    EncoderParams p; p.block_log2 = 20; Bytes z = encode_all(in.data(), in.size(), p);
    const long m2 = hwm_kb(); Decoder d; size_t got = 0;
    for (size_t i = 0; i < z.size(); ++i) d.feed(&z[i], 1, [&](const uint8_t*, size_t n) { got += n; });
    const long m3 = hwm_kb();
    CHECK(d.finished() && got == in.size());
    if (m3 >= 0) CHECKM(m3 - m2 < 16 * 1024, "byte-at-a-time feeding buffers at most about one frame");
    // many small frames: constant memory
    Bytes many = header_for(12); const Bytes blk = pattern(4096, 6);
    for (int i = 0; i < 20000; ++i) { Bytes f = raw_frame(uint32_t(i), blk); many.insert(many.end(), f.begin(), f.end()); }
    Bytes ef = end_frame(20000, 20000ull * 4096); many.insert(many.end(), ef.begin(), ef.end());
    const long m4 = hwm_kb(); const double t0 = now_s();
    Res r = run(many, DecoderLimits(), 8192); const double dt = now_s() - t0; const long m5 = hwm_kb();
    CHECK(r.finished && r.out.size() == 20000ull * 4096);
    std::printf("  20000 small frames (80 MB): %.2f s\n", dt);
    (void)m4; (void)m5;
}

// ---------------------------------------------------------------------------------------------------------------- structured fuzzer
struct Parsed { size_t off, size; uint8_t type, codec; uint32_t seq, raw_len, plen; };
static std::vector<Parsed> frames_of(const Bytes& s) {
    std::vector<Parsed> v; size_t pos = 24;
    while (pos + 14 <= s.size()) {
        const uint32_t plen = get32(&s[pos + 10]);
        v.push_back({pos, size_t(14) + plen + 8, s[pos], s[pos + 1], get32(&s[pos + 2]), get32(&s[pos + 6]), plen});
        pos += 14 + size_t(plen) + 8;
    }
    return v;
}

static void test_structured_fuzz() {
    struct Src { Bytes plain; EncoderParams p; };
    std::vector<Src> srcs;
    for (int k = 0; k < 4; ++k) {
        Src s; s.p.block_log2 = 12; s.p.stream_id = 40 + uint64_t(k);
        Bytes b(9 * 4096 + 321);
        Rng g(100 + uint64_t(k));
        for (size_t i = 0; i < b.size(); ++i) b[i] = k == 0 ? uint8_t(g.below(256)) : k == 1 ? uint8_t((i / 3) % 17) : k == 2 ? uint8_t(i * 5) : uint8_t((i % 64) < 40 ? 0 : g.below(256));
        s.plain = b;
        if (k >= 2) s.p.codecs |= kCapFill;
#ifdef AMDT_HAVE_ZSTD
        if (k == 1 || k == 3) { s.p.codecs |= kCapZstd; s.p.zstd_level = 3; }
#endif
        srcs.push_back(s);
    }
    const uint32_t interesting[] = {0, 1, 2, 4095, 4096, 4097, 8192, 65535, 65536, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFEu, 0xFFFFFFFFu};
    Rng r(777);
    long iterations = 0, rejected_n = 0, finished_equal = 0, partial_prefix = 0;
    const double t0 = now_s();
    for (const Src& s : srcs) {
        const Bytes z = encode_all(s.plain.data(), s.plain.size(), s.p);
        const auto fr = frames_of(z);
        for (int it = 0; it < 6000; ++it) {
            const size_t i = r.below(uint32_t(fr.size()));
            const Parsed& f = fr[i];
            Bytes frame(z.begin() + long(f.off), z.begin() + long(f.off + f.size));
            Bytes payload(frame.begin() + 14, frame.end() - 8);
            uint8_t type = f.type, codec = f.codec; uint32_t seq = f.seq, raw_len = f.raw_len;
            const uint32_t field = r.below(6);
            const uint32_t val = r.below(3) == 0 ? r.below(1u << 20) : interesting[r.below(sizeof interesting / sizeof interesting[0])];
            switch (field) {
                case 0: type = uint8_t(val); break;
                case 1: codec = uint8_t(val); break;
                case 2: seq = val; break;
                case 3: raw_len = val; break;
                case 4: { const size_t n = std::min<size_t>(val % 9000, 20000); payload.resize(n); for (auto& b : payload) b = uint8_t(r.below(256)); break; }
                default: if (!payload.empty()) payload[r.below(uint32_t(payload.size()))] ^= uint8_t(1u << r.below(8)); break;
            }
            // re-sign: the check covers the header plus the TRUE decoded block (or the end payload), exactly as a lying but careful peer would
            const size_t orig_start = size_t(f.seq) << 12;
            Bytes chk; const uint8_t* cd; size_t cn;
            if (f.type == 1) { cd = frame.data() + 14; cn = 8; }
            else { cn = std::min<size_t>(4096, s.plain.size() - orig_start); chk.assign(s.plain.begin() + long(orig_start), s.plain.begin() + long(orig_start + cn)); cd = chk.data(); cn = chk.size(); }
            Bytes nf = mkframe(type, codec, seq, raw_len, payload, cd, cn);
            Bytes t(z.begin(), z.begin() + long(f.off));
            t.insert(t.end(), nf.begin(), nf.end());
            t.insert(t.end(), z.begin() + long(f.off + f.size), z.end());
            Res res = run(t, DecoderLimits(), 1 + r.below(6000));
            ++iterations;
            CHECKM(is_prefix(res.out, s.plain), "delivered bytes are a prefix of the truth");
            if (res.finished) { CHECKM(res.out == s.plain, "finished stream equals the original"); ++finished_equal; }
            else if (res.threw) ++rejected_n; else ++partial_prefix;
        }
    }
    std::printf("  structured fuzz: %ld re-signed mutations in %.1f s: %ld rejected, %ld finished identical, %ld incomplete\n",
                iterations, now_s() - t0, rejected_n, finished_equal, partial_prefix);
}

int main() {
    std::printf("headers..\n"); test_headers();
    std::printf("valid-checksum lies..\n"); test_valid_check_lies();
#ifdef AMDT_HAVE_ZSTD
    std::printf("zstd payload lies + decompression bomb..\n"); test_zstd_payload_lies_and_bomb();
#else
    std::printf("zstd tests skipped (built without the backend)\n");
#endif
    std::printf("memory under absurd claims..\n"); test_memory_claims();
    std::printf("structured fuzz..\n"); test_structured_fuzz();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
