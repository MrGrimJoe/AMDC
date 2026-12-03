// AMDT streaming transfer format. Format description: docs/AMDC-T_Transfer_Format.md
#include "stream.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "fast.hpp"
#include "zbackend.hpp"
#include <memory>
#include <mutex>

namespace amdc1 {
namespace stream {
namespace {

constexpr uint8_t kMagic[4] = {'A', 'M', 'D', 'T'};
constexpr uint8_t kHelloMagic[4] = {'A', 'M', 'D', 'H'};
constexpr size_t kStreamHeader = 24;
constexpr size_t kFrameHeader = 14;
constexpr size_t kFrameCheck = 8;
constexpr uint8_t kFrameData = 0, kFrameEnd = 1;
constexpr uint8_t kMinLog2 = 12, kMaxLog2 = 24;
// Codec ids this build can decode: the built-in ids 0..15 plus zstd only when the backend is compiled in.
constexpr uint32_t kKnownCodecs = 0xFFFFu | (
#ifdef AMDT_HAVE_ZSTD
    kCapZstd
#else
    0u
#endif
);

void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i)); }
uint32_t get32(const uint8_t* p) { uint32_t v = 0; for (int i = 3; i >= 0; --i) v = (v << 8) | p[i]; return v; }
uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }

// Frame check: covers the 14 header bytes and the data the frame stands for (the raw block, or the END payload), so a
// flipped bit anywhere in a frame, a wrong sequence number or a swapped codec id is caught.
uint64_t frame_check(const uint8_t* hdr, const uint8_t* data, size_t n) {
    return fast::hash64(hdr, kFrameHeader) * 0x9E3779B97F4A7C15ull ^ fast::hash64(data, n);
}

bool all_same(const uint8_t* p, size_t n) {
    if (n < 16) { for (size_t i = 1; i < n; ++i) if (p[i] != p[0]) return false; return true; }
    uint64_t pat = 0x0101010101010101ull * p[0], w;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { std::memcpy(&w, p + i, 8); if (w != pat) return false; }
    for (; i < n; ++i) if (p[i] != p[0]) return false;
    return true;
}

using Bytes = std::vector<uint8_t>;

// Link-adaptive level control. A sender is a two-stage pipeline (encode, then drain onto the link), so the transfer takes
// max(encode time, wire time) and is best when the two are balanced. Rungs, cheapest first: RAW; fast zstd levels without the
// transform search; zstd 1 with the search; stronger levels with the search. After each block the measured encoder speed (x threads)
// is looked at in two ways:
//   * raw rate  < link        : encoding cannot even keep pace with the link in uncompressed terms, so compressing cannot help:
//                               step down (at the bottom of the ladder: send RAW);
//   * output rate > 1.25 link : the encoder produces compressed bytes faster than the link drains them (wire-bound), so spend
//                               more effort for a smaller stream: step up;
//   * output rate < 0.9 link  : encoder-bound, the link sits idle: step down.
// Rates are averaged over a few blocks and re-measured from scratch after every change (each rung has a different speed). While at
// RAW no encoding happens, so a 64 KiB sample is timed at the fastest level to decide when stepping up is worthwhile again.
class LinkPolicy {
public:
    struct Rung { int level; bool xf; };   // level INT32_MIN = send RAW
    LinkPolicy(double link_mbps, unsigned threads, int start_level, int max_level, bool allow_xf) : link_(link_mbps * 1e6), threads_(std::max(1u, threads)) {
        static const int ladder[] = {-5, -3, -1, 1, 3, 5, 7, 9, 12, 15, 19};
        lad_.push_back({INT32_MIN, false});
        for (int l : ladder) {
            if (l > max_level) continue;
            if (l <= 1 || !allow_xf) lad_.push_back({l, false});
            if (l == 1 && allow_xf) lad_.push_back({1, true});
            if (l > 1 && allow_xf) lad_.push_back({l, true});
        }
        idx_ = 1;
        for (size_t i = 1; i < lad_.size(); ++i)
            if (lad_[i].level <= start_level && (lad_[i].xf || !allow_xf || start_level < 1)) idx_ = int(i);
    }
    Rung pick() { std::lock_guard<std::mutex> lk(m_); return lad_[size_t(idx_)]; }
    // raw_len bytes were turned into out_len bytes on the wire in `secs` seconds of encoder time.
    void observe(size_t raw_len, size_t out_len, double secs) {
        if (secs <= 0) return;
        const double raw_rate = double(raw_len) / secs * threads_, out_rate = double(out_len) / secs * threads_;
        std::lock_guard<std::mutex> lk(m_);
        raw_ema_ = n_ == 0 ? raw_rate : 0.7 * raw_ema_ + 0.3 * raw_rate;
        out_ema_ = n_ == 0 ? out_rate : 0.7 * out_ema_ + 0.3 * out_rate;
        if (++n_ < 3) return;   // need a few blocks at this rung before acting
        if (raw_ema_ < link_) {
            // Even the fastest rung is at most ~6x quicker than any other, so if we are further off than that, go straight to RAW.
            if (raw_ema_ * 6 < link_) { if (idx_ > 0) move(-idx_); }
            else if (idx_ > 0) move(-1);
        }
        else if (out_ema_ > 1.25 * link_ && idx_ + 1 < int(lad_.size())) move(+1);
        else if (out_ema_ < 0.9 * link_ && idx_ > 1) move(-1);
    }
    void probe(const uint8_t* raw, size_t len) {
        const double sp = zb::probe_speed(raw, std::min<size_t>(len, 65536), -5) * threads_;
        if (sp <= 0) return;
        std::lock_guard<std::mutex> lk(m_);
        if (idx_ == 0 && sp > 1.25 * link_ && lad_.size() > 1) move(+1);
    }
private:
    void move(int d) { idx_ += d; n_ = 0; raw_ema_ = out_ema_ = 0; }
    std::mutex m_;
    std::vector<Rung> lad_;
    int idx_ = 1, n_ = 0;
    double raw_ema_ = 0, out_ema_ = 0, link_;
    unsigned threads_;
};

