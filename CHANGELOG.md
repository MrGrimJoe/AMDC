# Changelog

## 0.2.0 (release candidate) — changes relative to `main` @ 92bd872

### Added
* **AMDT**, a streaming transfer layer on top of AMDC-F: framed, per-block verified, resumable, with capability negotiation and a
  mandatory plain fallback (`src/stream.*`, `build/amdct`, `docs/AMDC-T_Transfer_Format.md`).
* **Optional zstd backend (codec 16)** with per-block transform chains (delta, xor, byte-plane shuffle, x86 filter, word delta),
  vendored zstd 1.5.6 (BSD) in `third_party/zstd`; `make ZSTD=0` / `-DAMDT_ZSTD=OFF` builds without any third-party code.
* **Link-adaptive encoding** (`EncoderParams::link_mbps`, `amdct --link`): per block RAW or a zstd level that balances encode time
  against wire time.
* **C API** (`src/amdt_c.h`), **Java/Android package** with JNI (`android/`), **AMDT-over-HTTP** (`docs/AMDT-over-HTTP.md`,
  `tools/amdt_http.py`).
* **Developer documentation:** `docs/INTEGRATION.md`, `docs/COMPATIBILITY.md`, `docs/RELEASE_AUDIT.md`, compiled examples in `examples/`.
* **Tests:** AMDT unit/fuzz suites, hostile-input suite with valid-checksum frames and a decompression bomb, resume at every byte offset,
  TCP interruption test, cross-version compatibility matrix and golden vectors, JNI test, HTTP test, C API test; benchmarks and
  real/emulated network harnesses (`bench/`).
* **CI:** AMDT, sanitizer, JNI, example and Android NDK (four ABIs) jobs; `workflow_dispatch` so any branch can be run by hand.

### Fixed in code that already existed
* **AMDC-F is now endian-neutral.** Its hash, LZ4 decoder, bit reader and word-delta transform used native-endian loads, so streams
  were unreadable across endianness. They are now explicit little-endian: identical machine code on little-endian hosts, and
  encoder output is byte-identical on x86-64, ARM64, 32-bit ARM and big-endian s390x. **The AMDC-F format did not change**: original
  `main` and this version produce byte-identical containers and raw blocks (`tests/test_compat.py`), and the pure-Python reference
  cross-check passes.

### Compatibility
* AMDC-F containers and raw blocks: unchanged. AMDT format version 1: a decoder without the zstd backend rejects codec-16 streams
  cleanly; negotiation never selects a codec the local build cannot decode. See `docs/COMPATIBILITY.md`.

### Known limitations (details in `docs/RELEASE_AUDIT.md`)
* Windows (MSVC) and Android (NDK) builds of this change set have **not** been run by CI yet; see the release gates in the audit.
* The `amdct` command line does not resume transfers and `amdct serve` has no idle timeout; the library supports resume and
  timeouts are the application's job.
* Link-adaptive mode is validated on emulated links up to 400 Mbit/s, not on a real WAN.

## How to apply this change set

The change set is a series of 9 commits made with `git format-patch` against **`main` @ 92bd872** ("docs: CI results on GitHub Actions
(Linux + Windows)"), which is the current head of `https://github.com/MrGrimJoe/AMDC`. It is delivered as:

| File | Contents |
|---|---|
| `amdt-0.2.0-all-patches.mbox` | the whole series in one file |
| `amdt-0.2.0-patches.zip` | the same series as 9 separate `patches/*.patch` files, for commit-by-commit review |
| `AMDC-amdt-0.2.0-source.zip` | the resulting source tree (tracked files only, no history) |
| `SHA256SUMS` | checksums of the three files above |

```
sha256sum -c SHA256SUMS                       # verify the download
cd AMDC && git checkout main && git pull
git checkout -b amdt-0.2                      # work on a branch, never on main
git am --3way /path/to/amdt-0.2.0-all-patches.mbox
# or, from the zip:  git am --3way /path/to/patches/*.patch
make test                                     # or follow the CI steps in .github/workflows/ci.yml
```

`git am` keeps authorship and commit messages; if it stops, `git am --abort` restores your branch untouched. To check applicability
without changing anything, apply onto a throw-away branch first. If your `main` has moved on and touches `README.md`, `Makefile`,
`CMakeLists.txt` or `.github/workflows/ci.yml`, expect to resolve conflicts in those four files only; every other path in the series is new.
Applying the series changes no existing AMDC-1 / AMDC-B / solid-archive file except `src/fast.cpp` (endian-neutral loads; byte-identical
output, see above).
