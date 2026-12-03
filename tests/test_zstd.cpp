// Tests for the optional zstd backend (AMDT codec 16): negotiation, round trips, per-block transforms, chunked feeding,
// determinism across thread counts, corruption/truncation/fuzz (never wrong output), malformed payloads, link-adaptive mode.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/stream.hpp"
#include "../src/zbackend.hpp"
#ifdef AMDT_HAVE_ZSTD
#include "../src/zxf.hpp"
#endif

using namespace amdc1::stream;
using Bytes = std::vector<uint8_t>;
static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

#ifdef AMDT_HAVE_ZSTD   // everything below needs the backend; without it only the negotiation fallbacks are tested (see main)

// Portable deterministic generator (integer math only).
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 88172645463325252ULL) {}
    uint64_t next() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 2685821657736338717ULL; }
    uint32_t below(uint32_t n) { return uint32_t((next() >> 33) % n); }
};
static void put32(Bytes& v, uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i))); }
static void put64(Bytes& v, uint64_t x) { for (int i = 0; i < 8; ++i) v.push_back(uint8_t(x >> (8 * i))); }

// kinds: 0 random, 1 text, 2 zeros, 3 32-byte records, 4 int16 2-ch sensor, 5 x86-like, 6 float32 walk, 7 mixed
static Bytes gen(int kind, size_t n, uint64_t seed) {
    Rng r(seed);
    Bytes v;
    v.reserve(n + 64);
    static const char* words[] = {"the ", "quick ", "brown ", "fox ", "jumps ", "over ", "lazy ", "dog ", "transfer ", "block ", "stream ", "\n"};
    uint32_t id = 0, ctr = 0, t = 0x41A00000u, la = 0x42060000u, lo = 0x42920000u;
    uint64_t ts = 1700000000000ULL;
    int32_t s0 = 0, s1 = 0;
    while (v.size() < n) {
        switch (kind) {
            case 0: put64(v, r.next()); break;
            case 1: { const char* w = words[r.below(12)]; v.insert(v.end(), w, w + std::strlen(w)); break; }
            case 2: v.push_back(0); break;
            case 3:
                id += 1 + r.below(2); ts += 1 + r.below(50);
                t += uint32_t(int(r.below(7)) - 3); la += uint32_t(int(r.below(5)) - 2); lo += uint32_t(int(r.below(5)) - 2);
                put32(v, id); put64(v, ts); put32(v, t); put32(v, la); put32(v, lo);
                v.push_back(uint8_t(r.below(10) < 7 ? 0 : r.below(4))); v.push_back(uint8_t(ctr)); v.push_back(uint8_t(ctr >> 8)); ctr += 3;
                for (int i = 0; i < 5; ++i) v.push_back(0);
                break;
            case 4:
                s0 += int(r.below(9)) - 4; s1 += int(r.below(7)) - 3;
                v.push_back(uint8_t(s0)); v.push_back(uint8_t(s0 >> 8)); v.push_back(uint8_t(s1)); v.push_back(uint8_t(s1 >> 8));
                break;
            case 5: {
                if (r.below(4) == 0) { v.push_back(0xE8); uint32_t d = r.below(1 << 20); v.push_back(uint8_t(d)); v.push_back(uint8_t(d >> 8)); v.push_back(uint8_t(d >> 16)); v.push_back(r.below(2) ? 0x00 : 0xFF); }
                else for (int i = 0; i < 3; ++i) v.push_back(uint8_t(r.below(256)));
                break;
            }
            case 6: t += uint32_t(int(r.below(9)) - 4); put32(v, t); break;
            default: { Bytes c = gen(int(r.below(7)), 1000 + r.below(9000), r.next()); v.insert(v.end(), c.begin(), c.end()); }
        }
    }
    v.resize(n);
    return v;
}

struct Frame { size_t off, size; uint8_t type, codec; uint32_t seq; };
static std::vector<Frame> frames_of(const Bytes& s) {
    std::vector<Frame> v;
    size_t pos = 24;
    while (pos + 14 <= s.size()) {
        auto le32 = [&](size_t o) { return uint32_t(s[o]) | uint32_t(s[o + 1]) << 8 | uint32_t(s[o + 2]) << 16 | uint32_t(s[o + 3]) << 24; };
        const uint32_t plen = le32(pos + 10), seq = le32(pos + 2);
        size_t sz = 14 + plen + 8;
        v.push_back({pos, sz, s[pos], s[pos + 1], seq});
        pos += sz;
    }
    return v;
}

