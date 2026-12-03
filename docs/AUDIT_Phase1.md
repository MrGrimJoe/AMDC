# Phase 1 audit: AMDC as a universal transfer-compression layer

Independent audit of the repository at commit `92bd872` (main), performed by building and running it. Everything marked
"measured" was run on a 1-vCPU shared VM (Linux x86-64, g++ 13.3, -O3); timings vary roughly +-30% run to run.
Nothing was run on Windows, Android, macOS or iOS.

## What AMDC currently is

Four related codecs in one repo, all C++17 with no dependencies:

| tool | what it is | role for network transfer |
|---|---|---|
| `amdc1` | context-mixing codec, best ratio, about 0.3-0.9 MB/s each way (repo's own Silesia table) | unusable: slower than any link worth compressing for |
| `amdcb` | BWT tier, about 5 MB/s compress / 10 MB/s decompress per core (repo's claim, not re-measured) | unusable for the same reason |
| `amdcf` | LZ4-format LZ77 codec, multi-threaded `AMDF` container, 64 KiB window, plus page formats (levels 3-8) for RAM pages | the only candidate for a transfer layer |
| `amdcs` | solid multi-file mode on top of amdcf | niche, repo itself says it does not beat tar+zstd |

## Reproduced

* **Build:** `make` builds everything in 43 s with no warnings.
* **Tests (all pass):** `test_fast` 468,218 checks; `test_capi` 0 failures; `test_solid` 380 checks; `test_bwt` 3,365 checks;
  `test_amdc1` 6,209 checks. The suite includes mutation/fuzz tests of the decoders, a naive reference decoder, and a pure-Python
  reference implementation cross-check. This is better engineering hygiene than most projects of this size.
* **LZ4 compatibility claim:** verified in both directions against the real `lz4` library (amdcf level 1 and 2 output decoded by
  lz4; lz4 fast and HC-9 output decoded by amdcf) on text, JSON, executables, structured binary and random data.
* **Decode speed claim ("about 2-4 GB/s per core"):** measured 1.6-2.0 GB/s on text/JSON/source, about 2.0-2.2 GB/s on
  executables, up to 5.5 GB/s on incompressible data (a memcpy). Roughly true for the compressible
  workloads that matter, optimistic for text.
* **Not reproduced:** the Silesia ratio tables for amdc1 (corpus not downloadable here; amdc1 is irrelevant to transfer anyway), the
  Windows CI results, the page-level (3-8) RAM benchmarks.

## Measured: amdcf vs established codecs (single thread, whole file, `bench/results_transfer/codec_baseline.txt`)

Size as % of input (lower is better) / decompress MB/s:

| file | amdcf-1 | amdcf-2 | lz4-1 | lz4hc-9 | zstd-1 | zstd-3 | zlib-1 | brotli-1 |
|---|---|---|---|---|---|---|---|---|
| data.json | 30.4 / 2004 | 23.8 / 1614 | 31.8 / 1501 | 21.9 / 2337 | **16.5** / 1061 | 19.1 / 658 | 21.2 / 316 | 18.4 / 484 |
| source (py) | 37.6 / 1601 | 28.8 / 1588 | 37.1 / 1769 | 26.9 / 2017 | **24.9** / 1237 | 22.6 / 1201 | 28.5 / 263 | 25.2 / 369 |
| executable | 50.4 / 1891 | 44.4 / 2177 | 52.3 / 2154 | 42.8 / 2101 | 41.4 / 939 | **36.2** / 958 | 38.6 / 237 | 41.5 / 240 |
| structured binary | 81.1 / 2057 | 79.5 / 2037 | 86.7 / 2080 | 76.9 / 1356 | 69.8 / 590 | 64.5 / 833 | **56.5** / 197 | 70.5 / 166 |
| random / .gz | 100 | 100 | 100.4 | 100.1 | 100 | 100 | 100 | 100 |

Reading: amdcf-1 equals lz4 fast in ratio and speed (the repo says so itself). amdcf-2 is about the same ratio as lz4hc-9 but
compresses at 40-76 MB/s. **Every zstd level is 6-14 points smaller than amdcf on text, JSON and binaries while still
decoding at 0.6-1.2 GB/s**, and on this machine zstd -1 compressed as fast as or faster than amdcf-1 on the compressible files (e.g. JSON 583 vs 434 MB/s, executable 409 vs 229 MB/s; Python bindings, so slightly understated). On the structured
records file even zlib -1 beats everything LZ4-class. amdcf's remaining advantage is decode speed, which only matters
when the link is faster than about 1 Gbit/s.

## Strongest components (keep)

1. `amdcf` block decoder: fast, bounds-checked everywhere, heavily mutation-tested, LZ4-compatible.
2. `hash64` (about 15 GB/s) and the incompressible-data path: random data costs nothing extra.
3. Test infrastructure: sanitizers, fuzz driver, Python reference cross-check, CI.
4. The C interface `amdcf.h` and `PagePool`: a ready embedding surface.

## Biggest weaknesses (for the stated vision)

1. **No streaming at all.** `AMDF` needs the whole input, declares total size first and puts the only checksum last.
   No per-block integrity, no resume, no framing, no negotiation, no network code anywhere. This is the gap the vision depends on.
2. **Ratio is far behind the state of the art** for the same speed class (table above): 64 KiB window and no entropy coding in
   the stream path. The Huffman/split-alphabet work exists only in page levels 3-8, limited to 4,336-byte pages.
3. **Roughly half the repo is irrelevant to transfer.** The AMDC-F path (fast.*, amdcf_c.cpp, pagecache, presets) is 47% of the bytes in
   `src/` (measured with wc); the rest serves amdc1/amdcb/amdcs/amdcread, which are too slow or too niche for a network layer.
4. **Level 2 compresses at 40-76 MB/s** single-threaded: slower than a 1 Gbit/s link (125 MB/s).
5. Little-endian only; Windows/Linux x86-64 are the practical targets; Android/ARM64 is claimed in prose, not tested here.

## How much of the vision exists today

Before this work: roughly 15% (my judgment, not a measurement). The core idea (fast lossless block compression, safe decode, parallel blocks) existed;
everything that makes it a transfer layer did not. After this branch: streaming, per-block integrity, resume, bounded resources,
negotiation with fallback and a reference sender/receiver exist and are tested on Linux. The compression ratio is still the
weak point (see `AMDC-T_Transfer_Format.md`).

## Recommended architecture

1. **Transport (done on this branch):** AMDT, codec-agnostic frames, per-block codec id, negotiation. Keep the AMDF container
   for files and AMDC-F pages for RAM; do not change them.
2. **Backends behind codec ids:** keep amdcf (zero-dependency, fastest decode, LZ4-compatible) and add an *optional* zstd backend
   (build-time flag, negotiated, never required). Measured data says zstd wins transfer time up to about 1 Gbit/s; amdcf wins
   when decode CPU is the bottleneck. A hybrid is the honest answer to "should AMDC use only its own algorithms".
3. **Own algorithm work with a real chance of mattering:** an entropy-coded stream-path block format (the level 5-7 Huffman code
   generalised beyond 4 KiB pages, with a larger window) and per-block filters (byte-plane shuffle/delta for the structured and
   float cases where LZ finds nothing). Both have working prototypes in the repo's page code; the filters already exist in level 8.
4. **Link-adaptive sender:** pick codec/level (or none) per block from measured encode speed and link throughput. At 10 Gbit/s
   every tested codec lost to sending plain bytes.
5. Remove/retire nothing yet; move `amdc1`/`amdcb` out of the default build for the transfer product once the new layer is stable.

## First implementation task (done): the AMDT streaming transfer layer

`src/stream.*`, `src/amdct_main.cpp`, `tests/test_stream.cpp`, `tests/test_amdct.sh`, `bench/bench_transfer.py`,
`docs/AMDC-T_Transfer_Format.md`. Next, in order: (1) optional zstd backend + a stream-path entropy-coded block format,
(2) link-adaptive level selection, (3) end-to-end tests over a real impaired link (netem) and on Windows/Android,
(4) C API for AMDT in `amdcf.h` style.
