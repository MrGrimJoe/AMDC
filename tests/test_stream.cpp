// Tests for AMDT (streaming transfer format): round trips, chunked feeding, threads, resume, duplicates, gaps, corruption,
// truncation, limits, decompression bombs, negotiation. Every decode is compared byte for byte with the input.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#include "../src/stream.hpp"

using namespace amdc1::stream;
using Bytes = std::vector<uint8_t>;
static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::mt19937_64 rng(12345);
static Bytes make(const std::string& kind, size_t n) {
    Bytes b(n);
    if (kind == "zero") return b;
    if (kind == "random") { for (auto& c : b) c = uint8_t(rng()); return b; }
    if (kind == "text") {
        static const char* w[] = {"the ", "quick ", "brown ", "fox ", "jumps ", "over ", "lazy ", "dog ", "transfer ", "block ", "stream ", "\n"};
        size_t i = 0;
        while (i < n) { const char* s = w[rng() % 12]; for (; *s && i < n; ++s) b[i++] = uint8_t(*s); }
        return b;
    }
    if (kind == "mixed") {   // text, zeros and random in 100 KB runs: exercises per-block codec choice
        Bytes t = make("text", n), r = make("random", n);
        for (size_t i = 0; i < n; ++i) { size_t seg = (i / 100000) % 3; b[i] = seg == 0 ? t[i] : seg == 1 ? 0 : r[i]; }
        return b;
    }
    return b;
}
struct Frame { size_t off, size; uint8_t type, codec; uint32_t seq; };
static std::vector<Frame> frames_of(const Bytes& s) {
    std::vector<Frame> v;
    size_t pos = 24;
    while (pos + 14 <= s.size()) {
        auto le32 = [&](size_t o) { return uint32_t(s[o]) | uint32_t(s[o + 1]) << 8 | uint32_t(s[o + 2]) << 16 | uint32_t(s[o + 3]) << 24; };
        const uint32_t plen = le32(pos + 10);   // explicit little-endian: the format is LE on every host
        const uint32_t seq = le32(pos + 2);
        size_t sz = 14 + plen + 8;
        v.push_back({pos, sz, s[pos], s[pos + 1], seq});
        pos += sz;
    }
    return v;
}
static Bytes enc(const Bytes& in, EncoderParams p = EncoderParams()) { return encode_all(in.data(), in.size(), p); }
// Decodes with the given chunking; returns true if the stream finished cleanly. `got` holds everything delivered.
static bool dec_chunks(const Bytes& s, Bytes& got, size_t chunk, bool* threw = nullptr, DecoderLimits lim = DecoderLimits()) {
    Decoder d(lim);
    got.clear();
    if (threw) *threw = false;
    try {
        for (size_t i = 0; i < s.size(); i += chunk)
            d.feed(&s[i], std::min(chunk, s.size() - i), [&](const uint8_t* p, size_t n) { got.insert(got.end(), p, p + n); });
    } catch (const StreamError&) { if (threw) *threw = true; return false; }
    return d.finished();
}
static bool is_prefix(const Bytes& got, const Bytes& in) { return got.size() <= in.size() && (got.empty() || std::memcmp(got.data(), in.data(), got.size()) == 0); }

static void test_roundtrip() {
    EncoderParams p; p.block_log2 = 12;   // 4 KiB blocks so small inputs cover many blocks
    const size_t bs = 4096;
    const size_t sizes[] = {0, 1, 2, bs - 1, bs, bs + 1, 2 * bs, 5 * bs + 77, 40 * bs + 1};
    for (std::string kind : {"zero", "random", "text", "mixed"})
        for (size_t n : sizes) {
            Bytes in = make(kind, n), s = enc(in, p), out;
            CHECK(dec_chunks(s, out, s.size() + 1) && out == in);
            CHECK(dec_chunks(s, out, 1) && out == in);       // one byte at a time
            CHECK(dec_chunks(s, out, 7) && out == in);
            CHECK(dec_chunks(s, out, 4099) && out == in);
        }
    // random chunk sizes on both sides (encoder push and decoder feed)
    Bytes in = make("mixed", 700000);
    for (int rep = 0; rep < 20; ++rep) {
        Bytes s;
        Encoder e(p, [&](const uint8_t* d, size_t n) { s.insert(s.end(), d, d + n); });
        for (size_t i = 0; i < in.size();) { size_t k = std::min<size_t>(in.size() - i, 1 + rng() % 9000); e.push(&in[i], k); i += k; }
        e.finish();
        Decoder d;
        Bytes out;
        for (size_t i = 0; i < s.size();) { size_t k = std::min<size_t>(s.size() - i, 1 + rng() % 5000); d.feed(&s[i], k, [&](const uint8_t* q, size_t m) { out.insert(out.end(), q, q + m); }); i += k; }
        CHECK(d.finished() && out == in);
    }
    // default 256 KiB blocks, level 2, big input
    Bytes big = make("text", 3000000);
    EncoderParams p2; p2.level = 2;
    Bytes s = enc(big, p2), out;
    CHECK(dec_chunks(s, out, 65536) && out == big && s.size() < big.size() / 2);
    // codec choice per block
    Bytes mixed = make("mixed", 900000);
    auto fr = frames_of(enc(mixed, p));
    bool lz = false, raw = false, fill = false;
    for (auto& f : fr) if (f.type == 0) { lz |= f.codec == CODEC_LZ4; raw |= f.codec == CODEC_RAW; fill |= f.codec == CODEC_FILL; }
    CHECK(lz && raw && fill);
    // random data costs only framing overhead
    Bytes rnd = make("random", 4 << 20);
    CHECK(enc(rnd).size() < rnd.size() + rnd.size() / 1000);
}