static bool is_prefix(const Bytes& out, const Bytes& whole) {   // out must be exactly the first out.size() bytes of whole
    return out.size() <= whole.size() && (out.empty() || std::memcmp(out.data(), whole.data(), out.size()) == 0);
}

static EncoderParams zp(unsigned log2 = 16, int level = 3, unsigned threads = 1) {
    EncoderParams p;
    p.codecs = kCapRaw | kCapLZ4 | kCapFill | kCapZstd;
    p.block_log2 = uint8_t(log2); p.zstd_level = level; p.threads = threads; p.stream_id = 7;
    return p;
}

static void test_negotiation() {
    Hello a, b;
    a.codecs |= kCapZstd;
    b.codecs |= kCapZstd;
    CHECK(negotiate(a, b).ok && (negotiate(a, b).codecs & kCapZstd));
    CHECK(negotiate(a, Hello()).ok && !(negotiate(a, Hello()).codecs & kCapZstd));   // peer without zstd: never agreed
    CHECK(negotiate(Hello(), b).ok && !(negotiate(Hello(), b).codecs & kCapZstd));
    uint8_t hb[kHelloSize];
    hello_encode(a, hb);
    Hello back;
    CHECK(hello_decode(hb, sizeof hb, back) && (back.codecs & kCapZstd));
    bool threw = false;
    try { Encoder e(EncoderParams(), [](const uint8_t*, size_t) {}); EncoderParams q; q.codecs |= kCapZstd; q.zstd_level = 99; Encoder e2(q, [](const uint8_t*, size_t) {}); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);   // out-of-range zstd level rejected
}

static void test_roundtrips() {
    int cases = 0;
    for (int kind = 0; kind <= 7; ++kind)
        for (size_t n : {size_t(0), size_t(1), size_t(100), size_t(4095), size_t(4096), size_t(5000), size_t(65535), size_t(65536), size_t(65537), size_t(300000)})
            for (int lv : {-5, 3, 19}) {
                if (lv == 19 && n > 70000) continue;
                for (unsigned lg : {12u, 16u}) {
                    if (lg == 12 && n > 70000) continue;
                    Bytes in = gen(kind, n, 40 + kind);
                    EncoderParams p = zp(lg, lv);
                    Bytes z = encode_all(in.data(), in.size(), p);
                    CHECK(decode_all(z.data(), z.size()) == in);
                    p.threads = 3;
                    CHECK(encode_all(in.data(), in.size(), p) == z);      // identical output for any thread count
                    ++cases;
                }
            }
    std::printf("  round trips: %d cases\n", cases);
}

static void test_codec_choice_and_gain() {
    const size_t N = 1200000;
    Bytes rec = gen(3, N, 1), sen = gen(4, N, 2), flt = gen(6, N, 3), txt = gen(1, N, 4), rnd = gen(0, N, 5), zero = gen(2, N, 6), x86 = gen(5, N, 7);
    EncoderParams p = zp(18, 3), off = p;
    off.transforms = false;
    for (auto* d : {&rec, &sen, &flt}) {
        Bytes a = encode_all(d->data(), d->size(), p), b = encode_all(d->data(), d->size(), off);
        CHECK(a.size() * 10 < b.size() * 9);   // per-block transforms save at least 10% on structured data
        CHECK(decode_all(a.data(), a.size()) == *d);
    }
    Bytes a = encode_all(x86.data(), x86.size(), p), b = encode_all(x86.data(), x86.size(), off);
    CHECK(a.size() <= b.size() && decode_all(a.data(), a.size()) == x86);
    Bytes zt = encode_all(txt.data(), txt.size(), p);
    Bytes zt_off = encode_all(txt.data(), txt.size(), off);
    CHECK(zt == zt_off);                                // text is left untransformed
    int zstd_frames = 0;
    for (auto& f : frames_of(zt)) if (f.type == 0 && f.codec == CODEC_ZSTD) ++zstd_frames;
    CHECK(zstd_frames > 0);
    Bytes zr = encode_all(rnd.data(), rnd.size(), p);
    CHECK(zr.size() < rnd.size() + 1000);               // incompressible data: framing overhead only
    for (auto& f : frames_of(zr)) CHECK(f.type != 0 || f.codec == CODEC_RAW);
    Bytes zz = encode_all(zero.data(), zero.size(), p);
    for (auto& f : frames_of(zz)) CHECK(f.type != 0 || f.codec == CODEC_FILL);
    // mixed stream: codec is chosen per block
    Bytes mix = gen(7, 2000000, 9), zm = encode_all(mix.data(), mix.size(), p);
    CHECK(decode_all(zm.data(), zm.size()) == mix);
}

