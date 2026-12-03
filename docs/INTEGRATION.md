# Integrating AMDT into an application

This is the developer guide. It tells you what AMDT guarantees, which API to use for your platform, which settings are mandatory
for safety, how to negotiate, how to resume an interrupted transfer, and how to test your integration. Every code excerpt is taken
from `examples/`, which is compiled and run in CI (`make examples`), so it cannot drift from the real API.
The format itself is specified in [`AMDC-T_Transfer_Format.md`](AMDC-T_Transfer_Format.md); what was verified, and what was not,
is in [`RELEASE_AUDIT.md`](RELEASE_AUDIT.md); compatibility rules are in [`COMPATIBILITY.md`](COMPATIBILITY.md).

## 1. What AMDT is, and what it is not

AMDT turns a byte stream into a sequence of independent, individually verified **blocks** (default 256 KiB), each optionally
compressed, followed by an **end frame** that proves the stream is complete. The receiver can decode while bytes arrive and can
hand every verified byte to the application immediately.

It gives you:

* **Integrity of what is delivered.** A byte is only handed to your callback after its block's checksum has been verified.
  Damaged, truncated, duplicated, reordered or forged-length streams are rejected; a stream is only *finished* after the end frame.
* **Truncation detection.** A plain TCP transfer cut short looks like a successful short file; an AMDT transfer reports an error.
* **Resumability** at block boundaries (section 9), and a per-block choice of codec so incompressible data is not expanded.
* **Bounded resources** when you set the limits in section 7.

It does **not** give you: confidentiality, authentication, or protection against a peer that *deliberately* builds a valid stream
(the checksums are not MACs). Run it inside TLS (or authenticate the stream yourself) when the peer is not trusted. It is also not
a transport: it needs an ordered, reliable byte stream underneath (TCP, a file, an HTTP body).

## 2. Choose an integration path