void write_frame(Bytes& f, uint8_t type, uint8_t codec, uint32_t seq, uint32_t raw_len, const uint8_t* payload,
                 uint32_t plen, const uint8_t* check_data, size_t check_len) {
    const size_t base = f.size();
    f.resize(base + kFrameHeader + plen + kFrameCheck);
    uint8_t* h = f.data() + base;
    h[0] = type; h[1] = codec;
    put32(h + 2, seq); put32(h + 6, raw_len); put32(h + 10, plen);
    if (plen) std::memcpy(h + kFrameHeader, payload, plen);
    put64(h + kFrameHeader + plen, frame_check(h, check_data, check_len));
}

// Pure function of its arguments (thread-safe): turns one raw block into one complete DATA frame.
Bytes make_data_frame(const uint8_t* raw, size_t len, uint32_t seq, const EncoderParams& p, LinkPolicy* link = nullptr) {
    Bytes f;
    if ((p.codecs & kCapFill) && all_same(raw, len)) {
        write_frame(f, kFrameData, CODEC_FILL, seq, uint32_t(len), raw, 1, raw, len);
        return f;
    }
    if ((p.codecs & kCapZstd) && zb::available()) {
        int level = p.zstd_level;
        bool send_raw = false, xf = p.transforms;
        if (link) {
            const LinkPolicy::Rung r = link->pick();
            level = r.level; xf = xf && r.xf;
            if (level == INT32_MIN) { send_raw = true; link->probe(raw, len); }
        }
        if (!send_raw) {
            Bytes payload;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = zb::encode_block(raw, len, level, xf, payload);
            const bool smaller = ok && payload.size() * 100 < len * 97;   // same 3% rule as the LZ path
            if (link) link->observe(len, smaller ? payload.size() : len, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            if (smaller) {
                write_frame(f, kFrameData, CODEC_ZSTD, seq, uint32_t(len), payload.data(), uint32_t(payload.size()), raw, len);
                return f;
            }
        }
        write_frame(f, kFrameData, CODEC_RAW, seq, uint32_t(len), raw, uint32_t(len), raw, len);
        return f;
    }
    bool try_lz = (p.codecs & kCapLZ4) != 0;
    if (try_lz && p.probe_incompressible && len >= 32768) {
        // Cheap screen for already-compressed / random data: LZ-compress three 2 KiB windows (start, middle, end).
        // If none of them shrinks by more than 5% the block is stored, which skips the full compression pass.
        constexpr size_t W = 2048;
        uint8_t tmp[W + W / 255 + 32];
        const size_t offs[3] = {0, len / 2 - W / 2, len - W};
        bool any = false;
        for (size_t o : offs)
            if (fast::block_compress(raw + o, W, tmp, 1) * 100 < W * 95) { any = true; break; }
        try_lz = any;
    }
    if (try_lz) {
        Bytes tmp(fast::block_bound(len));
        size_t c = fast::block_compress(raw, len, tmp.data(), p.level);
        if (c * 100 < len * 97) {   // keep LZ only if it saves at least 3%: below that decode time is not worth it
            write_frame(f, kFrameData, CODEC_LZ4, seq, uint32_t(len), tmp.data(), uint32_t(c), raw, len);
            return f;
        }
    }
    write_frame(f, kFrameData, CODEC_RAW, seq, uint32_t(len), raw, uint32_t(len), raw, len);
    return f;
}

}  // namespace