static void test_threads_and_codecs() {
    Bytes in = make("mixed", 3000000);
    for (unsigned t : {1u, 2u, 3u, 8u}) {
        EncoderParams p; p.threads = t; p.block_log2 = 14;
        Bytes s = enc(in, p), out;
        CHECK(dec_chunks(s, out, 10000) && out == in);
    }
    EncoderParams a, b; a.threads = 1; b.threads = 4; a.block_log2 = b.block_log2 = 14; a.stream_id = b.stream_id = 99;
    CHECK(enc(in, a) == enc(in, b));    // output is identical for any thread count
    // restricted codec set: only raw -> no LZ/fill frames at all
    EncoderParams r; r.codecs = kCapRaw; r.block_log2 = 14;
    for (auto& f : frames_of(enc(in, r))) if (f.type == 0) CHECK(f.codec == CODEC_RAW);
}

static void test_resume_dup_gap() {
    EncoderParams p; p.block_log2 = 12; p.stream_id = 4242;
    Bytes in = make("mixed", 90 * 4096 + 500), s = enc(in, p);
    auto fr = frames_of(s);
    // interrupted transfer: receiver got the header and 30 whole frames plus half of the 31st
    Decoder d1;
    Bytes got;
    size_t cut = fr[30].off + fr[30].size / 2;
    d1.feed(s.data(), cut, [&](const uint8_t* q, size_t n) { got.insert(got.end(), q, q + n); });
    CHECK(d1.next_seq() == 30 && !d1.finished() && got.size() == 30 * 4096 && is_prefix(got, in));
    // resume: sender restarts at block next_seq, feeding input from that byte offset
    EncoderParams p2 = p; p2.start_seq = d1.next_seq(); p2.total_length = in.size();
    Bytes s2 = encode_all(in.data() + size_t(p2.start_seq) * 4096, in.size() - size_t(p2.start_seq) * 4096, p2);
    Decoder d2;
    d2.resume(d1.stream_id(), d1.next_seq(), d1.bytes_out());
    d2.feed(s2.data(), s2.size(), [&](const uint8_t* q, size_t n) { got.insert(got.end(), q, q + n); });
    CHECK(d2.finished() && got == in);
    // resume with the wrong stream id / wrong position is refused
    { Decoder d; d.resume(1, 30, 30 * 4096); bool t = false; try { d.feed(s2.data(), s2.size(), [](const uint8_t*, size_t) {}); } catch (const StreamError&) { t = true; } CHECK(t); }
    { Decoder d; d.resume(4242, 30, 30 * 4096 + 1); bool t = false; try { d.feed(s2.data(), s2.size(), [](const uint8_t*, size_t) {}); } catch (const StreamError&) { t = true; } CHECK(t); }
    // overlap on resume (sender restarts earlier than needed): duplicates are skipped, output still exact
    EncoderParams p3 = p; p3.start_seq = 20;
    Bytes s3 = encode_all(in.data() + 20 * 4096, in.size() - 20 * 4096, p3);
    Decoder d3;
    d3.resume(4242, 30, 30 * 4096);
    Bytes g3(in.begin(), in.begin() + 30 * 4096);
    d3.feed(s3.data(), s3.size(), [&](const uint8_t* q, size_t n) { g3.insert(g3.end(), q, q + n); });
    CHECK(d3.finished() && g3 == in && d3.duplicates_skipped() == 10);
    // a retransmitted frame in the middle is ignored
    Bytes dup(s.begin(), s.begin() + fr[10].off + fr[10].size);
    dup.insert(dup.end(), s.begin() + fr[10].off, s.begin() + fr[10].off + fr[10].size);
    dup.insert(dup.end(), s.begin() + fr[10].off + fr[10].size, s.end());
    Bytes out;
    CHECK(dec_chunks(dup, out, 999) && out == in);
    // a missing frame is detected, and what was delivered before it is correct
    Bytes gap(s.begin(), s.begin() + fr[5].off);
    gap.insert(gap.end(), s.begin() + fr[6].off, s.end());
    bool threw;
    CHECK(!dec_chunks(gap, out, 4096, &threw) && threw && is_prefix(out, in) && out.size() == 5 * 4096);
    // a missing END frame is a truncation
    Bytes noend(s.begin(), s.begin() + fr.back().off);
    CHECK(!dec_chunks(noend, out, 4096, &threw) && !threw && out == in);
    // data after END
    Bytes extra = s; extra.push_back(0);
    CHECK(!dec_chunks(extra, out, 4096, &threw) && threw);
}