static void test_chunked_feed() {
    Bytes in = gen(7, 400000, 11), z = encode_all(in.data(), in.size(), zp(15, 3));
    for (size_t chunk : {size_t(1), size_t(7), size_t(1000), size_t(4096), size_t(100000)}) {
        Decoder d;
        Bytes out;
        for (size_t i = 0; i < z.size(); i += chunk)
            d.feed(z.data() + i, std::min(chunk, z.size() - i), [&](const uint8_t* p, size_t n) { out.insert(out.end(), p, p + n); });
        CHECK(d.finished() && out == in);
    }
}

static void test_malformed_payloads() {
    Bytes out(1000);
    CHECK(!zb::decode_block(nullptr, 0, out.data(), 1000));
    uint8_t p1[] = {3, 1, 1, 0, 1, 1, 0, 1, 1, 0, 0, 0, 0, 0};          // nxf = 3
    CHECK(!zb::decode_block(p1, sizeof p1, out.data(), 1000));
    uint8_t p2[] = {1, 9, 1, 0, 0x28, 0xB5, 0x2F, 0xFD, 0, 0};           // unknown transform id 9
    CHECK(!zb::decode_block(p2, sizeof p2, out.data(), 1000));
    uint8_t p3[] = {1, 3, 1, 0, 0x28, 0xB5, 0x2F, 0xFD, 0, 0};           // shuffle with k = 1 (invalid)
    CHECK(!zb::decode_block(p3, sizeof p3, out.data(), 1000));
    uint8_t p4[] = {0, 0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x00};              // zstd frame header with content size 0, wrong for n = 1000
    CHECK(!zb::decode_block(p4, sizeof p4, out.data(), 1000));
    Bytes data = gen(3, 1000, 1), pl;
    CHECK(zb::encode_block(data.data(), data.size(), 3, true, pl));
    Bytes ok(1000);
    CHECK(zb::decode_block(pl.data(), pl.size(), ok.data(), 1000) && ok == data);
    CHECK(!zb::decode_block(pl.data(), pl.size(), ok.data(), 999));      // wrong declared length
    CHECK(!zb::decode_block(pl.data(), pl.size() - 1, ok.data(), 1000)); // truncated payload
}

