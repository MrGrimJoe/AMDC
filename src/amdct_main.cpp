// amdct: reference tool for the AMDT streaming transfer format.
//   amdct enc  [-l 1|2] [-b LOG2] [-j N] [-z LEVEL] [--no-xf] [--link MBPS] IN OUT   file -> AMDT stream (IN/OUT may be '-')
//        -z selects the optional zstd backend (codec 16, level -5..22) with per-block transforms; --link makes it
//        link-adaptive (RAW or a zstd level per block, so encoding keeps up with a link of MBPS MB/s)
//   amdct dec  IN OUT                               AMDT stream -> file, verified block by block
//   amdct blocks [-l 1|2] [-b LOG2] IN              per-block TSV: raw_len frame_len encode_ns decode_ns (for modelling)
//   amdct serve PORT OUT [--no-amdt]                receive one transfer over TCP (POSIX only)
//   amdct send HOST PORT IN [--plain] [-l 1|2] [-j N]   send over TCP; negotiates, falls back to plain bytes
// TCP protocol (reference only, not a standard): server sends a 12-byte Hello; client answers with one mode byte
// 'T' (AMDT stream follows) or 'P' (plain bytes follow) and then the data. Real deployments should carry the Hello in
// their own protocol (HTTP header, TLS ALPN/extension, ...) and run it over TLS.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "fast.hpp"
#include "stream.hpp"
#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace amdc1::stream;
using Clock = std::chrono::steady_clock;
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

static int usage() {
    std::fputs("amdct enc|dec|blocks|serve|send ... (see source header for options)\n", stderr);
    return 64;
}

static FILE* open_in(const std::string& p) { return p == "-" ? stdin : std::fopen(p.c_str(), "rb"); }
static FILE* open_out(const std::string& p) { return p == "-" ? stdout : std::fopen(p.c_str(), "wb"); }

struct Opts {
    int level = 1; int log2 = 18; unsigned threads = 1; bool plain = false, no_amdt = false;
    bool zstd = false, no_zstd = false, no_xf = false; int zlevel = 3; double link = 0;
    std::vector<std::string> pos;
};
static Opts parse(int argc, char** argv, int from) {
    Opts o;
    for (int i = from; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-l" && i + 1 < argc) o.level = std::atoi(argv[++i]);
        else if (a == "-b" && i + 1 < argc) o.log2 = std::atoi(argv[++i]);
        else if (a == "-j" && i + 1 < argc) o.threads = unsigned(std::atoi(argv[++i]));
        else if (a == "-z" && i + 1 < argc) { o.zstd = true; o.zlevel = std::atoi(argv[++i]); }
        else if (a == "--zstd") o.zstd = true;
        else if (a == "--no-zstd") o.no_zstd = true;
        else if (a == "--no-xf") o.no_xf = true;
        else if (a == "--link" && i + 1 < argc) { o.link = std::atof(argv[++i]); o.zstd = true; }
        else if (a == "--plain") o.plain = true;
        else if (a == "--no-amdt") o.no_amdt = true;
        else o.pos.push_back(a);
    }
    return o;
}

// Apply the zstd options to encoder parameters (file mode: explicit opt-in; network mode: negotiated set is passed in).
static void apply_zstd(EncoderParams& p, const Opts& o) {
    p.zstd_level = o.zlevel; p.transforms = !o.no_xf; p.link_mbps = o.link;
}

static int cmd_enc(const Opts& o) {
    if (o.pos.size() != 2) return usage();
    FILE* in = open_in(o.pos[0]); FILE* out = open_out(o.pos[1]);
    if (!in || !out) { std::fputs("cannot open files\n", stderr); return 1; }
    EncoderParams p; p.level = o.level; p.block_log2 = uint8_t(o.log2); p.threads = o.threads;
    if (o.zstd) {
        if (!zstd_backend_available()) { std::fputs("this build has no zstd backend\n", stderr); return 1; }
        p.codecs |= kCapZstd; apply_zstd(p, o);
    }
    Encoder e(p, [&](const uint8_t* d, size_t n) { if (std::fwrite(d, 1, n, out) != n) throw std::runtime_error("write failed"); });
    std::vector<uint8_t> buf(1 << 20);
    for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), in)) > 0;) e.push(buf.data(), n);
    e.finish();
    std::fprintf(stderr, "%llu -> %llu bytes (%.2f%%)\n", (unsigned long long)e.bytes_in(), (unsigned long long)e.bytes_out(),
                 e.bytes_in() ? 100.0 * double(e.bytes_out()) / double(e.bytes_in()) : 0.0);
    if (out != stdout) std::fclose(out);
    return 0;
}

