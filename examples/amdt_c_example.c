/* Minimal use of the AMDT C API (src/amdt_c.h): compress and decompress a file as streams.
 * Build: make examples        Run: ./build/amdt_c_example [FILE]   (defaults to its own source) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "amdt_c.h"

static int compress_file(const char* in_path, const char* out_path) {
    FILE* in = fopen(in_path, "rb"); FILE* out = fopen(out_path, "wb");
    if (!in || !out) return 1;
    amdt_encoder* e = amdt_encoder_new(3 /* zstd level; AMDT_NO_ZSTD for built-in codecs only */, 18, 1, 0.0, 1);
    if (!e) return 1;
    unsigned char buf[1 << 16], obuf[1 << 16]; size_t n; int rc = AMDT_OK;
    while (rc == AMDT_OK && (n = fread(buf, 1, sizeof buf, in)) > 0) {
        rc = amdt_encoder_push(e, buf, n);
        size_t k; while ((k = amdt_encoder_read(e, obuf, sizeof obuf)) > 0) fwrite(obuf, 1, k, out);   /* drain after every push */
    }
    if (rc == AMDT_OK) rc = amdt_encoder_finish(e);
    { size_t k; while ((k = amdt_encoder_read(e, obuf, sizeof obuf)) > 0) fwrite(obuf, 1, k, out); }
    amdt_encoder_free(e); fclose(in);
    if (fclose(out) != 0) rc = AMDT_ERR_INTERNAL;
    return rc;
}

static int decompress_file(const char* in_path, const char* out_path, unsigned long long max_output) {
    FILE* in = fopen(in_path, "rb"); FILE* out = fopen(out_path, "wb");
    if (!in || !out) return 1;
    amdt_decoder* d = amdt_decoder_new(max_output);   /* ALWAYS bound the output for untrusted input */
    unsigned char buf[1 << 16], obuf[1 << 16]; size_t n; int rc = AMDT_OK;
    while (rc == AMDT_OK && (n = fread(buf, 1, sizeof buf, in)) > 0) {
        rc = amdt_decoder_feed(d, buf, n);              /* AMDT_ERR_CORRUPT on damage; bytes read so far are verified */
        size_t k; while ((k = amdt_decoder_read(d, obuf, sizeof obuf)) > 0) fwrite(obuf, 1, k, out);
    }
    if (rc == AMDT_OK && !amdt_decoder_finished(d)) { rc = AMDT_ERR_CORRUPT; fprintf(stderr, "truncated stream\n"); }   /* no end frame */
    if (rc != AMDT_OK && *amdt_decoder_error(d)) fprintf(stderr, "decode error: %s (verified %llu bytes, resume block %u)\n", amdt_decoder_error(d),
            (unsigned long long)amdt_decoder_bytes_out(d), (unsigned)amdt_decoder_next_seq(d));
    amdt_decoder_free(d); fclose(in);
    if (fclose(out) != 0) rc = AMDT_ERR_INTERNAL;
    return rc;
}

int main(int argc, char** argv) {
    const char* src = argc > 1 ? argv[1] : "examples/amdt_c_example.c";
    printf("%s\n", amdt_version());
    if (compress_file(src, "amdt_example.amdt") != AMDT_OK) { fprintf(stderr, "compress failed\n"); return 1; }
    if (decompress_file("amdt_example.amdt", "amdt_example.out", 1ull << 30) != AMDT_OK) { fprintf(stderr, "decompress failed\n"); return 1; }
    FILE* a = fopen(src, "rb"); FILE* b = fopen("amdt_example.out", "rb"); int same = 1, ca, cb;
    do { ca = fgetc(a); cb = fgetc(b); if (ca != cb) same = 0; } while (ca != EOF && cb != EOF);
    fclose(a); fclose(b); remove("amdt_example.amdt"); remove("amdt_example.out");
    printf(same ? "round trip identical\n" : "MISMATCH\n");
    return same ? 0 : 1;
}