| Your situation | Use | Section |
|---|---|---|
| C++ application or server | `src/stream.hpp` (`Encoder`, `Decoder`) | 4 |
| C, or a language with a C FFI (Rust, Go, C#, Swift, Python ctypes) | `src/amdt_c.h` | 5 |
| Android / any JVM | `android/` (`com.amdt`, JNI) | 6 |
| HTTP client/server you control | `Accept-Encoding: amdt-z, amdt` | 8 |
| Quick tests, scripts, interop checks | `build/amdct` command line | 10 |

## 3. Build and dependencies

* **Make (Linux/macOS/MinGW):** `make build/amdct` builds the tool and the library objects. `make ZSTD=0` builds with **no
  third-party code**; the optional zstd backend (BSD-licensed, vendored in `third_party/zstd`) is on by default.
* **CMake:** the repo's `CMakeLists.txt` provides `amdcstream` (static library, option `AMDT_ZSTD`, default ON). Link it and
  include `src/`.
* **Android/JVM:** `android/CMakeLists.txt` builds `libamdt.so` (section 6).
* **Compiler:** C++17. No other dependencies; the library uses `std::thread` for multi-threaded encoding (link `-pthread`).
* **Platforms:** see the support matrix in `RELEASE_AUDIT.md` for what has actually been executed (and what has only been compiled).

## 4. C++ API

```cpp
#include "stream.hpp"
using namespace amdc1::stream;
```

**Encode.** Parameters are fixed for one stream; keep them if you may need to resume.

```cpp
EncoderParams p;
p.block_log2 = 18;                  // 256 KiB blocks
p.stream_id = 0x1234;               // any 64-bit id; a resumed stream must carry the same one
if (zstd_backend_available()) { p.codecs |= kCapZstd; p.zstd_level = 3; }   // only if the PEER can decode codec 16 (section 7)
Encoder enc(p, [&](const uint8_t* d, size_t n) { /* write n stream bytes to your transport */ });
enc.push(data, size);               // as many times as you like
enc.finish();                       // flush and write the end frame; mandatory
```

**Decode.** `feed()` accepts any chunking (even one byte at a time). The callback receives verified bytes only.

```cpp
DecoderLimits lim;
lim.max_total = 64u << 20;          // MANDATORY for untrusted input: the default is 1 TiB
lim.max_block_log2 = 20;            // bounds the decoder's memory to about one block
Decoder dec(lim);
try {
    dec.feed(chunk, n, [&](const uint8_t* d, size_t k) { /* store k verified bytes */ });
} catch (const StreamError& e) { /* corrupt, truncated-then-garbage, over limit, unsupported codec ... */ }
// when the transport reports end-of-stream:
if (!dec.finished()) { /* the stream was cut short: treat as failure, resume or retry */ }
```

* A stream is **complete only when `finished()` is true** (end frame seen and verified). Reaching end-of-input without it is a
  failure, even if no exception was thrown.
* `StreamError` is the only exception the decoder throws for bad input. Exceptions thrown by *your* callback propagate unchanged.
  After any exception the `Decoder` is **permanently failed**: further `feed()` calls throw `StreamError` and deliver nothing, so
  discard it and start a new one (resume, section 9).
* Threads: `EncoderParams::threads > 1` encodes blocks in parallel; output is identical for any thread count (except in the
  timing-dependent link-adaptive mode). A given `Encoder` or `Decoder` object is not thread-safe.
* Convenience: `encode_all(ptr, n, params)` and `decode_all(ptr, n)` do a whole buffer in one call.

## 5. C API

`src/amdt_c.h` is pure C11: opaque handles, **pull model, no callbacks** (push input, then read whatever output is ready).

| Function | Contract |
|---|---|
| `amdt_encoder_new(zstd_level, block_log2, threads, link_mbps, transforms)` | `zstd_level` -5..22 or `AMDT_NO_ZSTD`; `block_log2` 12..24; returns NULL on bad arguments |
| `amdt_encoder_push` / `_finish` / `_read` | drain with `_read` after every push; the output queue grows until you do |
| `amdt_decoder_new(max_output)` | **always pass a limit** for untrusted input (0 = 1 TiB default) |
| `amdt_decoder_feed` / `_read` / `_finished` | `AMDT_ERR_CORRUPT` on damage; afterwards every call returns `AMDT_ERR_STATE` |
| `amdt_decoder_error` / `_next_seq` / `_bytes_out` | diagnostics and the resume point |
| `*_free` | always; handles own memory |

Handles are **not thread-safe**; use one per stream. If the library was built without zstd, `amdt_has_zstd()` is 0 and
`zstd_level` is ignored. Complete working code: `examples/amdt_c_example.c`.

## 6. Android and the JVM

1. Add `android/java` as a Java source directory and point Gradle at the native build:
   `android { externalNativeBuild { cmake { path "<repo>/android/CMakeLists.txt" } } }` (NDK required; ABIs arm64-v8a, armeabi-v7a, x86_64, x86;
   `minSdk` 21 or higher).
2. If you minify with R8/ProGuard, keep the JNI entry points: `-keep class com.amdt.Amdt { native <methods>; }`.
3. Use the stream wrappers; they work with sockets, files and `HttpURLConnection`:

```java
try (OutputStream os = new AmdtOutputStream(wire, Amdt.DEFAULT_LEVEL)) { os.write(data); }      // close() writes the end frame
try (InputStream is = new AmdtInputStream(wire, 64L << 20)) { back = is.readAllBytes(); }        // second argument: max output
```

* `AmdtException` (an `IOException`) is thrown for damaged or truncated input, never wrong data; its numeric error code is the
  public field `code`.
* `AmdtEncoder`/`AmdtDecoder` own native memory: always `close()` them (try-with-resources). One instance per stream/thread.
* `Amdt.hasZstd()` tells you at runtime whether codec 16 is available.
* Status: the JNI layer is tested on a desktop JVM; the NDK build is exercised by the `android-ndk` CI job. See `android/README.md`.

## 7. Negotiation, versions and what you may send

Both sides must agree on what the stream may contain **before the first byte**. The 12-byte `Hello` carries the version range,
the largest block the receiver will buffer, and a bitmask of the codecs the receiver can *decode*.

```cpp
Hello mine;                                         // receiver: advertise everything you can decode
if (zstd_backend_available()) mine.codecs |= kCapZstd;
uint8_t wire[kHelloSize]; hello_encode(mine, wire); // send to the peer ...
Hello theirs; hello_decode(received, kHelloSize, theirs);   // ... and decode theirs
Agreed a = negotiate(my_hello_as_sender, theirs, 18);
if (!a.ok) { /* peer cannot take AMDT: fall back to plain bytes */ }
else { EncoderParams p; p.codecs = a.codecs; p.block_log2 = a.block_log2; /* ... */ }
```

Rules:

* Only use codecs in `Agreed::codecs`. A decoder that meets a codec it does not know **rejects the stream** (it never skips it),
  so sending codec 16 to a peer without the backend fails cleanly instead of producing wrong data.
* A receiver advertises *everything it can decode*; the sender picks.
* The Hello costs **half a round trip**: the sender must receive the receiver's Hello before the first data byte. That is invisible
  on a LAN but about +0.1 s at 200 ms RTT (measured in `bench/results_transfer/network_conditions.txt`). Negotiate in-band with
  something you already send (HTTP headers need no extra round trip) when latency matters.
* Carry the Hello in your own protocol (HTTP header, TLS ALPN or extension, an application handshake). `amdct serve/send` shows one
  possible framing over plain TCP and is a reference, not a standard.
* Details and the cross-version guarantees: [`COMPATIBILITY.md`](COMPATIBILITY.md).

## 8. HTTP

Content-coding negotiation, no new protocol: see [`AMDT-over-HTTP.md`](AMDT-over-HTTP.md) and the reference server/client
`tools/amdt_http.py`. Serve `identity` to every client that does not offer `amdt-z`/`amdt`, for `Range` requests, tiny files and
already-compressed types, and always send `Vary: Accept-Encoding`. Unmodified browsers will not decode these tokens.

## 9. Resuming an interrupted transfer

AMDT gives you the building blocks; **the `amdct` command line does not resume** (it reports where to resume and stops). In your
application:

1. **Receiver:** keep the verified bytes you stored. On interruption compute
   `rb = decoder.bytes_out() >> block_log2` (the last block boundary at or below what was delivered) and truncate your stored data to
   `rb << block_log2` bytes. (If the last delivered block was a short final block it is dropped here and sent again.)
2. **Sender:** re-encode the rest with the **same** `EncoderParams` (same `stream_id`, `block_log2`, level, codec set) and
   `start_seq = rb`, starting from byte `rb << block_log2` of the source.
3. **Receiver:** `new Decoder(limits)` then `resume(stream_id, rb, rb << block_log2)`, and feed the new stream.

`examples/amdt_cpp_example.cpp` runs exactly this. `tests/test_resume.cpp` cuts streams at **every** byte offset, resumes with this
recipe and requires byte-identical output, for every codec combination. A decoder also silently drops frames whose sequence number it
already delivered, so a sender that resumes slightly early is harmless; a gap is an error.

## 10. The command-line tool (reference and testing)

```
amdct enc [-z LEVEL] [--link MBPS] [--no-xf] IN OUT      amdct dec IN OUT
amdct serve PORT OUT                                     amdct send HOST PORT IN [--plain] [--no-zstd] [--link MBPS]
```

Use it to produce test streams, to check interoperability with your integration (`amdct dec` must accept your encoder's output and
yours must accept `amdct enc` output), and as a protocol example. `serve/send` are POSIX-only.

## 11. Choosing parameters

| Goal | Setting |
|---|---|
| LAN / fast local transfer | built-in codecs (`AMDT_NO_ZSTD`) or zstd level -1..1; or raw if the link is faster than ~1 Gbit/s (see `bench/results_transfer/`) |
| Internet / WAN downloads | zstd level 3, transforms on |
| Slow or metered links | zstd level 9-19, or `--link MBPS` and let it balance encode time against wire time |
| Structured binary data (records, sensor data, tables) | zstd + transforms: the transform search is where most of the gain is |
| Already-compressed data | nothing to do: such blocks are stored raw automatically (cost: framing only, about 22 bytes per block) |
| Many small objects | smaller blocks (`block_log2` 14-16); one stream per object |

Block size trades ratio, latency, memory and resume granularity. Memory is on the order of a few blocks per encoder thread plus the
codec context, and about one block for a decoder.

## 12. Mandatory safety settings (checklist)

* Set **`max_total`** (and `max_block_log2`) on every decoder that reads untrusted input. The default `max_total` is 1 TiB, which is
  a ceiling, not a safe value. The audit's decompression-bomb test feeds a *valid, correctly signed* 200 KB stream that claims 1 GiB of output
  (about 5,300:1); only the limit stops it (refused after 16 MiB in milliseconds), and the decoder's memory does not grow with the
  output either way.
* Enforce your own **timeouts** and maximum input size at the transport; the decoder is not a transport. (The reference tool
  `amdct serve` has no idle timeout, so a peer that disappears without closing the connection leaves it waiting.)
* Use **TLS** when the peer or network is not trusted. Checksums detect accidents, not attackers.
* Do not compress secrets together with attacker-influenced data on a shared channel (the BREACH/CRIME class applies to any
  compression).
* Treat `StreamError` / `AMDT_ERR_CORRUPT` as "discard and retry or resume", never as "ignore and continue".

## 13. Error handling matrix

| Condition | What you see | What to do |
|---|---|---|
| Damaged data | `StreamError` / `AMDT_ERR_CORRUPT` / `AmdtException` | discard the decoder; keep verified bytes; resume (section 9) |
| Cut short (EOF before end frame) | no exception, `finished()` false | same as above |
| Output over your limit | `StreamError` mentioning the limit / `AMDT_ERR_SMALL` | reject the peer or raise the limit deliberately |
| Codec not supported | `StreamError` | renegotiate: the sender used a codec you did not advertise |
| Sequence gap | `StreamError` | the transport lost data: resume |
| Your callback throws | your exception propagates | the decoder is unusable; resume after fixing the cause |

## 14. Testing your integration

1. **Interop:** `amdct enc` your input and decode it with your integration, and the reverse, byte-compare.
2. **Damage:** flip a byte, truncate, reorder two blocks; your application must end in an error state with only verified bytes stored.
3. **Limits:** feed a stream larger than `max_total`; confirm it stops early.
4. **Interrupt and resume:** cut your transport at random points and run section 9; compare the final file.
5. Run this repository's suites for reference: `make test`, `make test-hostile`, `make test-resume`, `make examples`.

## 15. FAQ

* *Is the format stable?* Format version 1 is documented in `AMDC-T_Transfer_Format.md`; the rules for extending it are in `COMPATIBILITY.md`.
* *Big-endian CPUs?* Supported: the format is little-endian by definition and the code is endian-neutral (verified on s390x under emulation).
* *Why is my adaptive transfer slower than fixed zstd on a fast link?* The controller assumes the link speed you give it; if the real
  path is slower or lossy it cannot know. See the audit's network comparison for measured behaviour.
* *Can I add my own codec?* Ids 17..63 are reserved for external backends, only usable after negotiation; see `COMPATIBILITY.md`.