static void test_corruption() {
    EncoderParams p; p.block_log2 = 12; p.stream_id = 7;
    Bytes in = make("mixed", 12 * 4096 + 100), s = enc(in, p), out;
    // truncation at every length: never a wrong byte, never "finished"
    for (size_t k = 0; k < s.size(); ++k) {
        Bytes t(s.begin(), s.begin() + k);
        bool threw;
        bool ok = dec_chunks(t, out, 513, &threw);
        CHECK(!ok && is_prefix(out, in));
    }
    // flip every bit of every byte: the result is either an error or exactly the original (a flip in an unchecked
    // informational header byte), and whatever was delivered before an error is a correct prefix
    int silent_equal = 0;
    for (size_t i = 0; i < s.size(); ++i)
        for (int bit = 0; bit < 8; ++bit) {
            Bytes t = s;
            t[i] ^= uint8_t(1 << bit);
            bool threw;
            bool ok = dec_chunks(t, out, 100000, &threw);
            if (ok) { CHECK(out == in); ++silent_equal; }   // accepted only if the output is exactly right
            else CHECK(is_prefix(out, in));
        }
    // Accepted-but-identical cases are legitimate: unchecked informational header bytes (level, stream id) and LZ payload
    // flips that decode to the same bytes (equivalent match offsets in repetitive data). Wrong output is what must never happen.
    CHECK(silent_equal < int(s.size()) * 8 / 4);
    // random multi-byte damage
    for (int rep = 0; rep < 3000; ++rep) {
        Bytes t = s;
        for (int k = 0, m = 1 + int(rng() % 6); k < m; ++k) t[rng() % t.size()] = uint8_t(rng());
        bool threw;
        bool ok = dec_chunks(t, out, 1 + rng() % 5000, &threw);
        if (ok) CHECK(out == in); else CHECK(is_prefix(out, in));
    }
    // swapped frames (reorder) are rejected
    auto fr = frames_of(s);
    Bytes sw(s.begin(), s.begin() + fr[2].off);
    sw.insert(sw.end(), s.begin() + fr[3].off, s.begin() + fr[3].off + fr[3].size);
    sw.insert(sw.end(), s.begin() + fr[2].off, s.begin() + fr[2].off + fr[2].size);
    sw.insert(sw.end(), s.begin() + fr[4].off, s.end());
    bool threw;
    CHECK(!dec_chunks(sw, out, 4096, &threw) && threw && is_prefix(out, in));
    // unknown codec id with a valid shape: rejected, not skipped
    Bytes uc = s; uc[fr[1].off + 1] = 33;
    CHECK(!dec_chunks(uc, out, 4096, &threw) && threw);
}

