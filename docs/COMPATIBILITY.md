# Compatibility

What stays compatible with what, what is **verified** (with the test that proves it), and what is **policy** the maintainer adopts
for future changes. Verified statements name their test; policy statements are marked *Policy*.

## 1. The surfaces

| Surface | Defined in | Version marker |
|---|---|---|
| AMDT stream (frames, checksums, codecs 0/1/2/16) | `AMDC-T_Transfer_Format.md` | format version byte in the 24-byte stream header (currently 1) |
| Capability negotiation (`Hello`, 12 bytes) | same | min/max version bytes + 32-bit codec bitmask |
| AMDC-F container and raw LZ4-format block | `docs/AMDC-F_*.md`, `fast.hpp` | container magic/version |
| C API, Java API | `src/amdt_c.h`, `android/java` | `amdt_version()` string |

## 2. Rules that make streams compatible

1. **A decoder never skips what it does not understand.** An unknown frame type, an unknown codec id, an unsupported stream version
   or an invalid transform parameter is an error. This is what makes it safe to add codecs: an old decoder fails cleanly instead of
   producing wrong data. *Verified:* `tests/test_compat.py` (a codec-16 stream is rejected by the first AMDT release with a clear
   error and only correct bytes written), `tests/test_hostile.cpp` (unknown codec/type/transform lies, all with valid checksums).
2. **A sender uses only codecs the receiver advertised.** The receiver's Hello bitmask lists what it can decode; the agreed set is
   the intersection with what the sender can encode, restricted to ids the *local* build can decode. *Verified:* mixed-version TCP
   matrix below.
3. **Codec ids:** 0 raw, 1 LZ4-format, 2 fill, 3-15 reserved for built-in codecs, 16 zstd + transforms, 17-63 reserved for external
   backends. Each new codec takes a new id and a new capability bit.
4. **Codec 16's payload** is `[nxf][nxf x (id, k)][zstd frame]`. Transform ids 1, 2, 3, 5, 6 are part of the format. A decoder rejects an
   unknown id. *Policy:* a new transform must ship under a **new codec id** (so it is gated by negotiation), never as a new id inside
   codec 16, because codec 16 has no sub-capability bits.
5. **Format version 1 is frozen.** *Policy:* any change that an old decoder could misread bumps the version byte; the Hello's
   min/max version range then lets both sides pick the highest common one.
6. **Little-endian everywhere, on every host.** Multi-byte values in the format, the checksums and the match finder are explicitly
   little-endian. *Verified:* encoder output is byte-identical on x86-64, ARM64, 32-bit ARM and big-endian s390x
   (`RELEASE_AUDIT.md`, platform matrix).

## 3. Verified cross-version matrix

Produced by `tests/test_compat.py` using binaries built from two older commits of this repository: the original `main` (before AMDT
existed; AMDC-F only) and the first AMDT release (the commit titled "AMDT: streaming transfer format ..."). 89 checks, 0 failed:

| Direction | Result |
|---|---|
| first-AMDT encoder -> current decoder (levels 1 and 2, six input types incl. empty) | identical output |
| current encoder (built-in codecs) -> first-AMDT decoder | identical output |
| first-AMDT and current encoders, same input | **byte-identical** streams (stream id masked) |
| current encoder with codec 16 -> first-AMDT decoder | rejected with a clear error; bytes written before the error are a correct prefix |
| TCP: old sender -> new receiver | AMDT negotiated, identical file (the old sender ignores the new codec bit) |
| TCP: new sender -> old receiver | negotiation drops zstd (`codecs=0x7`), identical file |
| TCP: new <-> new | zstd negotiated (`codecs=0x10007`); with `--no-zstd` falls back to `0x7` |
| AMDC-F container: original `main` compressor vs current (levels 1, 2) | **byte-identical** containers and raw blocks; each decompresses the other's |

Regression protection without old builds: `tests/vectors/v0.1/` holds 24 files produced by those old binaries (AMDT streams and AMDC-F
containers), and `tests/test_compat_vectors.py` decodes them with the current build and compares SHA-256 of the plaintext. The
plaintexts are regenerated from pure integer math (`tests/compat_data.py`), so they are identical on every Python version.

## 4. When you release a new version

1. Build the previous release (`git worktree add ../prev <tag>` then `make build/amdct build/amdcf`) and run
   `python3 tests/test_compat.py build --old-amdt ../prev/build --old-main ../<older>/build`.
2. If the format gained anything, add `tests/vectors/<new version>/` using `tests/gen_compat_vectors.py` with the **new** binaries and
   keep the old directories forever.
3. Update this file: the matrix, the codec id table, and (policy) bump the format version for any change an old decoder could misread.

## 5. API stability

*Policy, not yet a promise:* until 1.0, the C API function names and `AMDT_*` error values and the Java classes are intended to stay
source-compatible within a minor version, but the library is distributed as source (static link), so there is no shared-library ABI to
break. `amdt_version()` and `Amdt.version()` identify the build; `amdt_has_zstd()` / `Amdt.hasZstd()` report the optional backend.
