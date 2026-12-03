#include "zbackend.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>

#ifdef AMDT_HAVE_ZSTD
#include "zstd.h"
#include "zxf.hpp"
#endif

namespace amdc1 {
namespace stream {
namespace zb {

#ifndef AMDT_HAVE_ZSTD

bool available() { return false; }
bool encode_block(const uint8_t*, size_t, int, bool, std::vector<uint8_t>&) { return false; }
bool decode_block(const uint8_t*, size_t, uint8_t*, size_t) { return false; }
double probe_speed(const uint8_t*, size_t, int) { return 0; }

#else

namespace {

using zxf::XfStep;

struct Ctx {
    ZSTD_CCtx* cc = ZSTD_createCCtx();
    ZSTD_DCtx* dc = ZSTD_createDCtx();
    std::vector<uint8_t> a, b, tmp, vbuf;
    ~Ctx() { ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc); }
};
// Contexts are expensive to create at high levels and the encoder starts fresh threads for every batch, so they live
// in a small shared pool instead of thread_local storage.
class Pool {
public:
    std::unique_ptr<Ctx> get() {
        { std::lock_guard<std::mutex> lk(m_); if (!free_.empty()) { auto c = std::move(free_.back()); free_.pop_back(); return c; } }
        return std::unique_ptr<Ctx>(new Ctx());
    }
    void put(std::unique_ptr<Ctx> c) { std::lock_guard<std::mutex> lk(m_); if (free_.size() < 64) free_.push_back(std::move(c)); }
private:
    std::mutex m_;
    std::vector<std::unique_ptr<Ctx>> free_;
};
Pool& pool() { static Pool p; return p; }
struct Lease {
    std::unique_ptr<Ctx> c = pool().get();
    ~Lease() { pool().put(std::move(c)); }
};

struct Chain { uint8_t n = 0; XfStep s[2]; };

const uint8_t* apply_chain(Ctx& c, const Chain& ch, const uint8_t* d, size_t n) {
    if (!ch.n) return d;
    c.a.resize(n);
    zxf::xf_fwd(ch.s[0], d, n, c.a.data());
    if (ch.n == 1) return c.a.data();
    c.b.resize(n);
    zxf::xf_fwd(ch.s[1], c.a.data(), n, c.b.data());
    return c.b.data();
}

size_t zlen(Ctx& c, const uint8_t* p, size_t n, int level) {
    size_t bound = ZSTD_compressBound(n);
    if (c.tmp.size() < bound) c.tmp.resize(bound);
    size_t r = ZSTD_compressCCtx(c.cc, c.tmp.data(), bound, p, n, level);
    return ZSTD_isError(r) ? n : r;
}
bool texty(const uint8_t* p, size_t n) {
    size_t t = 0;
    for (size_t i = 0; i < n; ++i) { uint8_t b = p[i]; t += (b >= 0x20 && b < 0x7F) || b == 9 || b == 10 || b == 13; }
    return t * 100 >= n * 92;
}
void top_strides(const uint8_t* p, size_t n, std::vector<unsigned>& out) {
    constexpr unsigned smax = 64;
    if (n < 2048) return;
    uint64_t eq[smax + 1] = {0}, sum = 0;
    for (unsigned s = 2; s <= smax; ++s) { uint64_t e = 0; for (size_t i = s; i < n; ++i) e += p[i] == p[i - s]; eq[s] = e; sum += e; }
    const uint64_t mean = sum / (smax - 1);
    for (int pick = 0; pick < 2; ++pick) {
        unsigned bs = 0; uint64_t be = 0;
        for (unsigned s = 2; s <= smax; ++s) if (eq[s] > be) { be = eq[s]; bs = s; }
        if (!bs || be <= mean * 3 / 2 + 64) break;
        out.push_back(bs); eq[bs] = 0;
    }
}

// Screens the block on up to three 8 KiB windows (zstd -1). `incompressible` is set when that saves < 3%. Otherwise, when
// transforms are allowed and the block is not text, a two-stage search picks a chain: stage 1 ranks every candidate on the
// first window with the fastest zstd level (cheap), stage 2 re-measures only the best three on all windows with zstd -1 and
// accepts a chain only if it beats the untransformed windows by at least 3%. The decision is made per block (never one
// global choice), which is what keeps mixed data safe, and is a pure function of the block, so output stays deterministic.
Chain select(Ctx& c, const uint8_t* d, size_t n, bool allow_xf, bool& incompressible) {
    constexpr size_t W = 8192;
    incompressible = false;
    struct Win { const uint8_t* p; size_t n; } w[3];
    int nw;
    if (n <= 3 * W) { w[0] = {d, n}; nw = 1; }
    else {
        nw = 3;
        const size_t pos[3] = {n / 6, n / 2, 5 * n / 6};
        for (int i = 0; i < 3; ++i) { size_t p = pos[i] & ~size_t(4095); if (p + W > n) p = n - W; w[i] = {d + p, W}; }
    }
    size_t tot = 0, text = 0, base = 0;
    for (int i = 0; i < nw; ++i) { tot += w[i].n; text += texty(w[i].p, w[i].n) ? w[i].n : 0; base += zlen(c, w[i].p, w[i].n, 1); }
    if (base * 100 >= tot * 97) { incompressible = true; return {}; }
    if (!allow_xf || text * 100 >= tot * 92) return {};

    std::vector<unsigned> strides;
    top_strides(w[0].p, w[0].n, strides);
    std::vector<Chain> cand;
    auto one = [&](uint8_t id, unsigned k) { Chain ch; ch.n = 1; ch.s[0] = {id, uint16_t(k)}; cand.push_back(ch); };
    auto two = [&](uint8_t i0, unsigned k0, uint8_t i1, unsigned k1) { Chain ch; ch.n = 2; ch.s[0] = {i0, uint16_t(k0)}; ch.s[1] = {i1, uint16_t(k1)}; cand.push_back(ch); };
    one(zxf::XF_X86, 0);
    for (unsigned k : {1u, 2u, 4u, 8u}) one(zxf::XF_DELTA, k);
    for (unsigned k : strides) if (k > 8) one(zxf::XF_DELTA, k);
    for (unsigned k : {2u, 4u, 8u}) { one(zxf::XF_WDELTA, k); two(zxf::XF_WDELTA, k, zxf::XF_SHUFFLE, k); }
    std::set<unsigned> sh = {2, 4, 8};
    for (unsigned k : strides) sh.insert(k);
    for (unsigned k : sh) { one(zxf::XF_SHUFFLE, k); two(zxf::XF_SHUFFLE, k, zxf::XF_DELTA, 1); }

    // stage 1: first window, fastest level
    const size_t base1 = zlen(c, w[0].p, w[0].n, -3);
    std::vector<std::pair<size_t, size_t>> ranked;   // (cost, candidate index)
    for (size_t i = 0; i < cand.size(); ++i) {
        const size_t cost = zlen(c, apply_chain(c, cand[i], w[0].p, w[0].n), w[0].n, -3);
        if (cost < base1) ranked.emplace_back(cost, i);
    }
    if (ranked.empty()) return {};
    std::sort(ranked.begin(), ranked.end());
    if (ranked.size() > 3) ranked.resize(3);

    // stage 2: all windows, zstd -1
    Chain best; size_t best_cost = base;
    for (const auto& r : ranked) {
        const Chain& ch = cand[r.second];
        size_t cost = 0;
        for (int i = 0; i < nw && cost < best_cost; ++i) cost += zlen(c, apply_chain(c, ch, w[i].p, w[i].n), w[i].n, 1);
        if (cost < best_cost) { best_cost = cost; best = ch; }
    }
    return best_cost * 100 <= base * 97 ? best : Chain{};
}

}  // namespace

bool available() { return true; }

bool encode_block(const uint8_t* d, size_t n, int level, bool transforms, std::vector<uint8_t>& payload) {
    if (n == 0) return false;
    level = std::max(-5, std::min(22, level));
    Lease L;
    Ctx& c = *L.c;
    bool incompressible = false;
    Chain ch;
    if (n >= 4096) ch = select(c, d, n, transforms, incompressible);
    if (incompressible) return false;
    const size_t bound = ZSTD_compressBound(n);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const size_t off = 1 + 3 * size_t(ch.n);
        payload.resize(off + bound);
        payload[0] = ch.n;
        for (int i = 0; i < ch.n; ++i) {
            payload[1 + 3 * size_t(i)] = ch.s[i].id;
            payload[2 + 3 * size_t(i)] = uint8_t(ch.s[i].k);
            payload[3 + 3 * size_t(i)] = uint8_t(ch.s[i].k >> 8);
        }
        const uint8_t* src = apply_chain(c, ch, d, n);
        size_t cs = ZSTD_compressCCtx(c.cc, payload.data() + off, bound, src, n, level);
        if (!ZSTD_isError(cs) && off + cs < n) { payload.resize(off + cs); return true; }
        if (!ch.n) return false;
        ch = Chain{};  // the transform did not help after all: retry untransformed
    }
    return false;
}

bool decode_block(const uint8_t* p, size_t plen, uint8_t* out, size_t n) {
    if (plen < 2 || n == 0) return false;
    const unsigned nxf = p[0];
    if (nxf > 2) return false;
    const size_t off = 1 + 3 * size_t(nxf);
    if (plen <= off) return false;
    XfStep s[2];
    for (unsigned i = 0; i < nxf; ++i) {
        s[i].id = p[1 + 3 * i];
        s[i].k = uint16_t(p[2 + 3 * i] | (p[3 + 3 * i] << 8));
        if (!zxf::xf_valid(s[i])) return false;
    }
    const unsigned long long fs = ZSTD_getFrameContentSize(p + off, plen - off);
    if (fs == ZSTD_CONTENTSIZE_ERROR || fs == ZSTD_CONTENTSIZE_UNKNOWN || fs != n) return false;
    Lease L;
    Ctx& c = *L.c;
    uint8_t* dst = out;
    if (nxf) { c.vbuf.resize(n); dst = c.vbuf.data(); }
    size_t r = ZSTD_decompressDCtx(c.dc, dst, n, p + off, plen - off);
    if (ZSTD_isError(r) || r != n) return false;
    if (nxf == 1) {
        zxf::xf_inv(s[0], c.vbuf.data(), n, out);
    } else if (nxf == 2) {
        c.a.resize(n);
        zxf::xf_inv(s[1], c.vbuf.data(), n, c.a.data());
        zxf::xf_inv(s[0], c.a.data(), n, out);
    }
    return true;
}

double probe_speed(const uint8_t* d, size_t n, int level) {
    if (n == 0) return 0;
    Lease L;
    Ctx& c = *L.c;
    const size_t bound = ZSTD_compressBound(n);
    if (c.tmp.size() < bound) c.tmp.resize(bound);
    const auto t0 = std::chrono::steady_clock::now();
    ZSTD_compressCCtx(c.cc, c.tmp.data(), bound, d, n, level);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return s > 0 ? double(n) / s : 0;
}

#endif  // AMDT_HAVE_ZSTD

}  // namespace zb
}  // namespace stream
}  // namespace amdc1