static int cmd_dec(const Opts& o) {
    if (o.pos.size() != 2) return usage();
    FILE* in = open_in(o.pos[0]); FILE* out = open_out(o.pos[1]);
    if (!in || !out) { std::fputs("cannot open files\n", stderr); return 1; }
    Decoder d;
    std::vector<uint8_t> buf(1 << 20);
    try {
        for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), in)) > 0;)
            d.feed(buf.data(), n, [&](const uint8_t* p, size_t k) { if (std::fwrite(p, 1, k, out) != k) throw std::runtime_error("write failed"); });
        if (!d.finished()) throw StreamError("stream truncated (no end frame)");
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "error: %s (delivered %llu verified bytes, resume at block %u)\n", ex.what(),
                     (unsigned long long)d.bytes_out(), d.next_seq());
        return 2;
    }
    if (out != stdout) std::fclose(out);
    return 0;
}

// Encodes the input block by block and times each encode and decode separately (single thread, in memory).
static int cmd_blocks(const Opts& o) {
    if (o.pos.size() != 1) return usage();
    FILE* in = open_in(o.pos[0]);
    if (!in) return 1;
    std::vector<uint8_t> data;
    std::vector<uint8_t> buf(1 << 20);
    for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), in)) > 0;) data.insert(data.end(), buf.begin(), buf.begin() + long(n));
    const size_t bs = size_t(1) << o.log2;
    EncoderParams p; p.level = o.level; p.block_log2 = uint8_t(o.log2); p.stream_id = 1;
    if (o.zstd) {
        if (!zstd_backend_available()) { std::fputs("this build has no zstd backend\n", stderr); return 1; }
        p.codecs |= kCapZstd; apply_zstd(p, o); p.link_mbps = 0;   // per-block modelling uses a fixed level
    }
    std::printf("raw_len\tframe_len\tenc_ns\tdec_ns\n");
    for (size_t off = 0; off < data.size(); off += bs) {
        size_t len = std::min(bs, data.size() - off);
        p.start_seq = uint32_t(off / bs);
        std::vector<uint8_t> s;
        auto t = Clock::now();
        Encoder e(p, [&](const uint8_t* d, size_t k) { s.insert(s.end(), d, d + k); });
        e.push(data.data() + off, len);
        e.finish();
        double et = since(t);
        // s = header(24) + data frame + END frame(30): isolate the data frame
        size_t frame_len = s.size() - 24 - 30;
        Decoder d;
        d.resume(p.stream_id, p.start_seq, uint64_t(off));
        t = Clock::now();
        d.feed(s.data(), s.size(), [](const uint8_t*, size_t) {});
        double dt = since(t);
        std::printf("%zu\t%zu\t%.0f\t%.0f\n", len, frame_len, et * 1e9, dt * 1e9);
    }
    return 0;
}

#ifndef _WIN32
static bool read_exact(int fd, void* b, size_t n, int timeout_ms) {
    uint8_t* p = static_cast<uint8_t*>(b);
    while (n) {
        if (timeout_ms >= 0) { pollfd pf{fd, POLLIN, 0}; if (poll(&pf, 1, timeout_ms) <= 0) return false; }
        ssize_t k = ::read(fd, p, n);
        if (k <= 0) return false;
        p += k; n -= size_t(k);
    }
    return true;
}
static bool write_all(int fd, const uint8_t* p, size_t n) {
    while (n) { ssize_t k = ::write(fd, p, n); if (k <= 0) return false; p += k; n -= size_t(k); }
    return true;
}