bool zstd_backend_available() { return zb::available(); }

// ---- negotiation ----------------------------------------------------------------------------------------------
void hello_encode(const Hello& h, uint8_t out[kHelloSize]) {
    std::memcpy(out, kHelloMagic, 4);
    out[4] = h.min_version; out[5] = h.max_version; out[6] = h.max_block_log2; out[7] = h.max_level;
    put32(out + 8, h.codecs);
}
bool hello_decode(const uint8_t* in, size_t n, Hello& h) {
    if (n < kHelloSize || std::memcmp(in, kHelloMagic, 4) != 0) return false;
    Hello t;
    t.min_version = in[4]; t.max_version = in[5]; t.max_block_log2 = in[6]; t.max_level = in[7];
    t.codecs = get32(in + 8);
    if (t.min_version > t.max_version || t.max_block_log2 < kMinLog2 || t.max_block_log2 > kMaxLog2) return false;
    h = t;
    return true;
}
Agreed negotiate(const Hello& s, const Hello& r, uint8_t wanted) {
    Agreed a;
    const uint8_t v = std::min(s.max_version, r.max_version);
    if (v < s.min_version || v < r.min_version || v < 1) return a;
    uint32_t codecs = s.codecs & r.codecs & kKnownCodecs;   // never agree to a codec this build cannot decode
    if (!(codecs & kCapRaw)) return a;
    uint8_t b = std::min<uint8_t>({wanted, s.max_block_log2, r.max_block_log2});
    if (b < kMinLog2) return a;
    a.ok = true; a.version = v; a.block_log2 = b; a.codecs = codecs;
    return a;
}

// ---- encoder --------------------------------------------------------------------------------------------------
struct Encoder::Impl {
    EncoderParams p;
    Sink sink;
    size_t bs;
    Bytes cur;                         // partially filled block
    std::vector<Bytes> pending;        // full blocks awaiting a batch compress
    uint32_t seq;                      // sequence number of the next block to be framed
    uint64_t in = 0, out = 0;
    bool header_done = false, finished = false;
    std::unique_ptr<LinkPolicy> link;   // only when p.link_mbps > 0 and zstd is in use

    void emit(const uint8_t* d, size_t n) { out += n; sink(d, n); }
    void header() {
        if (header_done) return;
        header_done = true;
        uint8_t h[kStreamHeader] = {};
        std::memcpy(h, kMagic, 4);
        h[4] = kFormatVersion; h[5] = 0; h[6] = p.block_log2; h[7] = uint8_t(p.level);
        put64(h + 8, p.stream_id);
        put64(h + 16, p.total_length);
        emit(h, sizeof h);
    }
    void run_batch() {
        if (pending.empty()) return;
        header();
        const size_t n = pending.size();
        std::vector<Bytes> frames(n);
        auto job = [&](size_t i) { frames[i] = make_data_frame(pending[i].data(), pending[i].size(), seq + uint32_t(i), p, link.get()); };
        if (n == 1 || p.threads <= 1) {
            for (size_t i = 0; i < n; ++i) job(i);
        } else {
            std::vector<std::thread> ts;
            for (size_t i = 1; i < n; ++i) ts.emplace_back(job, i);
            job(0);
            for (auto& t : ts) t.join();
        }
        for (auto& f : frames) emit(f.data(), f.size());
        seq += uint32_t(n);
        pending.clear();
    }
    void queue_block(Bytes&& b) {
        pending.push_back(std::move(b));
        if (pending.size() >= std::max(1u, p.threads)) run_batch();
    }
};