static void test_corruption_and_fuzz() {
    std::vector<Bytes> plains = {gen(3, 20000, 21), gen(1, 9000, 22), gen(7, 30000, 23), gen(4, 12000, 24)};
    long muts = 0, rejected = 0, identical = 0;
    Rng r(77);
    for (const Bytes& p : plains) {
        EncoderParams ep = zp(12, 3);   // 4 KiB blocks: many frames, small stream
        Bytes z = encode_all(p.data(), p.size(), ep);
        // every proper prefix must be incomplete, and everything delivered before the end must be correct
        size_t step = z.size() > 6000 ? 5 : 1;
        for (size_t cut = 0; cut < z.size(); cut += step) {
            Decoder d;
            Bytes out;
            bool threw = false;
            try { d.feed(z.data(), cut, [&](const uint8_t* q, size_t n) { out.insert(out.end(), q, q + n); }); } catch (const StreamError&) { threw = true; }
            CHECK(!d.finished());
            CHECK(is_prefix(out, p));
            (void)threw;
        }
        // every single-bit flip: rejected, or (header level/stream-id bytes only) decodes identically
        for (size_t i = 0; i < z.size(); i += (z.size() > 6000 ? 11 : 1))
            for (int bit = 0; bit < 8; ++bit) {
                Bytes m = z;
                m[i] ^= uint8_t(1u << bit);
                Decoder d;
                Bytes out;
                bool threw = false;
                try { d.feed(m.data(), m.size(), [&](const uint8_t* q, size_t n) { out.insert(out.end(), q, q + n); }); } catch (const StreamError&) { threw = true; }
                ++muts;
                CHECK(is_prefix(out, p));   // never wrong bytes
                if (threw || !d.finished()) ++rejected; else { ++identical; CHECK(out == p); }
            }
        // random multi-byte damage
        for (int i = 0; i < 1500; ++i) {
            Bytes m = z;
            for (int k = 0, nk = 1 + int(r.below(4)); k < nk; ++k) m[r.below(uint32_t(m.size()))] = uint8_t(r.below(256));
            Decoder d;
            Bytes out;
            bool threw = false;
            try { d.feed(m.data(), m.size(), [&](const uint8_t* q, size_t n) { out.insert(out.end(), q, q + n); }); } catch (const StreamError&) { threw = true; }
            ++muts;
            CHECK(is_prefix(out, p));
            if (threw || !d.finished()) ++rejected; else { ++identical; CHECK(out == p); }
        }
    }
    std::printf("  corruption: %ld mutations, %ld rejected, %ld decoded identically (flips that do not change the decoded data)\n", muts, rejected, identical);
}

static void test_duplicates_and_resume() {
    Bytes in = gen(7, 200000, 31);
    EncoderParams p = zp(14, 3);
    Bytes z = encode_all(in.data(), in.size(), p);
    auto fr = frames_of(z);
    // retransmitted frame in the middle of the stream is skipped, not delivered twice
    Bytes dup(z.begin(), z.begin() + long(fr[3].off + fr[3].size));
    dup.insert(dup.end(), z.begin() + long(fr[2].off), z.begin() + long(fr[2].off + fr[2].size));
    dup.insert(dup.end(), z.begin() + long(fr[3].off + fr[3].size), z.end());
    CHECK(decode_all(dup.data(), dup.size()) == in);
    // interrupted transfer resumes at the next block
    Decoder d1;
    Bytes got;
    size_t cut = fr[5].off + 7;   // mid-frame
    d1.feed(z.data(), cut, [&](const uint8_t* q, size_t n) { got.insert(got.end(), q, q + n); });
    const uint32_t next = d1.next_seq();
    CHECK(next == 5);
    EncoderParams q = p;
    q.start_seq = next;
    q.total_length = in.size();
    Bytes z2;
    Encoder e(q, [&](const uint8_t* d, size_t n) { z2.insert(z2.end(), d, d + n); });
    e.push(in.data() + (size_t(next) << p.block_log2), in.size() - (size_t(next) << p.block_log2));
    e.finish();
    Decoder d2;
    d2.resume(d1.stream_id(), next, d1.bytes_out());
    d2.feed(z2.data(), z2.size(), [&](const uint8_t* q2, size_t n) { got.insert(got.end(), q2, q2 + n); });
    CHECK(d2.finished() && got == in);
}

static void test_link_adaptive() {
    Bytes in = gen(1, 3000000, 51);
    EncoderParams p = zp(16, 3);
    // a link far faster than any codec: encoding cannot pay off, so (after the first blocks) blocks go out RAW
    p.link_mbps = 1e7;
    Bytes z = encode_all(in.data(), in.size(), p);
    CHECK(decode_all(z.data(), z.size()) == in);
    int raw = 0, total = 0;
    for (auto& f : frames_of(z)) if (f.type == 0) { ++total; raw += f.codec == CODEC_RAW; }
    CHECK(total > 40 && raw * 10 >= total * 8);
    // a very slow link: stays on zstd (never RAW), size no worse than the fixed default level
    p.link_mbps = 0.05;
    Bytes zs = encode_all(in.data(), in.size(), p);
    CHECK(decode_all(zs.data(), zs.size()) == in);
    for (auto& f : frames_of(zs)) CHECK(f.type != 0 || f.codec == CODEC_ZSTD);
    Bytes z3 = encode_all(in.data(), in.size(), zp(16, 3));
    CHECK(zs.size() <= z3.size() + 64);
    // with threads
    p.link_mbps = 5; p.threads = 3;
    Bytes zt = encode_all(in.data(), in.size(), p);
    CHECK(decode_all(zt.data(), zt.size()) == in);
}

