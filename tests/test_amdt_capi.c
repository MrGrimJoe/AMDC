/* Pure-C11 test of the AMDT C API (also proves the header is valid C). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/amdt_c.h"

static int checks = 0, failed = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++failed; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint8_t* make_records(size_t n) {   /* 16-byte records with slowly changing fields */
    uint8_t* p = (uint8_t*)malloc(n);
    uint32_t id = 0, v = 1000, x = 12345;
    for (size_t i = 0; i + 16 <= n; i += 16) {
        x = x * 1103515245u + 12345u; v += (x >> 16) % 7; v -= 3; id += 1;
        memcpy(p + i, &id, 4); memcpy(p + i + 4, &v, 4); memset(p + i + 8, 0, 8);
        p[i + 8] = (uint8_t)(i / 16);
    }
    return p;
}

static void roundtrip(int level, size_t n, int chunk) {
    uint8_t* in = make_records(n);
    amdt_encoder* e = amdt_encoder_new(level, 16, 1, 0, 1);
    CHECK(e != NULL);
    uint8_t* z = (uint8_t*)malloc(amdt_compress_bound(n)); size_t zn = 0;
    for (size_t off = 0; off < n; off += (size_t)chunk) {
        size_t k = n - off < (size_t)chunk ? n - off : (size_t)chunk;
        CHECK(amdt_encoder_push(e, in + off, k) == AMDT_OK);
        zn += amdt_encoder_read(e, z + zn, amdt_compress_bound(n) - zn);
    }
    CHECK(amdt_encoder_finish(e) == AMDT_OK);
    zn += amdt_encoder_read(e, z + zn, amdt_compress_bound(n) - zn);
    CHECK(amdt_encoder_pending(e) == 0 && amdt_encoder_bytes_in(e) == n);
    CHECK(amdt_encoder_push(e, in, 1) == AMDT_ERR_STATE);   /* use after finish */
    amdt_encoder_free(e);
    if (n >= 100000) CHECK(zn < n / 2);

    amdt_decoder* d = amdt_decoder_new(0);
    uint8_t* out = (uint8_t*)malloc(n + 1); size_t on = 0;
    for (size_t off = 0; off < zn; off += 777) {      /* awkward chunking on purpose */
        size_t k = zn - off < 777 ? zn - off : 777;
        CHECK(amdt_decoder_feed(d, z + off, k) == AMDT_OK);
        on += amdt_decoder_read(d, out + on, n + 1 - on);
    }
    CHECK(amdt_decoder_finished(d) && on == n && memcmp(out, in, n) == 0);
    CHECK(amdt_decoder_bytes_out(d) == n);
    amdt_decoder_free(d);
    free(in); free(z); free(out);
}

int main(void) {
    size_t sizes[] = {0, 1, 15, 16, 4096, 70000, 400000};
    int levels[] = {AMDT_NO_ZSTD, 3, -5};
    printf("%s (zstd: %d)\n", amdt_version(), amdt_has_zstd());
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i)
        for (size_t j = 0; j < sizeof levels / sizeof levels[0]; ++j) {
            roundtrip(levels[j], sizes[i], 1000);
            roundtrip(levels[j], sizes[i], 1 << 20);
        }
    /* one-shot helpers, destination too small, damaged and truncated input */
    size_t n = 300000; uint8_t* in = make_records(n);
    uint8_t* z = (uint8_t*)malloc(amdt_compress_bound(n)); uint8_t* out = (uint8_t*)malloc(n); size_t zn = 0, on = 0;
    CHECK(amdt_compress(in, n, z, amdt_compress_bound(n), &zn, 3) == AMDT_OK && zn < n / 2);
    CHECK(amdt_decompress(z, zn, out, n, &on) == AMDT_OK && on == n && memcmp(in, out, n) == 0);
    CHECK(amdt_decompress(z, zn, out, 1000, &on) == AMDT_ERR_SMALL);
    CHECK(amdt_compress(in, n, z, 100, &zn, 3) == AMDT_ERR_SMALL);
    CHECK(amdt_decompress(z, 5, out, n, &on) != AMDT_OK);                  /* truncated */
    size_t zlen = 0; amdt_compress(in, n, z, amdt_compress_bound(n), &zlen, 3);
    int rejected = 0, wrong = 0;
    for (size_t pos = 24; pos < zlen; pos += 997) {                          /* damage the stream in many places */
        z[pos] ^= 0x20;
        int rc = amdt_decompress(z, zlen, out, n, &on);
        if (rc != AMDT_OK) ++rejected; else if (on != n || memcmp(in, out, n) != 0) ++wrong;
        z[pos] ^= 0x20;
    }
    CHECK(wrong == 0 && rejected > 0);
    amdt_decoder* d = amdt_decoder_new(0);
    z[zlen / 2] ^= 0x01;
    CHECK(amdt_decoder_feed(d, z, zlen) == AMDT_ERR_CORRUPT && strlen(amdt_decoder_error(d)) > 0);
    CHECK(amdt_decoder_feed(d, z, 1) == AMDT_ERR_STATE);
    amdt_decoder_free(d);
    CHECK(amdt_encoder_new(3, 5, 1, 0, 1) == NULL && amdt_encoder_new(999, 18, 1, 0, 1) == NULL);   /* bad arguments */
    CHECK(amdt_encoder_push(NULL, in, 1) == AMDT_ERR_ARG && amdt_decoder_feed(NULL, in, 1) == AMDT_ERR_ARG);
    free(in); free(z); free(out);
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