Encoder::Encoder(const EncoderParams& p, Sink sink) : impl_(new Impl) {
    if (p.block_log2 < kMinLog2 || p.block_log2 > kMaxLog2) { delete impl_; throw std::invalid_argument("block_log2 out of range"); }
    if (p.level < 1 || p.level > 2) { delete impl_; throw std::invalid_argument("level must be 1 or 2"); }
    if (!(p.codecs & kCapRaw)) { delete impl_; throw std::invalid_argument("raw codec is required"); }
    if ((p.codecs & kCapZstd) && !zb::available()) { delete impl_; throw std::invalid_argument("zstd codec requested but not compiled in"); }
    if ((p.codecs & kCapZstd) && (p.zstd_level < -5 || p.zstd_level > 22)) { delete impl_; throw std::invalid_argument("zstd_level must be -5..22"); }
    impl_->p = p;
    if ((p.codecs & kCapZstd) && p.link_mbps > 0)
        impl_->link.reset(new LinkPolicy(p.link_mbps, p.threads, p.zstd_level, p.zstd_max_level, p.transforms));
    impl_->sink = std::move(sink);
    impl_->bs = size_t(1) << p.block_log2;
    impl_->seq = p.start_seq;
    if (!impl_->p.stream_id)
        impl_->p.stream_id = uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()) * 0x9E3779B97F4A7C15ull | 1;
}
Encoder::~Encoder() { delete impl_; }

void Encoder::push(const uint8_t* data, size_t n) {
    Impl& s = *impl_;
    if (s.finished) throw StreamError("encoder already finished");
    if (s.p.total_length != kUnknownLength &&
        (uint64_t(s.p.start_seq) << s.p.block_log2) + s.in + n > s.p.total_length)
        throw StreamError("more input than the declared total length");
    s.in += n;
    if (!s.cur.empty()) {
        size_t take = std::min(n, s.bs - s.cur.size());
        s.cur.insert(s.cur.end(), data, data + take);
        data += take; n -= take;
        if (s.cur.size() == s.bs) { Bytes b; b.swap(s.cur); s.queue_block(std::move(b)); }
    }
    while (n >= s.bs) { s.queue_block(Bytes(data, data + s.bs)); data += s.bs; n -= s.bs; }
    if (n) { s.cur.reserve(s.bs); s.cur.insert(s.cur.end(), data, data + n); }
}

void Encoder::finish() {
    Impl& s = *impl_;
    if (s.finished) throw StreamError("encoder already finished");
    s.finished = true;
    if (!s.cur.empty()) { Bytes b; b.swap(s.cur); s.pending.push_back(std::move(b)); }
    s.run_batch();
    s.header();
    const uint64_t total = (uint64_t(s.p.start_seq) << s.p.block_log2) + s.in;
    if (s.p.total_length != kUnknownLength && total != s.p.total_length) throw StreamError("input shorter than the declared total length");
    uint8_t pl[8];
    put64(pl, total);
    Bytes f;
    write_frame(f, kFrameEnd, CODEC_RAW, s.seq, 0, pl, 8, pl, 8);
    s.emit(f.data(), f.size());
}
uint64_t Encoder::stream_id() const { return impl_->p.stream_id; }
uint64_t Encoder::bytes_in() const { return impl_->in; }
uint64_t Encoder::bytes_out() const { return impl_->out; }

// ---- decoder --------------------------------------------------------------------------------------------------
struct Decoder::Impl {
    DecoderLimits lim;
    Bytes buf;                         // partial unit carried between feed() calls
    Bytes scratch;                     // decoded block
    bool have_header = false, done = false, resumed = false, short_seen = false;
    bool failed = false;               // sticky: once feed() has thrown, the decoder refuses all further input
    std::string why;
    uint8_t block_log2 = 0;
    size_t bs = 0;
    uint64_t stream_id = 0, declared_total = kUnknownLength, bytes_out = 0, dups = 0;
    uint32_t next_seq = 0;
    uint64_t resume_id = 0;

