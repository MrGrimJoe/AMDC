# AMDC-1: Adaptive Multi-Model Data Compression

Three lossless codecs in one repo, plus a streaming transfer layer (AMDT) on top of the fast one.

* **`amdc1`: maximum ratio** (context mixing, format v4). Spec: `docs/AMDC-1_Specification_v1.4.md`.
* **`amdcb`: middle tier, experimental** (BWT + context-mixed ranks), about 5 MB/s compress and 10 MB/s decompress per core, ratio between bzip2 and xz. See `docs/AMDC-B_BWT_Tier.md`.
* **`amdcf`: maximum decode speed** (LZ4-compatible LZ77), ~2-4 GB/s per core, with a RAM page codec and compressed page cache. Page levels 3-8 (not LZ4-compatible) trade some decode speed for 4-16 points smaller pages than LZ4; level 8 adds per-page word transforms. Includes a multi-core batch API (`PagePool`) and a C interface (`src/amdcf.h`). See `docs/AMDC-F_Fast_Mode.md`.

`amdc1`: reversible transforms (delta/xor/shuffle, x86 call filter, image residuals, automatic record-length detection) + 15 hashed context
models with check bytes (12 with bit-history states) + 2 match models, mixed by a two-layer logistic mixer network, refined by two APM stages and coded with a
16-bit-probability binary arithmetic coder. C++17, no dependencies.

```
make                      # builds amdc1, amdcf, amdcb and the test programs
make test                 # unit checks, C++/Python cross-checks (amdc1 byte-identity, amdcf interoperability)
make sanitize             # fast codec under ASan/UBSan, incl. decoder fuzz and differential tests
make tsan                 # page cache under ThreadSanitizer (concurrent put/get/erase)
make crosscheck-fast      # amdcf C++ vs the pure-Python reference in reference/amdcf/
make bench-fast           # synthetic match-copy decoder microbenchmark (best case, not real-data speed)
make windows              # amdcf.exe / amdc1.exe / test_fast.exe via MinGW-w64
build/amdc1 compress   [-b BYTES] [-l 0|1|2] [-m BITS] [-j N] [--verify] IN OUT
build/amdc1 decompress [--max-output BYTES] [-j N] IN OUT
build/amdcb compress   [-b BYTES] [-j N] [--verify] IN OUT
build/amdcb decompress [--max-output BYTES] [-j N] IN OUT
python3 bench/bench_real.py --files DIR   # vs gzip/bzip2/xz/7z/zstd/brotli/lz4/zpaq, every result round-trip verified
tools/ablate.sh DIR                       # size impact of removing each model input
```

* `-l 0` lite model (about 3.5x faster), `-l 1` full model + sampled transform search (default), `-l 2` exhaustive search.
* `-m BITS` bounds memory (16..24, default 22). `-l 0 -m 20` runs in about 59 MB, `-l 1 -m 20` in about 111 MB; the default needs about 120 MB (lite) / 270 MB (full).
* Blocks default to 16 MiB (larger blocks share more context; independent 1 MiB blocks cost about 4.6% on text). Blocks are independent and processed in parallel with `-j`; output is identical for any `-j`.
* 8-bit PGM/PPM files get a dedicated lossless image path and are reproduced byte-for-byte.
* `reference/amdcf/` is an independent pure-Python AMDC-F (blocks, pages, container); `make crosscheck-fast` checks it against the C++ codec in both directions.
- `reference/amdc1/` is an independent pure-Python implementation of the same format (`PYTHONPATH=reference python3 -m amdc1 ...`); `make test` checks that both produce byte-identical archives.

* `amdcs` (optional, experimental): a solid multi-file archive mode for AMDC-F that lets the LZ4-format blocks match across files (`build/amdcs pack|unpack|list|bench`).
  It helps on sets of similar files and does nothing for unrelated or random data, and it does not beat `tar+zstd` on ratio. Details, honest numbers and limitations: `docs/AMDC-S_Solid_Mode.md`.

## AMDT: streaming transfer

`src/stream.*` + `build/amdct`: a framed, resumable, per-block-checksummed stream format over the AMDC-F block codec, with
capability negotiation and a mandatory fallback to plain transfer. It compresses as data arrives and decodes as frames arrive;
memory does not grow with file size. Spec, measurements and honest limits: `docs/AMDC-T_Transfer_Format.md`.
Audit of the repo as a transfer technology (with reproduced numbers against lz4/zstd/zlib/brotli): `docs/AUDIT_Phase1.md`.

Documentation for people using AMDT:

| Document | What it is |
|---|---|
| [`docs/INTEGRATION.md`](docs/INTEGRATION.md) | **start here**: how to integrate AMDT (C++, C, Java/Android, HTTP), mandatory safety settings, resume recipe, testing checklist |
| [`docs/AMDC-T_Transfer_Format.md`](docs/AMDC-T_Transfer_Format.md) | the format specification and its measured behaviour |
| [`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md) | compatibility rules, the verified cross-version matrix, release procedure |
| [`docs/AMDT-over-HTTP.md`](docs/AMDT-over-HTTP.md) | `Accept-Encoding` negotiation |
| [`android/README.md`](android/README.md) | Android / JVM package |
| [`docs/RELEASE_AUDIT.md`](docs/RELEASE_AUDIT.md) | release-readiness audit: what was verified, how, and what was not |
| [`CHANGELOG.md`](CHANGELOG.md) | what changed, and how to apply this change set to your repository |

```
make test-stream          # 225k-check unit test + end-to-end script (files, TCP, fallback, damaged stream)
make sanitize-stream      # ASan + UBSan      make tsan-stream   # ThreadSanitizer (threaded encoder)
build/amdct enc|dec IN OUT     build/amdct serve PORT OUT     build/amdct send HOST PORT IN
python3 bench/bench_transfer.py FILE...   # measured codec times + modelled link (the link is a model, see the script header)
```

### Optional zstd backend with per-block transforms

Codec id 16 (`src/zbackend.*`, `src/zxf.*`, vendored `third_party/zstd`, BSD): each block is optionally passed through a short
chain of reversible transforms (delta, xor, byte-plane shuffle, x86 call filter, word delta) picked per block by a cheap
two-stage search, then compressed with zstd. It is negotiated through the existing Hello (bit 16) and never sent to a peer
that cannot decode it; `make ZSTD=0` builds without any third-party code and AMDT behaves exactly as before.
`amdct enc -z 3 IN OUT` uses it; `--link MBPS` makes the encoder link-adaptive (RAW, or the strongest level that keeps up with
the link); `amdct send/serve` negotiate it automatically.

```
make test-zstd             # 156k-check unit test + end-to-end script (files, TCP in every capability combination)
make sanitize-zstd         # ASan + UBSan      make tsan-zstd   # ThreadSanitizer
python3 bench/bench_transfer.py --zstd FILE...   # adds amdt-z1 / amdt-z3 / amdt-z3nx rows and a "best" row per link speed
```

Measured on the model (1 vCPU): on structured binary data the transform chain is the whole story (fixed-size records: 6.8% of
the original vs 33.2% for plain zstd-3; sensor int16: 26.6% vs 65.1%; shared libraries 31.9% vs 35.4%); on text and JSON the
backend matches plain zstd; on random data it costs framing overhead only. On fast links (>= 1 Gbit/s) the transform search
is slower than plain zstd-1 or no compression, which is why the link-adaptive mode exists. Results:
`bench/results_transfer/end_to_end_zstd.txt`.

Integration: a pure-C API (`src/amdt_c.h`), a Java/Android package with JNI (`android/`, NDK builds for four ABIs in CI, JNI tested
on a desktop JVM), and HTTP `Accept-Encoding: amdt-z` negotiation (`docs/AMDT-over-HTTP.md`, `tools/amdt_http.py`). Real
rate-limited TCP transfers (`bench/link_test.py`, results in `bench/results_transfer/real_link_throttled.txt`): e.g. a 4.8 MB records
file takes 3.9 s plain at 10 Mbit/s and 0.30 s with `--link`; random data costs nothing extra.

Honest status: AMDC-F's LZ4-class codec is still not competitive on ratio; with the zstd backend AMDT is. Tested natively on
Linux x86-64; the same sources build and pass their full suites on ARM64 and big-endian s390x (both emulated) with byte-identical
encoder output, and compile for Windows x64 (MinGW, not run).

## Results (complete Silesia corpus, 211.9 MB, one core, every round trip verified)

| tool | size | compress MB/s | decompress MB/s |
|---|---|---|---|
| gzip -9 | 31.91% | 8.8 | 136 |
| zstd -22 | 24.78% | 1.4 | 353 |
| brotli -11 | 23.39% | 0.40 | 218 |
| xz -9e | 22.86% | 1.3 | 62 |
| zpaq -m3 | 21.96% | 3.3 | 4.0 |
| **amdc1 -l 0** | 21.28% | 0.92 | 0.80 |
| **amdc1 -l 1** | **19.01%** | 0.26 | 0.28 |
| zpaq -m5 | **18.45%** | 0.35 | 0.35 |

amdc1 -l 1 is smaller than every mainstream tool (gzip, bzip2, xz, 7z, zstd, brotli) on all 12 files: 16.9% smaller than xz, 18.7% than brotli, 23.3% than zstd.
**zpaq -m5 is still 3.0% smaller overall** (amdc1 wins `nci`, `sao`, `xml`). Context mixing decodes as slowly as it encodes
(about 219-1,257x slower than xz/zstd decoding), so this is a ratio-first codec; use `amdcf` when decode speed matters. Full tables, memory
settings and caveats: spec section 12; raw data: `bench/results_silesia.csv`. Timings come from a slow 2.1 GHz virtualised core; compare ratios between rows, not absolute speeds.
