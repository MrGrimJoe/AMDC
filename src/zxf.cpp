#include "zxf.hpp"

#include <algorithm>
#include <cstring>

namespace amdc1 { namespace zxf {

bool xf_valid(const XfStep& s) {
    switch (s.id) {
        case XF_DELTA:
        case XF_XOR: return s.k >= 1 && s.k <= 4096;
        case XF_SHUFFLE: return s.k >= 2 && s.k <= 4096;
        case XF_X86: return s.k == 0;
        case XF_WDELTA: return s.k == 2 || s.k == 4 || s.k == 8;
        default: return false;
    }
}

namespace {

template <int W>
inline uint64_t ldw(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < W; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}
template <int W>
inline void stw(uint8_t* p, uint64_t v) {
    for (int i = 0; i < W; ++i) p[i] = uint8_t(v >> (8 * i));
}
template <int W>
constexpr uint64_t wmask() { return W == 8 ? ~0ULL : ((1ULL << (8 * (W < 8 ? W : 7))) - 1); }

template <int W>
void wdelta_fwd(const uint8_t* in, size_t n, uint8_t* out) {
    const size_t nw = n / W;
    uint64_t prev = 0;
    for (size_t i = 0; i < nw; ++i) {
        uint64_t v = ldw<W>(in + i * W);
        stw<W>(out + i * W, (v - prev) & wmask<W>());
        prev = v;
    }
    std::memcpy(out + nw * W, in + nw * W, n - nw * W);
}
template <int W>
void wdelta_inv(const uint8_t* in, size_t n, uint8_t* out) {
    const size_t nw = n / W;
    uint64_t prev = 0;
    for (size_t i = 0; i < nw; ++i) {
        uint64_t v = (ldw<W>(in + i * W) + prev) & wmask<W>();
        stw<W>(out + i * W, v);
        prev = v;
    }
    std::memcpy(out + nw * W, in + nw * W, n - nw * W);
}

// Rows per tile: keep a tile's working set (rows x k bytes) around 32 KiB.
inline size_t tile_rows(size_t k) { return std::max<size_t>(8, std::min<size_t>(64, 32768 / k)); }

}  // namespace

void xf_fwd(const XfStep& s, const uint8_t* in, size_t n, uint8_t* out) {
    if (n == 0) return;   // nothing to do (and the pointers may be null)
    const size_t k = s.k;
    switch (s.id) {
        case XF_DELTA: {
            const size_t h = k < n ? k : n;
            std::memcpy(out, in, h);
            for (size_t t = h; t < n; ++t) out[t] = uint8_t(in[t] - in[t - k]);
            break;
        }
        case XF_XOR: {
            const size_t h = k < n ? k : n;
            std::memcpy(out, in, h);
            for (size_t t = h; t < n; ++t) out[t] = uint8_t(in[t] ^ in[t - k]);
            break;
        }
        case XF_SHUFFLE: {
            const size_t rows = n / k, m = rows * k, B = tile_rows(k);
            // Tiled: for a group of B records every plane gets B consecutive bytes, so writes fill whole cache lines
            // instead of hopping `rows` bytes apart (power-of-two strides otherwise thrash the cache).
            for (size_t i0 = 0; i0 < rows; i0 += B) {
                const size_t ib = std::min(B, rows - i0);
                for (size_t j = 0; j < k; ++j) {
                    uint8_t* d = out + j * rows + i0;
                    const uint8_t* s = in + i0 * k + j;
                    for (size_t b = 0; b < ib; ++b) d[b] = s[b * k];
                }
            }
            std::memcpy(out + m, in + m, n - m);
            break;
        }
        case XF_X86: {
            std::memcpy(out, in, n);
            long lf = -10;
            for (size_t i = 0; i + 4 < n;) {
                const bool op = in[i] == 0xE8 || in[i] == 0xE9;
                if (op && long(i) - lf > 3 && (in[i + 4] == 0x00 || in[i + 4] == 0xFF)) {
                    uint32_t v = uint32_t(in[i + 1]) | uint32_t(in[i + 2]) << 8 | uint32_t(in[i + 3]) << 16;
                    uint32_t a = (v + uint32_t(i + 5)) & 0xFFFFFFu;
                    out[i + 1] = uint8_t(a); out[i + 2] = uint8_t(a >> 8); out[i + 3] = uint8_t(a >> 16);
                    i += 5;
                } else {
                    if (op) lf = long(i);
                    ++i;
                }
            }
            break;
        }
        case XF_WDELTA:
            if (k == 2) wdelta_fwd<2>(in, n, out);
            else if (k == 4) wdelta_fwd<4>(in, n, out);
            else wdelta_fwd<8>(in, n, out);
            break;
        default: std::memcpy(out, in, n);
    }
}

void xf_inv(const XfStep& s, const uint8_t* in, size_t n, uint8_t* out) {
    if (n == 0) return;   // nothing to do (and the pointers may be null)
    const size_t k = s.k;
    switch (s.id) {
        case XF_DELTA: {
            const size_t h = k < n ? k : n;
            std::memcpy(out, in, h);
            if (k == 1 && n > 1) {   // keep the running value in a register: the generic loop is bound by store-to-load forwarding
                uint8_t prev = out[0];
                for (size_t t = 1; t < n; ++t) { prev = uint8_t(in[t] + prev); out[t] = prev; }
            } else {
                for (size_t t = h; t < n; ++t) out[t] = uint8_t(in[t] + out[t - k]);
            }
            break;
        }
        case XF_XOR: {
            const size_t h = k < n ? k : n;
            std::memcpy(out, in, h);
            if (k == 1 && n > 1) {
                uint8_t prev = out[0];
                for (size_t t = 1; t < n; ++t) { prev = uint8_t(in[t] ^ prev); out[t] = prev; }
            } else {
                for (size_t t = h; t < n; ++t) out[t] = uint8_t(in[t] ^ out[t - k]);
            }
            break;
        }
        case XF_SHUFFLE: {
            const size_t rows = n / k, m = rows * k, B = tile_rows(k);
            for (size_t i0 = 0; i0 < rows; i0 += B) {
                const size_t ib = std::min(B, rows - i0);
                for (size_t j = 0; j < k; ++j) {
                    const uint8_t* s = in + j * rows + i0;
                    uint8_t* d = out + i0 * k + j;
                    for (size_t b = 0; b < ib; ++b) d[b * k] = s[b];
                }
            }
            std::memcpy(out + m, in + m, n - m);
            break;
        }
        case XF_X86: {
            std::memcpy(out, in, n);
            long lf = -10;
            for (size_t i = 0; i + 4 < n;) {
                const bool op = out[i] == 0xE8 || out[i] == 0xE9;
                if (op && long(i) - lf > 3 && (out[i + 4] == 0x00 || out[i + 4] == 0xFF)) {
                    uint32_t v = uint32_t(out[i + 1]) | uint32_t(out[i + 2]) << 8 | uint32_t(out[i + 3]) << 16;
                    uint32_t a = (v - uint32_t(i + 5)) & 0xFFFFFFu;
                    out[i + 1] = uint8_t(a); out[i + 2] = uint8_t(a >> 8); out[i + 3] = uint8_t(a >> 16);
                    i += 5;
                } else {
                    if (op) lf = long(i);
                    ++i;
                }
            }
            break;
        }
        case XF_WDELTA:
            if (k == 2) wdelta_inv<2>(in, n, out);
            else if (k == 4) wdelta_inv<4>(in, n, out);
            else wdelta_inv<8>(in, n, out);
            break;
        default: std::memcpy(out, in, n);
    }
}

std::string xf_name(const XfStep* steps, unsigned count) {
    if (count == 0) return "none";
    std::string r;
    for (unsigned i = 0; i < count; ++i) {
        if (i) r += "+";
        switch (steps[i].id) {
            case XF_DELTA: r += "delta"; break;
            case XF_XOR: r += "xor"; break;
            case XF_SHUFFLE: r += "shuffle"; break;
            case XF_X86: r += "x86"; break;
            case XF_WDELTA: r += "wdelta"; break;
            default: r += "?"; break;
        }
        if (steps[i].id != XF_X86) r += "(" + std::to_string(steps[i].k) + ")";
    }
    return r;
}

}}  // namespace amdc1::zxf