    // Returns the full size of the unit that starts at p, or 0 when more bytes are needed to know it. Throws on a
    // header that can never become valid. The size is bounded before anything is allocated or waited for.
    size_t unit_size(const uint8_t* p, size_t avail) const {
        if (done) throw StreamError("data after the end frame");
        if (!have_header) return kStreamHeader;
        if (avail < kFrameHeader) return 0;
        const uint32_t plen = get32(p + 10);
        const size_t cap = fast::block_bound(bs) + 16;
        if (plen > cap) throw StreamError("frame payload larger than any valid block");
        return kFrameHeader + plen + kFrameCheck;
    }

    void process_header(const uint8_t* p) {
        if (std::memcmp(p, kMagic, 4) != 0) throw StreamError("not an AMDT stream");
        if (p[4] != kFormatVersion) throw StreamError("unsupported AMDT version");
        if (p[5] != 0) throw StreamError("unknown stream flags");
        block_log2 = p[6];
        if (block_log2 < kMinLog2 || block_log2 > kMaxLog2 || block_log2 > lim.max_block_log2) throw StreamError("block size not acceptable");
        bs = size_t(1) << block_log2;
        stream_id = get64(p + 8);
        declared_total = get64(p + 16);
        if (declared_total != kUnknownLength && declared_total > lim.max_total) throw StreamError("declared size exceeds limit");
        if (resumed) {
            if (stream_id != resume_id) throw StreamError("resumed stream has a different id");
            if (bytes_out != (uint64_t(next_seq) << block_log2)) throw StreamError("resume position does not match the block size");
        }
        have_header = true;
    }

    void process_frame(const uint8_t* p, size_t size, const Output& out) {
        const uint8_t type = p[0], codec = p[1];
        const uint32_t seq = get32(p + 2), raw_len = get32(p + 6), plen = get32(p + 10);
        const uint8_t* payload = p + kFrameHeader;
        const uint64_t want = get64(p + kFrameHeader + plen);
        (void)size;
        if (type == kFrameEnd) {
            if (codec != CODEC_RAW || raw_len != 0 || plen != 8) throw StreamError("malformed end frame");
            if (frame_check(p, payload, 8) != want) throw StreamError("end frame checksum mismatch");
            if (seq != next_seq) throw StreamError("blocks missing before the end frame");
            const uint64_t total = get64(payload);
            if (total != bytes_out) throw StreamError("stream length does not match delivered bytes");
            if (declared_total != kUnknownLength && declared_total != total) throw StreamError("stream length differs from the header");
            done = true;
            return;
        }
        if (type != kFrameData) throw StreamError("unknown frame type");
        if (raw_len == 0 || raw_len > bs) throw StreamError("bad block length");
        if (seq < next_seq) { ++dups; return; }            // already delivered: ignore (resume overlap, retransmission)
        if (seq > next_seq) throw StreamError("block missing (sequence gap)");
        if (short_seen) throw StreamError("block after a short block");
        if (next_seq == ~uint32_t(0)) throw StreamError("too many blocks");
        if (bytes_out + raw_len > lim.max_total) throw StreamError("stream exceeds size limit");
        if (declared_total != kUnknownLength && bytes_out + raw_len > declared_total) throw StreamError("stream exceeds declared size");
        if (scratch.size() < bs) scratch.resize(bs);
        switch (codec) {
            case CODEC_RAW:
                if (plen != raw_len) throw StreamError("bad raw block");
                std::memcpy(scratch.data(), payload, raw_len);
                break;
            case CODEC_FILL:
                if (plen != 1) throw StreamError("bad fill block");
                std::memset(scratch.data(), payload[0], raw_len);
                break;
            case CODEC_ZSTD:
                if (!zb::available()) throw StreamError("zstd blocks are not supported by this build");
                if (plen < 2) throw StreamError("bad zstd block");
                if (!zb::decode_block(payload, plen, scratch.data(), raw_len)) throw StreamError("corrupt block");
                break;
            case CODEC_LZ4:
                if (plen < 1 || uint64_t(raw_len) > (uint64_t(plen) + 16) * 255) throw StreamError("implausible expansion ratio");
                if (!fast::block_decompress(payload, plen, scratch.data(), raw_len)) throw StreamError("corrupt block");
                break;
            default: throw StreamError("unsupported codec");
        }
        if (frame_check(p, scratch.data(), raw_len) != want) throw StreamError("block checksum mismatch");
        if (raw_len < bs) short_seen = true;
        ++next_seq;
        bytes_out += raw_len;
        out(scratch.data(), raw_len);
    }

