// Interrupted-transfer test at the library level: cut a stream at EVERY byte offset, resume from what the decoder reports, and
// require the reassembled output to equal the original, for every codec combination. This also pins down the exact resume recipe
// documented in docs/INTEGRATION.md:
//     rb  = decoder.bytes_out() >> block_log2          // last block boundary at or below what was delivered
//     keep only the first (rb << block_log2) bytes of what you have stored  (drops a delivered short final block)
//     re-encode the rest with the SAME params, start_seq = rb;  new Decoder().resume(stream_id, rb, rb << block_log2)
#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/stream.hpp"

using namespace amdc1::stream;
using Bytes = std::vector<uint8_t>;
static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; if (g_failed < 20) std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Rng { uint64_t s; explicit Rng(uint64_t x) : s(x) {} uint64_t next() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 2685821657736338717ULL; } uint32_t below(uint32_t n) { return uint32_t((next() >> 33) % n); } };

static Bytes make(int kind, size_t n) {
    Bytes b(n); Rng r(500 + uint64_t(kind));
    for (size_t i = 0; i < n; ++i) b[i] = kind == 0 ? uint8_t(r.below(256)) : kind == 1 ? uint8_t((i / 5) % 23) : kind == 2 ? uint8_t(i * 3) : uint8_t((i % 100) < 70 ? 0 : r.below(256));
    return b;
}

static size_t g_step = 1;   // --quick samples every 11th cut offset (for slow emulated platforms); the full run uses every offset
static void one(const Bytes& plain, EncoderParams p, const char* label) {
    const unsigned lg = p.block_log2;
    const Bytes z = encode_all(plain.data(), plain.size(), p);
    Rng rnd(99);
    long cuts = 0, resumed = 0;
    for (size_t cut = 0; cut <= z.size(); cut = (cut == z.size() ? cut + 1 : std::min(cut + g_step, z.size()))) {
        Decoder d1; Bytes out1; bool threw = false;
        try { for (size_t i = 0; i < cut;) { size_t k = std::min<size_t>(1 + rnd.below(900), cut - i); d1.feed(z.data() + i, k, [&](const uint8_t* q, size_t n) { out1.insert(out1.end(), q, q + n); }); i += k; } }
        catch (const StreamError&) { threw = true; }
        ++cuts;
        CHECK(!threw);                                           // a clean truncation is "incomplete", never an error
        CHECK(d1.finished() == (cut == z.size()));
        CHECK(out1.size() <= plain.size() && (out1.empty() || std::memcmp(out1.data(), plain.data(), out1.size()) == 0));
        CHECK(d1.bytes_out() == out1.size());
        if (cut == z.size()) { CHECK(out1 == plain); continue; }
        if (cut < 24) continue;                                   // header not complete: nothing to resume, start over
        const uint64_t rb = d1.bytes_out() >> lg, roff = rb << lg;
        out1.resize(size_t(roff));
        EncoderParams q = p; q.start_seq = uint32_t(rb);
        Bytes z2;
        { Encoder e(q, [&](const uint8_t* s, size_t n) { z2.insert(z2.end(), s, s + n); });
          if (roff < plain.size()) e.push(plain.data() + roff, plain.size() - size_t(roff));
          e.finish(); }
        Decoder d2; d2.resume(d1.stream_id(), uint32_t(rb), roff); Bytes out2;
        d2.feed(z2.data(), z2.size(), [&](const uint8_t* s, size_t n) { out2.insert(out2.end(), s, s + n); });
        Bytes all = out1; all.insert(all.end(), out2.begin(), out2.end());
        CHECK(d2.finished());
        CHECK(all == plain);
        ++resumed;
    }
    std::printf("  %-28s stream %6zu B: %ld cut points, %ld resumed, all reassembled identically\n", label, z.size(), cuts, resumed);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--quick") == 0) g_step = 11;
    for (int kind = 0; kind < 4; ++kind) {
        for (size_t n : {size_t(9 * 4096 + 321), size_t(5 * 4096)}) {   // short final block, and an exact multiple of the block size
            EncoderParams p; p.block_log2 = 12; p.stream_id = 1000 + uint64_t(kind);
            if (kind >= 2) p.codecs |= kCapFill;
            const Bytes plain = make(kind, n);
            char label[64];
            std::snprintf(label, sizeof label, "builtin codecs, kind %d, n=%zu", kind, n);
            one(plain, p, label);
#ifdef AMDT_HAVE_ZSTD
            EncoderParams z = p; z.codecs |= kCapZstd; z.zstd_level = 3;
            std::snprintf(label, sizeof label, "zstd+transforms, kind %d, n=%zu", kind, n);
            one(plain, z, label);
#endif
        }
    }
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
