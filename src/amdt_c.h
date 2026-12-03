/* AMDT C API: streaming encoder/decoder handles for JNI (Android), P/Invoke (.NET), ctypes, Rust, Go, Swift, ...
 * Pull model, no callbacks: push input, then read whatever output is ready. Handles are NOT thread-safe (use one per
 * thread/stream). The output queue grows until you read it, so call *_read after every *_push / *_feed.
 * Pure C11 header. */
#ifndef AMDT_C_H
#define AMDT_C_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define AMDT_OK 0
#define AMDT_ERR_ARG 1       /* bad argument */
#define AMDT_ERR_SMALL 2     /* destination too small / output limit exceeded */
#define AMDT_ERR_CORRUPT 3   /* damaged, truncated, reordered or otherwise invalid stream (decoder is unusable afterwards) */
#define AMDT_ERR_INTERNAL 4
#define AMDT_ERR_STATE 5     /* handle used after finish() or after an error */

#define AMDT_NO_ZSTD (-1000) /* zstd_level value: restrict to the built-in codecs (raw / LZ4-format / fill) */

const char* amdt_version(void);
int amdt_has_zstd(void);     /* 1 if this build includes the zstd backend (codec 16) */

typedef struct amdt_encoder amdt_encoder;
typedef struct amdt_decoder amdt_decoder;

/* zstd_level: -5..22 (3 is a good default) or AMDT_NO_ZSTD. If the build has no zstd backend, zstd_level is ignored.
 * block_log2: 12..24 (18 = 256 KiB). threads: <= 1 encodes on the calling thread. link_mbps > 0 enables link-adaptive
 * encoding for a link of that speed in MB/s (output then depends on timing). transforms: per-block transform search.
 * Returns NULL on bad arguments or out of memory. */
amdt_encoder* amdt_encoder_new(int zstd_level, int block_log2, int threads, double link_mbps, int transforms);
int amdt_encoder_push(amdt_encoder* e, const void* data, size_t n);
int amdt_encoder_finish(amdt_encoder* e);                         /* flush the last block and write the end frame */
size_t amdt_encoder_read(amdt_encoder* e, void* buf, size_t cap); /* copies up to cap ready bytes; returns how many */
size_t amdt_encoder_pending(const amdt_encoder* e);
uint64_t amdt_encoder_bytes_in(const amdt_encoder* e);
void amdt_encoder_free(amdt_encoder* e);

/* max_output: refuse streams that would decode to more than this many bytes (0 = 1 TiB default limit). */
amdt_decoder* amdt_decoder_new(uint64_t max_output);
int amdt_decoder_feed(amdt_decoder* d, const void* data, size_t n);   /* any chunking; AMDT_ERR_CORRUPT on bad input */
size_t amdt_decoder_read(amdt_decoder* d, void* buf, size_t cap);
size_t amdt_decoder_pending(const amdt_decoder* d);
int amdt_decoder_finished(const amdt_decoder* d);                  /* end frame seen and verified */
const char* amdt_decoder_error(const amdt_decoder* d);             /* "" if none */
uint32_t amdt_decoder_next_seq(const amdt_decoder* d);             /* first block not yet delivered (resume point) */
uint64_t amdt_decoder_bytes_out(const amdt_decoder* d);
void amdt_decoder_free(amdt_decoder* d);

/* One-shot helpers (single thread, 256 KiB blocks). */
size_t amdt_compress_bound(size_t n);
int amdt_compress(const void* src, size_t n, void* dst, size_t cap, size_t* out_n, int zstd_level);
int amdt_decompress(const void* src, size_t n, void* dst, size_t cap, size_t* out_n);

#ifdef __cplusplus
}
#endif
#endif