static void test_limits_and_bombs() {
    EncoderParams p; p.block_log2 = 14;
    Bytes in = make("text", 200000), s = enc(in, p), out;
    bool threw;
    DecoderLimits l1; l1.max_block_log2 = 13;
    CHECK(!dec_chunks(s, out, 4096, &threw, l1) && threw && out.empty());
    DecoderLimits l2; l2.max_total = 100000;
    CHECK(!dec_chunks(s, out, 4096, &threw, l2) && threw && out.size() <= 100000);
    EncoderParams pk = p; pk.total_length = in.size();
    CHECK(dec_chunks(enc(in, pk), out, 3333) && out == in);
    { // declared total larger than max_total is rejected at the header, before any block
        EncoderParams q = p; q.total_length = uint64_t(1) << 50; Bytes h(24);
        Bytes t; Encoder e(q, [&](const uint8_t* d, size_t n) { t.insert(t.end(), d, d + n); });
        try { e.finish(); } catch (const StreamError&) {}
        bool th = false; Decoder d; try { d.feed(t.data(), t.size(), [](const uint8_t*, size_t) {}); } catch (const StreamError&) { th = true; }
        CHECK(th);
    }
    // encoder enforces its own declared length
    { EncoderParams q = p; q.total_length = 10; Encoder e(q, [](const uint8_t*, size_t) {}); Bytes x(11); bool th = false; try { e.push(x.data(), x.size()); } catch (const StreamError&) { th = true; } CHECK(th); }
    { EncoderParams q = p; q.total_length = 10; Encoder e(q, [](const uint8_t*, size_t) {}); Bytes x(5); e.push(x.data(), x.size()); bool th = false; try { e.finish(); } catch (const StreamError&) { th = true; } CHECK(th); }
    // decompression bomb: a tiny LZ4 frame claiming a huge block. Build header + one frame by hand with a valid check
    // is not possible without the codec, so claim the expansion in a frame whose check is wrong: it must still be refused
    // by the expansion guard before any block decode.
    Bytes bomb = Bytes(s.begin(), s.begin() + 24);
    uint8_t fh[14 + 4 + 8] = {};
    fh[0] = 0; fh[1] = CODEC_LZ4; uint32_t seq = 0, rl = 1u << 14, pl = 4; std::memcpy(fh + 2, &seq, 4); std::memcpy(fh + 6, &rl, 4); std::memcpy(fh + 10, &pl, 4);
    bomb.insert(bomb.end(), fh, fh + sizeof fh);
    CHECK(!dec_chunks(bomb, out, 100, &threw) && threw && out.empty());
    // frame announcing an absurd payload length is rejected from its header alone
    Bytes big(s.begin(), s.begin() + 24);
    uint8_t fh2[14] = {}; uint32_t huge = 0xFFFFFF00u; fh2[1] = CODEC_RAW; std::memcpy(fh2 + 6, &rl, 4); std::memcpy(fh2 + 10, &huge, 4);
    big.insert(big.end(), fh2, fh2 + 14);
    CHECK(!dec_chunks(big, out, 100, &threw) && threw);
    // garbage and empty input
    Bytes junk(100, 0x55);
    CHECK(!dec_chunks(junk, out, 100, &threw) && threw);
    Decoder d; d.feed(nullptr, 0, [](const uint8_t*, size_t) {}); CHECK(!d.finished());
}

static void test_negotiation() {
    Hello a, b;
    uint8_t w[kHelloSize];
    hello_encode(a, w);
    Hello r;
    CHECK(hello_decode(w, kHelloSize, r) && r.codecs == a.codecs && r.max_block_log2 == a.max_block_log2);
    CHECK(!hello_decode(w, kHelloSize - 1, r));
    w[0] = 'X'; CHECK(!hello_decode(w, kHelloSize, r)); w[0] = 'A';
    Agreed g = negotiate(a, b, 18);
    CHECK(g.ok && g.version == 1 && g.block_log2 == 18 && (g.codecs & kCapLZ4));
    b.max_block_log2 = 16; CHECK(negotiate(a, b, 20).block_log2 == 16);
    Hello old; old.codecs = kCapRaw;       // peer can only take raw: we may still stream, but without LZ
    Agreed g2 = negotiate(a, old); CHECK(g2.ok && g2.codecs == kCapRaw);
    Hello nov; nov.min_version = nov.max_version = 2;          // a future-only peer: no common version -> fallback
    CHECK(!negotiate(a, nov).ok);
    Hello noraw; noraw.codecs = kCapLZ4; CHECK(!negotiate(a, noraw).ok);
    Hello far = a; far.codecs |= 1u << 20;   // unknown external codec bits are never agreed
    CHECK((negotiate(far, far).codecs & (1u << 20)) == 0);
    w[6] = 30; CHECK(!hello_decode(w, kHelloSize, r));   // block size out of range
}

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;   // skips the exhaustive single-thread corruption sweep (for TSan)
    test_roundtrip();
    test_threads_and_codecs();
    test_resume_dup_gap();
    if (!quick) test_corruption();
    test_limits_and_bombs();
    test_negotiation();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
