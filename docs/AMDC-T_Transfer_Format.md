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
* **Resume.** Frames carry a 32-bit sequence number. A receiver that has delivered `n` blocks asks the sender to restart
  at block `n` (`Decoder::next_seq()`, `EncoderParams::start_seq`). Frames the receiver already has (overlap,
  retransmission) are skipped, not delivered twice. A gap (missing block) is an error that names the resume point.
* **Bounded resources.** Block size is declared in the header and capped by `DecoderLimits::max_block_log2`; a frame
  announcing a payload larger than any valid block is rejected from its 14-byte header alone; LZ frames claiming more than
  255x expansion are rejected before decoding; total output is capped by `max_total`.
* **Per-block codec choice.** Each block is stored as RAW, LZ4-format or FILL, whichever applies. Blocks that do not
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
| 1 | 1 | codec: 0 RAW, 1 LZ4 block, 2 FILL (3..15 reserved built-in, 16..63 reserved for external backends) |
| 2 | 4 | sequence number (DATA: block index; END: number of blocks) |
| 6 | 4 | raw length (DATA: 1..block size; END: 0) |
| 10 | 4 | payload length |
| 14 | n | payload (RAW: the block; LZ4: one LZ4 block; FILL: one byte; END: u64 total length) |
| 14+n | 8 | check = `hash64(header[0..14]) * 0x9E3779B97F4A7C15 ^ hash64(raw block or END payload)` |

All blocks except the last are exactly block-size; a DATA frame after a short block is an error. The END frame carries
the total length, which must equal the bytes delivered (and the header's total length, if given). A stream without a
verified END frame is incomplete (`Decoder::finished()` stays false).

## Capability negotiation

`Hello` is 12 bytes: `AMDH`, min version, max version, max block log2, max level, codec bitmask (codecs this side can
decode). `negotiate(sender, receiver)` returns the common version, block size and codec set, or `ok = false`. When `ok`
is false (peer sent nothing valid, no common version, no raw codec) the sender **must** use ordinary uncompressed or
conventionally compressed transfer. Unknown codec bits are never agreed. How the Hello travels (HTTP header, TLS ALPN or
extension, first message of a custom protocol) is left to the integrator; `amdct send/serve` uses the simplest possible
TCP exchange to demonstrate the fallback, and is a reference, not a standard.

## What was measured

All numbers below were measured on a 1-vCPU shared VM (g++ 13, -O3), not estimated.

* `tests/test_stream.cpp`: 225,319 checks, 0 failed, also under ASan+UBSan; threaded paths clean under ThreadSanitizer.
* `tests/test_amdct.sh`: file round trips (levels 1 and 2, 3 threads, empty/zero/random/odd-sized inputs), TCP transfer
  over loopback, fallback to plain when the peer offers no compatible version, damaged stream rejected.
* End-to-end transfer time: `bench/bench_transfer.py`, results in `bench/results_transfer/end_to_end_model.txt`.
  Per-block compress/decompress times are measured; the **network is a model** (pipelined link with rate and latency; no
  packet loss, no congestion control, no real WAN). Sender and receiver CPUs are modelled as separate cores of the speed
  measured here, single-threaded. Read the table as "what the measured codec speeds imply on an ideal link".

## What this does not do (yet)

* **Ratio.** The only compressing codec on this path is the LZ4-format block codec with a 64 KiB window and no entropy
  stage. On JSON it produces 30.4% of the input where zstd -1 produces 16.6%; on source text 37.6% vs 25.5%. On the
  modelled links up to 1 Gbit/s, zstd -1/-3 finish compressible transfers sooner than AMDT level 1/2 (see the results file). AMDT is the
  transport; a stronger backend is the highest-value next step (codec ids 3..63 are reserved for it).
* **Multi-core encode on the wire path** exists (`EncoderParams::threads`, batches of N blocks, tested for identical
  output and TSan-clean) but is not yet benchmarked end to end; the model above uses one thread.
* **Link-adaptive level choice** (skip or lower compression when the link is faster than the codec) is not implemented.
  The numbers show it matters: at 10 Gbit/s plain transfer is faster than every codec tested on every file.
* **Resume across process restarts** is supported by the library (`Decoder::resume`, `start_seq`) but `amdct` does not
  persist state; it is exercised only in the unit tests.
* **Platforms.** Built and tested on Linux x86-64 only in this work. The TCP part of `amdct` is POSIX-only. CMake and CI
  entries for Windows were added but not run here. No Android, macOS or iOS build was attempted.
