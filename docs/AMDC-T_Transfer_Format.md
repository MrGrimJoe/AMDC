# AMDT: streaming transfer format (AMDC-T)

AMDT carries data between two endpoints as a stream of independent, individually checksummed frames. It sits on top of
the AMDC-F block codec (`src/fast.cpp`) and is implemented in `src/stream.hpp` / `src/stream.cpp`. Reference tool:
`build/amdct`. Tests: `tests/test_stream.cpp`, `tests/test_amdct.sh`.

Why a new container: the older AMDF container needs the whole input in memory, writes the total size first and one
checksum last, so a receiver cannot verify or deliver anything until the transfer ends, and a broken transfer cannot
resume. AMDT fixes exactly that. It does not change the compression algorithm (see "What this does not do").

## Properties

* **Streaming.** The encoder emits a frame as soon as one block (default 256 KiB) of input exists. The decoder delivers a
  block as soon as its frame is complete. Memory is `O(block size x threads)`, independent of file size.
* **Per-block integrity.** Every frame carries a 64-bit check over its 14 header bytes and the raw block it stands for.
  A flipped bit in a header, payload, sequence number or codec id is detected before that block is delivered.
  Everything delivered before an error is verified correct (tested by flipping every bit of a stream and by truncating
  at every length).
* **Sticky failure.** Once `Decoder::feed()` has thrown (for a bad stream or because the caller's callback threw), the decoder is
  permanently failed: later `feed()` calls throw and deliver nothing, so an ignored exception cannot be followed by more output or
  by `finished()` becoming true. (Found by `tests/test_hostile.cpp`; the C API was already sticky.)
* **Resume.** Frames carry a 32-bit sequence number. A receiver that has delivered `n` blocks asks the sender to restart
  at block `n` (`Decoder::next_seq()`, `EncoderParams::start_seq`). Frames the receiver already has (overlap,
  retransmission) are skipped, not delivered twice. A gap (missing block) is an error that names the resume point.
  The exact resume recipe (including the short-final-block case) is in `docs/INTEGRATION.md` section 9 and is tested at every
  byte offset of several streams by `tests/test_resume.cpp`. The `amdct` command line reports the resume point but does not resume.
* **Bounded resources.** Block size is declared in the header and capped by `DecoderLimits::max_block_log2`; a frame
  announcing a payload larger than any valid block is rejected from its 14-byte header alone; LZ frames claiming more than
  255x expansion are rejected before decoding; total output is capped by `max_total`. Codec 16 frames have **no ratio guard**
  (legitimate zero-heavy blocks exceed any fixed ratio): their cost is bounded by the block size and by `max_total`, so the receiver
  must set `max_total` (the default is 1 TiB, a ceiling). Measured with a valid, correctly signed 200 KB stream claiming 1 GiB
  (5,348:1): the decoder produces it at about 4.9 GB/s with no memory growth, or stops within milliseconds at a 16 MiB limit
  (`tests/test_hostile.cpp`).
* **Per-block codec choice.** Each block is stored as RAW, LZ4-format, FILL or (optional backend, codec 16) zstd with a
  per-block transform chain, whichever applies. Blocks that do not
  shrink by at least 3% are stored. A cheap three-window probe (3 x 2 KiB) skips the full compression attempt on
  incompressible blocks (random data and already-compressed files cost framing overhead only: 0.009%).
* **Deterministic output.** For a fixed `stream_id` the byte stream is identical for any thread count.

## Not a security layer

The checks detect corruption and truncation, not tampering: the hash is not a MAC. AMDT must run **inside** an
authenticated, encrypted transport (TLS/QUIC/SSH) between the two endpoints, or on an explicitly trusted gateway. It
never inspects or alters transport security. Compressing attacker-influenced data together with secrets before
encryption can leak information through the compressed size (CRIME/BREACH class). AMDT frames are independent per
block, which limits but does not remove that risk; do not compress secrets mixed with attacker-controlled data.

## Byte layout (all integers little-endian)

Stream header, 24 bytes:

| off | size | field |
|---|---|---|
| 0 | 4 | magic `AMDT` |
| 4 | 1 | format version (1) |
| 5 | 1 | flags (must be 0; unknown flags are rejected) |
| 6 | 1 | block size as log2, 12..24 |
| 7 | 1 | encoder level (informational, unchecked) |
| 8 | 8 | stream id (identifies the stream across resumed sessions; unchecked here, compared on resume) |
| 16 | 8 | total length, or `0xFFFFFFFFFFFFFFFF` if unknown |

Frame: 14-byte header, payload, 8-byte check.

| off | size | field |
|---|---|---|
| 0 | 1 | type: 0 DATA, 1 END |
| 1 | 1 | codec: 0 RAW, 1 LZ4 block, 2 FILL, 16 ZSTD (optional backend; 3..15 reserved built-in, 17..63 reserved for external backends) |
| 2 | 4 | sequence number (DATA: block index; END: number of blocks) |
| 6 | 4 | raw length (DATA: 1..block size; END: 0) |
| 10 | 4 | payload length |
| 14 | n | payload (RAW: the block; LZ4: one LZ4 block; FILL: one byte; END: u64 total length) |
| 14+n | 8 | check = `hash64(header[0..14]) * 0x9E3779B97F4A7C15 ^ hash64(raw block or END payload)` |

All blocks except the last are exactly block-size; a DATA frame after a short block is an error. The END frame carries
the total length, which must equal the bytes delivered (and the header's total length, if given). A stream without a
verified END frame is incomplete (`Decoder::finished()` stays false).

## Codec 16: zstd with per-block transforms (optional backend)

Payload: `[nxf u8][nxf x (id u8, k u16 LE)][one zstd frame]`, `nxf` = 0, 1 or 2. The zstd frame must declare a content size equal
to the frame's raw length (checked before decoding); the decoder decompresses it and then applies the inverse of the listed
transforms in reverse order, so the frame check (which covers the raw block) verifies the whole chain. Transforms are
length-preserving and defined for every length; the decoder rejects unknown ids and invalid parameters:

| id | transform | k |
|---|---|---|
| 1 | byte delta at distance k | 1..4096 |
| 2 | byte xor at distance k | 1..4096 |
| 3 | byte-plane shuffle (record size k; a tail shorter than k is copied) | 2..4096 |
| 5 | x86 E8/E9 relative -> absolute (same algorithm as AMDC-1 transform 5) | 0 |
| 6 | little-endian word delta | 2, 4 or 8 |

Selection is a pure function of the block (stage 1 ranks candidates on one 8 KiB window with zstd -3, stage 2 re-measures the best
three on three windows with zstd -1 and accepts a chain only if it beats the untransformed windows by 3%), so output is
identical for any thread count. A block that is text-like, or saves less than 3% on the screening windows, gets no search.
A chain that turns out not to help on the whole block is retried untransformed, then stored.

## Link-adaptive encoding (optional, codec 16 only)

A sender is a two-stage pipeline (encode, then drain onto the link): the transfer takes max(encode time, wire time) and is best
when the two are balanced. `EncoderParams::link_mbps > 0` makes the encoder pick, per block, a rung from: RAW; zstd -5..1 without
transform search; zstd 1 with the search; stronger levels with the search (up to `zstd_max_level`). After every block it compares
the measured encoder speed (times `threads`) with the link:

* raw rate < link: encoding cannot even keep pace in uncompressed terms, so compressing cannot help. Step down (straight to RAW
  if more than 6x too slow).
* compressed output rate > 1.25 x link: wire-bound, the encoder can afford more effort for a smaller stream. Step up.
* compressed output rate < 0.9 x link: encoder-bound, the link sits idle. Step down.

Rates are averaged over 3+ blocks and re-measured after every change. While at RAW a 64 KiB sample is timed at the fastest level
to decide when stepping up pays off again. Output then depends on timing (not deterministic). The first version compared the
*raw* rate with the link, which over-compresses and idles the link (a real throttled transfer exposed it: 4.5 s instead of 1.1 s).
Validated on real rate-limited TCP transfers: see `bench/results_transfer/real_link_throttled.txt`.

## Capability negotiation

`Hello` is 12 bytes: `AMDH`, min version, max version, max block log2, max level, codec bitmask (codecs this side can
decode; bit 16 = zstd, only ever set or agreed by builds that include the backend). `negotiate(sender, receiver)` returns the common version, block size and codec set, or `ok = false`. When `ok`
is false (peer sent nothing valid, no common version, no raw codec) the sender **must** use ordinary uncompressed or
conventionally compressed transfer. Unknown codec bits are never agreed. How the Hello travels (HTTP header, TLS ALPN or
extension, first message of a custom protocol) is left to the integrator; `amdct send/serve` uses the simplest possible
TCP exchange to demonstrate the fallback, and is a reference, not a standard.
The sender needs the receiver's Hello before it can send the first data byte, so negotiation costs half a round trip (about +0.1 s at
200 ms RTT, measured in `bench/results_transfer/network_conditions.txt`); in-band negotiation such as HTTP headers adds no round trip.

## What was measured

All numbers below were measured on a 1-vCPU shared VM (g++ 13, -O3), not estimated.

* `tests/test_stream.cpp`: 225,319 checks, 0 failed, also under ASan+UBSan; threaded paths clean under ThreadSanitizer.
* `tests/test_amdct.sh`: file round trips (levels 1 and 2, 3 threads, empty/zero/random/odd-sized inputs), TCP transfer
  over loopback, fallback to plain when the peer offers no compatible version, damaged stream rejected.
* End-to-end transfer time: `bench/bench_transfer.py`, results in `bench/results_transfer/end_to_end_model.txt`.
  Per-block compress/decompress times are measured; the **network is a model** (pipelined link with rate and latency; no
  packet loss, no congestion control, no real WAN). Sender and receiver CPUs are modelled as separate cores of the speed
  measured here, single-threaded. Read the table as "what the measured codec speeds imply on an ideal link".

## Optional zstd backend: what was measured

`bench/results_transfer/end_to_end_zstd.txt` (same model and caveats as above; the zstd codec time includes the transform
search). Wire size and modelled transfer time, seconds:

| file | codec | wire % | 10 Mbit/s | 100 Mbit/s | 1 Gbit/s | 10 Gbit/s |
|---|---|---|---|---|---|---|
| data.json | plain | 100.0 | 1.990 | 0.217 | 0.040 | 0.022 |
| data.json | amdt-1 (LZ4) | 19.9 | 0.413 | 0.060 | 0.026 | 0.025 |
| data.json | zstd-3 | 12.6 | 0.268 | 0.045 | 0.027 | 0.026 |
| data.json | amdt-z3 | 12.6 | 0.269 | 0.046 | 0.029 | 0.029 |
| exe_bin | plain | 100.0 | 6.420 | 0.660 | 0.084 | 0.026 |
| exe_bin | zstd-3 | 43.2 | 2.789 | 0.298 | 0.066 | 0.065 |
| exe_bin | amdt-z3 | 42.1 | 2.718 | 0.292 | 0.095 | 0.094 |
| libs_so | zstd-3 | 35.4 | 2.285 | 0.248 | 0.054 | 0.054 |
| libs_so | amdt-z3 | 31.9 | 2.068 | 0.228 | 0.083 | 0.083 |
| records.bin | zstd-3 | 33.2 | 1.295 | 0.148 | 0.041 | 0.040 |
| records.bin | amdt-z3 | 6.8 | 0.283 | 0.048 | 0.043 | 0.043 |
| sensor_i16.bin | zstd-3 | 65.1 | 2.104 | 0.230 | 0.046 | 0.044 |
| sensor_i16.bin | amdt-z3 | 26.6 | 0.873 | 0.108 | 0.054 | 0.054 |
| random.bin | amdt-z3 | 100.0 | 3.221 | 0.341 | 0.053 | 0.024 |

Reading it: the transform chains win big on structured binary data and win modestly on executables and libraries; on text they
change nothing; at 1 Gbit/s and above the search costs more than it saves and plain transfer or plain zstd-1 is faster, which
is what link-adaptive mode is for. Encode throughput on binaries is about 110-130 MB/s (the search), decode 650-770 MB/s.

Tests: `tests/test_zstd.cpp` (156,424 checks: negotiation, 448 round-trip cases, every transform for awkward lengths,
determinism across thread counts, chunked feeding, malformed payloads, every prefix and ~124k bit/byte mutations of
streams: never wrong output, duplicates and resume, link-adaptive), also under ASan+UBSan and (threaded subset)
ThreadSanitizer; `tests/test_amdct_zstd.sh` (files fixed and link-adaptive, TCP with every combination of sender/receiver
capability, plain fallback, damaged stream). The frame check covers the header and the decoded block, not every wire bit, so
a flip that does not change the decoded data (e.g. the unchecked stream-id byte, padding inside a zstd frame) is accepted.

Platforms. x86-64 Linux native. The same sources were cross-built and the full unit suites run under qemu on ARM64 and on
s390x (**big-endian**): encoder output is byte-identical to x86-64 (apart from the clock-derived stream id) in every mode, and
streams decode in both directions. Making that true required fixing AMDC-F, which used native-endian loads in its hash, LZ4
decoder, bit reader and word-delta transform; they are now explicit little-endian, compile to the same plain loads on
little-endian hosts, and the Python reference cross-check still passes (the format did not change). Windows x64 was
cross-compiled with MinGW-w64 without warnings but could not be run here (Wine crashes in the sandbox); `amdct serve/send` are POSIX-only.
The amdc1 / amdcb / solid codecs were not audited for endianness.

## Integration

* **C API** (`src/amdt_c.h`, pure C11): opaque encoder/decoder handles, pull model, one-shot helpers. Tested by `tests/test_amdt_capi.c`.
* **Java / Android** (`android/`): JNI glue + `com.amdt` (`AmdtOutputStream`, `AmdtInputStream`, `AmdtEncoder`, `AmdtDecoder`,
  one-shot helpers). JNI layer tested on a real JVM (`android/test/AmdtJniTest.java`); NDK builds for four ABIs are checked in CI.
* **HTTP** (`docs/AMDT-over-HTTP.md`, `tools/amdt_http.py`): `Accept-Encoding: amdt-z, amdt` / `Content-Encoding`, identity fallback
  for everything else. Tested by `tests/test_http.py`.

## What this does not do (yet)

* **Ratio (default build path).** Without the optional zstd backend, the only compressing codec on this path is the LZ4-format block codec with a 64 KiB window and no entropy
  stage. On JSON it produces 30.4% of the input where zstd -1 produces 16.6%; on source text 37.6% vs 25.5%. On the
  modelled links up to 1 Gbit/s, zstd -1/-3 finish compressible transfers sooner than AMDT level 1/2 (see the results file). AMDT is the
  transport; a stronger backend is the highest-value next step (codec ids 3..63 are reserved for it).
* **Multi-core encode on the wire path** exists (`EncoderParams::threads`, batches of N blocks, tested for identical
  output and TSan-clean) but is not yet benchmarked end to end; the model above uses one thread.
* **Link-adaptive level choice** exists only for the zstd backend (see above). It was validated on throttled loopback links up to 400
  Mbit/s, not on a real WAN with loss and latency, and not above ~400 Mbit/s (the Python throttle cannot go faster). At 10 Gbit/s
  plain transfer is faster than every codec tested on every file in the model.
* **Resume across process restarts** is supported by the library (`Decoder::resume`, `start_seq`) but `amdct` does not
  persist state; it is exercised only in the unit tests.
* **Platforms.** Built and tested on Linux x86-64 only in this work. The TCP part of `amdct` is POSIX-only. CMake and CI
  entries for Windows were added but not run here. No Android, macOS or iOS build was attempted.