static int cmd_serve(const Opts& o) {
    if (o.pos.size() != 2) return usage();
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(uint16_t(std::atoi(o.pos[0].c_str())));
    if (bind(ls, (sockaddr*)&a, sizeof a) || listen(ls, 1)) { std::perror("bind/listen"); return 1; }
    std::fprintf(stderr, "listening on 127.0.0.1:%s\n", o.pos[0].c_str());
    int c = accept(ls, nullptr, nullptr);
    Hello h;
    if (zstd_backend_available() && !o.no_zstd) h.codecs |= kCapZstd;   // a receiver advertises everything it can decode
    if (o.no_amdt) { h.min_version = h.max_version = 9; }   // simulate a peer with no usable AMDT version
    uint8_t hb[kHelloSize]; hello_encode(h, hb);
    write_all(c, hb, sizeof hb);
    uint8_t mode;
    if (!read_exact(c, &mode, 1, 10000)) { std::fputs("no mode byte\n", stderr); return 1; }
    FILE* out = std::fopen(o.pos[1].c_str(), "wb");
    if (!out) return 1;
    uint64_t total = 0;
    std::vector<uint8_t> buf(1 << 18);
    auto t0 = Clock::now();
    if (mode == 'P') {
        for (ssize_t k; (k = ::read(c, buf.data(), buf.size())) > 0;) { std::fwrite(buf.data(), 1, size_t(k), out); total += size_t(k); }
        std::fprintf(stderr, "mode=plain bytes=%llu\n", (unsigned long long)total);
    } else if (mode == 'T') {
        Decoder d;
        try {
            for (ssize_t k; (k = ::read(c, buf.data(), buf.size())) > 0;)
                d.feed(buf.data(), size_t(k), [&](const uint8_t* p, size_t n) { std::fwrite(p, 1, n, out); });
            if (!d.finished()) throw StreamError("connection closed before the end frame");
        } catch (const std::exception& ex) {
            std::fprintf(stderr, "error: %s (verified %llu bytes, resume at block %u)\n", ex.what(), (unsigned long long)d.bytes_out(), d.next_seq());
            return 2;
        }
        std::fprintf(stderr, "mode=amdt bytes=%llu verified\n", (unsigned long long)d.bytes_out());
    } else { std::fputs("bad mode byte\n", stderr); return 1; }
    std::fprintf(stderr, "receive wall time %.3f s\n", since(t0));
    std::fclose(out);
    return 0;
}

static int cmd_send(const Opts& o) {
    if (o.pos.size() != 3) return usage();
    int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(uint16_t(std::atoi(o.pos[1].c_str())));
    if (inet_pton(AF_INET, o.pos[0].c_str(), &a.sin_addr) != 1 || connect(s, (sockaddr*)&a, sizeof a)) { std::perror("connect"); return 1; }
    FILE* in = open_in(o.pos[2]);
    if (!in) return 1;
    Hello peer;
    uint8_t hb[kHelloSize];
    Agreed ag;
    if (!o.plain && read_exact(s, hb, sizeof hb, 3000) && hello_decode(hb, sizeof hb, peer)) { Hello mine; if (zstd_backend_available() && !o.no_zstd) mine.codecs |= kCapZstd; ag = negotiate(mine, peer, uint8_t(o.log2)); }
    std::vector<uint8_t> buf(1 << 20);
    auto t0 = Clock::now();
    uint64_t sent = 0, raw = 0;
    if (ag.ok) {
        uint8_t m = 'T'; write_all(s, &m, 1);
        EncoderParams p; p.level = o.level; p.block_log2 = ag.block_log2; p.threads = o.threads; p.codecs = ag.codecs;
        if (ag.codecs & kCapZstd) apply_zstd(p, o);
        Encoder e(p, [&](const uint8_t* d, size_t n) { if (!write_all(s, d, n)) throw std::runtime_error("send failed"); });
        for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), in)) > 0;) e.push(buf.data(), n);
        e.finish();
        sent = e.bytes_out(); raw = e.bytes_in();
        std::fprintf(stderr, "mode=amdt codecs=0x%x %llu -> %llu bytes on the wire, %.3f s\n", ag.codecs, (unsigned long long)raw, (unsigned long long)sent, since(t0));
    } else {
        uint8_t m = 'P'; write_all(s, &m, 1);
        for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), in)) > 0;) { write_all(s, buf.data(), n); raw += n; }
        std::fprintf(stderr, "mode=plain (%s) %llu bytes, %.3f s\n", o.plain ? "forced" : "peer offers no compatible AMDT", (unsigned long long)raw, since(t0));
    }
    // Graceful close. A forced-plain sender never reads the receiver's Hello; closing a socket that still has unread data makes
    // Linux send an RST, which can discard bytes still in flight (a silently truncated transfer on a slow link). So: stop sending,
    // drain whatever the peer says until it closes, then close.
    shutdown(s, SHUT_WR);
    { uint8_t tmp[256]; pollfd pf{s, POLLIN, 0}; while (poll(&pf, 1, 15000) > 0 && ::read(s, tmp, sizeof tmp) > 0) {} }
    close(s);
    return 0;
}
#endif

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    std::string c = argv[1];
    Opts o = parse(argc, argv, 2);
    try {
        if (c == "enc") return cmd_enc(o);
        if (c == "dec") return cmd_dec(o);
        if (c == "blocks") return cmd_blocks(o);
#ifndef _WIN32
        if (c == "serve") return cmd_serve(o);
        if (c == "send") return cmd_send(o);
#endif
    } catch (const std::exception& ex) { std::fprintf(stderr, "error: %s\n", ex.what()); return 1; }
    return usage();
}