#ifdef AMDT_HAVE_ZSTD
// Every transform must invert exactly for every length (including shorter than k and not a multiple of k).
static void test_transforms() {
    using namespace amdc1::zxf;
    const XfStep steps[] = {{XF_DELTA, 1}, {XF_DELTA, 3}, {XF_DELTA, 255}, {XF_DELTA, 4096}, {XF_XOR, 1}, {XF_XOR, 7},
                            {XF_SHUFFLE, 2}, {XF_SHUFFLE, 3}, {XF_SHUFFLE, 4}, {XF_SHUFFLE, 32}, {XF_SHUFFLE, 64}, {XF_SHUFFLE, 513},
                            {XF_SHUFFLE, 4096}, {XF_X86, 0}, {XF_WDELTA, 2}, {XF_WDELTA, 4}, {XF_WDELTA, 8}};
    for (const auto& s : steps) {
        CHECK(xf_valid(s));
        for (size_t n : {size_t(0), size_t(1), size_t(2), size_t(7), size_t(8), size_t(9), size_t(63), size_t(64), size_t(65), size_t(100),
                         size_t(4097), size_t(10000), size_t(70001), size_t(262144)})
            for (int kind : {0, 5, 4, 3}) {
                Bytes in = gen(kind, n, n + 1), f(n), b(n);
                xf_fwd(s, in.data(), n, f.data());
                xf_inv(s, f.data(), n, b.data());
                CHECK(in == b);
            }
    }
    CHECK(!xf_valid({XF_WDELTA, 3}) && !xf_valid({XF_SHUFFLE, 1}) && !xf_valid({9, 0}) && !xf_valid({XF_DELTA, 0}) && !xf_valid({XF_X86, 1}));
}
#endif

static void test_threads() {
    Bytes in = gen(7, 1500000, 61);
    for (int lv : {-5, 3, 9}) {
        Bytes a = encode_all(in.data(), in.size(), zp(15, lv, 1)), b = encode_all(in.data(), in.size(), zp(15, lv, 4));
        CHECK(a == b);
        CHECK(decode_all(b.data(), b.size()) == in);
    }
}

#endif  // AMDT_HAVE_ZSTD

int main(int argc, char** argv) {
    (void)argc; (void)argv;
#ifndef AMDT_HAVE_ZSTD
    std::printf("built without AMDT_HAVE_ZSTD: backend tests skipped\n");
    CHECK(!zstd_backend_available());
    bool threw = false;
    try { EncoderParams p; p.codecs |= kCapZstd; Encoder e(p, [](const uint8_t*, size_t) {}); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
    Hello a; a.codecs |= kCapZstd;
    CHECK(!(negotiate(a, a).codecs & kCapZstd));   // a build without the backend never agrees to codec 16
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
#else
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;   // threaded paths only (for ThreadSanitizer)
    CHECK(zstd_backend_available());
    std::printf("negotiation..\n"); test_negotiation();
    if (quick) {
        std::printf("quick: threaded paths..\n"); test_threads(); test_link_adaptive(); test_malformed_payloads();
        std::printf("%d checks, %d failed\n", g_checks, g_failed);
        return g_failed ? 1 : 0;
    }
    std::printf("transforms..\n"); test_transforms();
    std::printf("threads..\n"); test_threads();
    std::printf("round trips..\n"); test_roundtrips();
    std::printf("codec choice + transform gain..\n"); test_codec_choice_and_gain();
    std::printf("chunked feeding..\n"); test_chunked_feed();
    std::printf("malformed payloads..\n"); test_malformed_payloads();
    std::printf("corruption + fuzz..\n"); test_corruption_and_fuzz();
    std::printf("duplicates + resume..\n"); test_duplicates_and_resume();
    std::printf("link-adaptive..\n"); test_link_adaptive();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
#endif
}
