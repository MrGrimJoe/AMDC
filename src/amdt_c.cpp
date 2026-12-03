#include "amdt_c.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "stream.hpp"

using namespace amdc1::stream;

namespace {
struct Queue {
    std::vector<uint8_t> buf;
    size_t rd = 0;
    void put(const uint8_t* p, size_t n) { buf.insert(buf.end(), p, p + n); }
    size_t take(void* dst, size_t cap) {
        const size_t k = std::min(cap, buf.size() - rd);
        if (k) std::memcpy(dst, buf.data() + rd, k);
        rd += k;
        if (rd == buf.size()) { buf.clear(); rd = 0; }
        else if (rd > (1u << 20) && rd * 2 > buf.size()) { buf.erase(buf.begin(), buf.begin() + long(rd)); rd = 0; }
        return k;
    }
    size_t pending() const { return buf.size() - rd; }
};
}  // namespace

struct amdt_encoder {
    std::unique_ptr<Encoder> e;
    Queue out;
    bool done = false, failed = false;
};
struct amdt_decoder {
    Decoder d;
    Queue out;
    std::string err;
    bool failed = false;
    explicit amdt_decoder(const DecoderLimits& l) : d(l) {}
};

extern "C" {

const char* amdt_version(void) { return zstd_backend_available() ? "amdt 0.2 (codecs: raw, lz4, fill, zstd+transforms)" : "amdt 0.2 (codecs: raw, lz4, fill)"; }
int amdt_has_zstd(void) { return zstd_backend_available() ? 1 : 0; }

amdt_encoder* amdt_encoder_new(int zstd_level, int block_log2, int threads, double link_mbps, int transforms) {
    if (block_log2 < 12 || block_log2 > 24 || link_mbps < 0) return nullptr;
    try {
        std::unique_ptr<amdt_encoder> h(new amdt_encoder());
        EncoderParams p;
        p.block_log2 = uint8_t(block_log2);
        p.threads = threads > 1 ? unsigned(threads) : 1u;
        if (zstd_level != AMDT_NO_ZSTD && zstd_backend_available()) {
            if (zstd_level < -5 || zstd_level > 22) return nullptr;
            p.codecs |= kCapZstd; p.zstd_level = zstd_level; p.transforms = transforms != 0; p.link_mbps = link_mbps;
        }
        amdt_encoder* raw = h.get();
        h->e.reset(new Encoder(p, [raw](const uint8_t* d, size_t n) { raw->out.put(d, n); }));
        return h.release();
    } catch (...) { return nullptr; }
}
int amdt_encoder_push(amdt_encoder* e, const void* data, size_t n) {
    if (!e || (!data && n)) return AMDT_ERR_ARG;
    if (e->done || e->failed) return AMDT_ERR_STATE;
    try { e->e->push(static_cast<const uint8_t*>(data), n); return AMDT_OK; }
    catch (const std::bad_alloc&) { e->failed = true; return AMDT_ERR_INTERNAL; }
    catch (...) { e->failed = true; return AMDT_ERR_INTERNAL; }
}
int amdt_encoder_finish(amdt_encoder* e) {
    if (!e) return AMDT_ERR_ARG;
    if (e->done || e->failed) return AMDT_ERR_STATE;
    try { e->e->finish(); e->done = true; return AMDT_OK; } catch (...) { e->failed = true; return AMDT_ERR_INTERNAL; }
}
size_t amdt_encoder_read(amdt_encoder* e, void* buf, size_t cap) { return (e && (buf || !cap)) ? e->out.take(buf, cap) : 0; }
size_t amdt_encoder_pending(const amdt_encoder* e) { return e ? e->out.pending() : 0; }
uint64_t amdt_encoder_bytes_in(const amdt_encoder* e) { return e ? e->e->bytes_in() : 0; }
void amdt_encoder_free(amdt_encoder* e) { delete e; }

amdt_decoder* amdt_decoder_new(uint64_t max_output) {
    try {
        DecoderLimits l;
        if (max_output) l.max_total = max_output;
        return new amdt_decoder(l);
    } catch (...) { return nullptr; }
}
int amdt_decoder_feed(amdt_decoder* d, const void* data, size_t n) {
    if (!d || (!data && n)) return AMDT_ERR_ARG;
    if (d->failed) return AMDT_ERR_STATE;
    try {
        amdt_decoder* h = d;
        d->d.feed(static_cast<const uint8_t*>(data), n, [h](const uint8_t* p, size_t k) { h->out.put(p, k); });
        return AMDT_OK;
    } catch (const StreamError& ex) {
        d->failed = true; d->err = ex.what();
        return std::strstr(ex.what(), "limit") ? AMDT_ERR_SMALL : AMDT_ERR_CORRUPT;
    } catch (const std::exception& ex) { d->failed = true; d->err = ex.what(); return AMDT_ERR_INTERNAL;
    } catch (...) { d->failed = true; d->err = "unknown error"; return AMDT_ERR_INTERNAL; }
}
size_t amdt_decoder_read(amdt_decoder* d, void* buf, size_t cap) { return (d && (buf || !cap)) ? d->out.take(buf, cap) : 0; }
size_t amdt_decoder_pending(const amdt_decoder* d) { return d ? d->out.pending() : 0; }
int amdt_decoder_finished(const amdt_decoder* d) { return d && d->d.finished() ? 1 : 0; }
const char* amdt_decoder_error(const amdt_decoder* d) { return d ? d->err.c_str() : "null decoder"; }
uint32_t amdt_decoder_next_seq(const amdt_decoder* d) { return d ? d->d.next_seq() : 0; }
uint64_t amdt_decoder_bytes_out(const amdt_decoder* d) { return d ? d->d.bytes_out() : 0; }
void amdt_decoder_free(amdt_decoder* d) { delete d; }

size_t amdt_compress_bound(size_t n) {
    const size_t blocks = (n >> 18) + 1;
    return n + blocks * 64 + 256;   /* RAW fallback: payload + 22 B/frame framing, header, end frame */
}
int amdt_compress(const void* src, size_t n, void* dst, size_t cap, size_t* out_n, int zstd_level) {
    if ((!src && n) || (!dst && cap) || !out_n) return AMDT_ERR_ARG;
    amdt_encoder* e = amdt_encoder_new(zstd_level, 18, 1, 0, 1);
    if (!e) return AMDT_ERR_ARG;
    int rc = amdt_encoder_push(e, src, n);
    if (rc == AMDT_OK) rc = amdt_encoder_finish(e);
    if (rc == AMDT_OK) {
        if (amdt_encoder_pending(e) > cap) rc = AMDT_ERR_SMALL;
        else *out_n = amdt_encoder_read(e, dst, cap);
    }
    amdt_encoder_free(e);
    return rc;
}
int amdt_decompress(const void* src, size_t n, void* dst, size_t cap, size_t* out_n) {
    if ((!src && n) || (!dst && cap) || !out_n) return AMDT_ERR_ARG;
    amdt_decoder* d = amdt_decoder_new(cap ? cap : 1);   /* refuse to decode more than the caller can hold */
    if (!d) return AMDT_ERR_INTERNAL;
    int rc = amdt_decoder_feed(d, src, n);
    if (rc == AMDT_OK && !amdt_decoder_finished(d)) rc = AMDT_ERR_CORRUPT;   /* truncated */
    if (rc == AMDT_OK) *out_n = amdt_decoder_read(d, dst, cap);
    amdt_decoder_free(d);
    return rc;
}

}  // extern "C"