    void process(const uint8_t* p, size_t size, const Output& out) {
        if (!have_header) process_header(p); else process_frame(p, size, out);
    }
};

Decoder::Decoder(const DecoderLimits& lim) : impl_(new Impl) {
    impl_->lim = lim;
    if (impl_->lim.max_block_log2 > kMaxLog2) impl_->lim.max_block_log2 = kMaxLog2;
}
Decoder::~Decoder() { delete impl_; }

void Decoder::resume(uint64_t id, uint32_t next_seq, uint64_t bytes_out) {
    Impl& s = *impl_;
    if (s.have_header || !s.buf.empty()) throw StreamError("resume() must precede feed()");
    s.resumed = true; s.resume_id = id; s.next_seq = next_seq; s.bytes_out = bytes_out;
}

void Decoder::feed(const uint8_t* p, size_t n, const Output& out) {
    Impl& s = *impl_;
    // A decoder that has thrown is permanently failed. Without this, a caller that ignored the exception and kept feeding could
    // see the decoder deliver more blocks (still individually verified) and even report finished(), hiding the earlier failure.
    if (s.failed) throw StreamError(("decoder already failed (" + s.why + "); discard it").c_str());
    try {
    while (n) {
        if (!s.buf.empty()) {
            // Complete the carried unit byte by byte (header first, then the size the header promises).
            size_t need = s.unit_size(s.buf.data(), s.buf.size());
            if (need == 0) {
                size_t take = std::min(n, kFrameHeader - s.buf.size());
                s.buf.insert(s.buf.end(), p, p + take);
                p += take; n -= take;
                continue;
            }
            size_t take = std::min(n, need - s.buf.size());
            s.buf.insert(s.buf.end(), p, p + take);
            p += take; n -= take;
            if (s.buf.size() < need) continue;
            Bytes unit;
            unit.swap(s.buf);
            s.process(unit.data(), unit.size(), out);
            continue;
        }
        size_t need = s.unit_size(p, n);
        if (need == 0 || need > n) { s.buf.assign(p, p + n); return; }
        s.process(p, need, out);
        p += need; n -= need;
    }
    } catch (const StreamError& e) { s.failed = true; s.why = e.what(); throw;
    } catch (...) { s.failed = true; s.why = "exception from the output callback"; throw; }
}
bool Decoder::finished() const { return impl_->done; }
uint32_t Decoder::next_seq() const { return impl_->next_seq; }
uint64_t Decoder::bytes_out() const { return impl_->bytes_out; }
uint64_t Decoder::stream_id() const { return impl_->stream_id; }
uint64_t Decoder::duplicates_skipped() const { return impl_->dups; }

// ---- helpers --------------------------------------------------------------------------------------------------
std::vector<uint8_t> encode_all(const uint8_t* data, size_t n, const EncoderParams& p) {
    std::vector<uint8_t> o;
    Encoder e(p, [&](const uint8_t* d, size_t k) { o.insert(o.end(), d, d + k); });
    e.push(data, n);
    e.finish();
    return o;
}
std::vector<uint8_t> decode_all(const uint8_t* data, size_t n, const DecoderLimits& lim) {
    std::vector<uint8_t> o;
    Decoder d(lim);
    d.feed(data, n, [&](const uint8_t* b, size_t k) { o.insert(o.end(), b, b + k); });
    if (!d.finished()) throw StreamError("stream truncated (no end frame)");
    return o;
}

}  // namespace stream
}  // namespace amdc1
