# Release-readiness audit: AMDT 0.2.0 candidate

*Scope:* the change set in `CHANGELOG.md` applied to `main` @ 92bd872. *Method:* everything below was executed, not read; each number
is taken from saved logs of the run described in section 3. *Auditor:* an AI assistant working in a Linux sandbox, so this is thorough
automated verification, **not** an independent human or third-party security audit; section 12 lists what it could not do.

## 1. Verdict

**Conditionally ready.** Every check that could be executed in this environment passes. Two things the audit was asked to obtain
could **not** be obtained here, and they are the release gates:

| Gate | Why it is open | How to close it |
|---|---|---|
| **G1. Windows (MSVC) CI result for this change set** | no way to push to your repository or run GitHub Actions from here; MSVC is not available; Wine crashes at startup in the sandbox | push the branch and open a pull request (or run the workflow by hand: it now has `workflow_dispatch`); the `windows` job builds with MSVC and runs `ctest` including the new `hostile`, `resume` and `amdt_capi` tests |
| **G2. Android NDK CI result** | the NDK is not downloadable from this sandbox (GitHub hosts no NDK binaries; the download host is blocked) | the new `android-ndk` job cross-builds `libamdt.so` for arm64-v8a, armeabi-v7a, x86_64 and x86 on a GitHub runner; a device or emulator run of the app side is still needed |

Everything else in this report is closed, with the findings in section 10. Recommended: do not tag 0.2.0 until G1 and G2 are green.

## 2. What was asked, and where it is answered

| Requested | Section | Status |
|---|---|---|
| Verify both supplied artifacts against the exact commits | 3 | done; **two defects found and fixed** |
| Reproduce the fresh-clone build and tests | 4 | done (19 steps, all pass) |
| Compare adaptive, raw, fixed zstd and AMDT under identical network conditions | 5 | done (6 conditions x 4 data types x 4 modes; loss is modelled) |
| Test slow, high-latency, lossy links | 5 | done, emulated (no kernel packet loss available) |
| Interrupted transfers | 6 | done (TCP cuts, every-byte-offset resume) |
| Malformed frames, resource limits | 7 | done; **one defect found and fixed** |
| Cross-version compatibility | 8 | done (89 live checks + 24 golden vectors) |
| Actual Windows and Android CI results | 9 | **real results exist for the base only; this change set not run (gates G1, G2)** |
| Document how another developer integrates AMDT | `INTEGRATION.md` | done; examples compiled and run in CI |

## 3. The two supplied artifacts

Supplied in the previous turn: `AMDC-amdt-v0.2.zip` and `amdt-v0.2-on-top-of-transfer-stream.patch`.

| Check | Result |
|---|---|
| zip: HEAD commit, working tree clean, `git fsck` | `d2d58db`, clean, no errors |
| patch applied (`git am`) to the commit it was made against | produces tree `1637d5e057fabb0b1020384e958243c5b48408e7`, **identical** to the zip's HEAD tree |
| patch applied to **your GitHub `main`** (92bd872) | **does not apply** (`.github/workflows/ci.yml`, `CMakeLists.txt` hunks fail): it was built on a branch (`transfer-stream`) that exists only in the zip you supplied, not on GitHub |
| zip contents | contained git-ignored `__pycache__` bytecode (not tracked, but shipped) |

**Defect A (high): the patch could not be applied to the repository it was meant for.** Fixed: the deliverable is now a series made
against `main` @ 92bd872 (8 patches); `git am --3way` onto a fresh clone of your GitHub `main` reproduces the final tree exactly (all three ways
of applying it were checked, see section 4). **Defect B (low): junk in the zip.** Fixed: the new zip is built with
`git archive`, so only tracked files are in it. Checksums of every delivered file are in `SHA256SUMS`.

## 4. Fresh-clone reproduction

A fresh clone of `https://github.com/MrGrimJoe/AMDC.git`, the series applied with `git am`, then the **Linux CI job replayed step by step**
(commands taken from `.github/workflows/ci.yml`) plus the new steps. Nothing was reused from earlier builds. Single vCPU, so the
sanitizer steps are slower than on GitHub's runners.

| # | Step | Result | Time |
|---|---|---|---|
| 1 | Linux CI: build fast-mode tools and tests | pass | 53s |
| 2 | Linux CI: unit tests (fast, capi, solid, stream) | pass | 18s |
| 3 | Linux CI: AMDT end-to-end | pass | 2s |
| 4 | Linux CI: AMDT ASan/UBSan | pass | 47s |
| 5 | Linux CI: AMDT TSan | pass | 12s |
| 6 | NEW: hostile input + resume (every offset) + compat vectors + interruption + examples | pass | 88s |
| 7 | NEW: JNI on desktop JVM + Java example | pass | 40s |
| 8 | NEW: make test-zstd (backend unit, C API, TCP e2e, HTTP) | pass | 27s |
| 9 | NEW: zstd ASan/UBSan | pass | 35s |
| 10 | NEW: zstd TSan | pass | 12s |
| 11 | Linux CI: amdcread end-to-end | pass | 21s |
| 12 | Linux CI: interop with pure-Python reference | pass | 9s |
| 13 | Linux CI: ASan+UBSan (fast codec) | pass | 99s |
| 14 | Linux CI: fuzz 90 s | pass | 95s |
| 15 | CMake build + ctest (the path the Windows job uses), Release | pass | 111s |
| 16 | ZSTD=0 build (no third-party code): stream, zstd(skip), hostile | pass | 31s |
| 17 | clang -Wall -Wextra -Wpedantic: 0 warnings in all AMDT sources and tests | pass | 5s |
| 18 | Compatibility matrix vs binaries built from older commits | pass | 2s |
| 19 | AMDT-over-HTTP end to end | pass | 1s |

Counts from those logs: fast codec **468304** checks in the unit step, AMDT streams **225319**, zstd backend **156424**, C API **2368**, JNI on
a real JVM **46**, hostile input **25790**, resume **999608**, CMake/ctest **9** tests (the path the Windows job uses). One extra
step, `make tsan` (the whole fast-codec suite under ThreadSanitizer, 468,351 checks), takes about six minutes on one core, longer than one
sandbox call allows; it passed on the series before this audit's commits (356 s, 0 failures) and was not repeated on the final tree
(the only later change to that code is an attribute that does not change behaviour).

**Changes after the replay, disclosed.** The replay ran on the tree produced by applying the code commits (tree `845f8c2bd70afedbadbe1412bf7f679b56367aaa`). Two
small cleanups followed, both in Python test scripts: (1) `git diff --check` found one trailing space in `tests/test_compat.py`, which `git am` reported as a whitespace warning;
(2) trying the source zip with only a subset of targets built made `tests/test_compat_vectors.py` die with a raw traceback instead of a clear message, so the four Python test scripts
(`test_compat_vectors.py`, `test_compat.py`, `test_interrupt.py`, `test_http.py`) now check for their binaries and say what to build. Each fix was folded into the commit that introduced
the file, and the series was rebuilt. `git diff 845f8c2 <delivered> --stat -- . ':!docs' ':!README.md' ':!CHANGELOG.md'` lists exactly those four files (11 lines added, 2 removed) and nothing
else: no source, build or CI file differs from what was replayed. All four scripts were re-run on the final tree with identical results (89 + 24 compatibility checks, HTTP checks, and the
interruption table in section 6). The delivered series applies with zero whitespace errors and zero `git am` warnings. How the delivered files were checked: `SHA256SUMS`; the mbox applied with
plain `git am`, with `git am --3way`, and as the nine separate patch files, each onto a fresh clone of your GitHub `main`, each producing the same tree and 9 commits; and the source zip
unpacked, hashed into a tree object, and built.

## 5. Raw vs AMDT vs fixed zstd vs link-adaptive, under identical emulated networks

`bench/net_matrix.py`: sender -> emulating proxy -> receiver, real TCP on loopback, same rate/RTT/loss process for every mode (same seed).
1 MB samples, one run per cell, one shared vCPU. **Rate** is a token bucket, **RTT** is half-delay in each direction, **loss** is a
*model*, not kernel loss (this sandbox has no `netem`): each 1460-byte segment is lost independently; a loss costs a retransmission and
stalls in-order delivery for one RTT (90%) or a timeout (10%). Congestion-window collapse, slow start and reordering are not modelled, so
loss rows are indicative. Full output: `bench/results_transfer/network_conditions.txt`.

**100 Mb/s 10ms 0%**

| file | raw | AMDT built-in codecs | zstd-3 fixed | link-adaptive | wire (raw -> adaptive) |
|---|---|---|---|---|---|
| records.bin | 0.13 s | 0.10 s | 0.07 s | 0.08 s | 1.00 -> 0.07 MB |
| source_py.txt | 0.12 s | 0.08 s | 0.07 s | 0.07 s | 1.00 -> 0.24 MB |
| exe_bin | 0.12 s | 0.10 s | 0.09 s | 0.09 s | 1.00 -> 0.44 MB |
| random.bin | 0.12 s | 0.13 s | 0.13 s | 0.13 s | 1.00 -> 1.00 MB |

**10 Mb/s 20ms 0%**

| file | raw | AMDT built-in codecs | zstd-3 fixed | link-adaptive | wire (raw -> adaptive) |
|---|---|---|---|---|---|
| records.bin | 0.82 s | 0.47 s | 0.08 s | 0.08 s | 1.00 -> 0.07 MB |
| source_py.txt | 0.82 s | 0.33 s | 0.23 s | 0.22 s | 1.00 -> 0.24 MB |
| exe_bin | 0.82 s | 0.49 s | 0.38 s | 0.38 s | 1.00 -> 0.44 MB |
| random.bin | 0.82 s | 0.83 s | 0.83 s | 0.83 s | 1.00 -> 1.00 MB |

**10 Mb/s 200ms 0%**

| file | raw | AMDT built-in codecs | zstd-3 fixed | link-adaptive | wire (raw -> adaptive) |
|---|---|---|---|---|---|
| records.bin | 0.91 s | 0.65 s | 0.26 s | 0.27 s | 1.00 -> 0.07 MB |
| source_py.txt | 0.90 s | 0.51 s | 0.41 s | 0.40 s | 1.00 -> 0.24 MB |
| exe_bin | 0.90 s | 0.67 s | 0.56 s | 0.56 s | 1.00 -> 0.44 MB |
| random.bin | 0.91 s | 1.01 s | 1.01 s | 1.01 s | 1.00 -> 1.00 MB |

**10 Mb/s 100ms 2%**

| file | raw | AMDT built-in codecs | zstd-3 fixed | link-adaptive | wire (raw -> adaptive) |
|---|---|---|---|---|---|
| records.bin | 2.67 s | 1.16 s | 0.37 s | 0.36 s | 1.00 -> 0.07 MB |
| source_py.txt | 2.67 s | 0.92 s | 0.82 s | 0.81 s | 1.00 -> 0.24 MB |
| exe_bin | 2.68 s | 1.18 s | 0.96 s | 0.96 s | 1.00 -> 0.44 MB |
| random.bin | 2.67 s | 2.72 s | 2.73 s | 2.73 s | 1.00 -> 1.00 MB |

**1 Mb/s 300ms 3%**

| file | raw | AMDT built-in codecs | zstd-3 fixed | link-adaptive | wire (raw -> adaptive) |
|---|---|---|---|---|---|
| records.bin | 15.30 s | 7.55 s | 1.79 s | 1.47 s | 1.00 -> 0.07 MB |
| source_py.txt | 15.30 s | 5.84 s | 4.16 s | 4.12 s | 1.00 -> 0.24 MB |
| exe_bin | 15.30 s | 8.06 s | 6.29 s | 6.28 s | 1.00 -> 0.44 MB |
| random.bin | 15.30 s | 15.45 s | 15.46 s | 15.46 s | 1.00 -> 1.00 MB |

**50 Mb/s 40ms 0.5%**

| file | raw | AMDT built-in codecs | zstd-3 fixed | link-adaptive | wire (raw -> adaptive) |
|---|---|---|---|---|---|
| records.bin | 0.51 s | 0.22 s | 0.10 s | 0.10 s | 1.00 -> 0.07 MB |
| source_py.txt | 0.51 s | 0.15 s | 0.13 s | 0.13 s | 1.00 -> 0.24 MB |
| exe_bin | 0.51 s | 0.22 s | 0.16 s | 0.16 s | 1.00 -> 0.44 MB |
| random.bin | 0.51 s | 0.53 s | 0.53 s | 0.53 s | 1.00 -> 1.00 MB |

**What it shows**

* On any data that compresses, every AMDT mode beats raw at every condition tested, from 100 Mbit/s with 10 ms RTT down to 1 Mbit/s with
  300 ms RTT and 3% loss. The gain is largest where bytes are most expensive: on the slowest, lossiest link the structured file goes from
  15.3 s raw to about 1.5 s adaptive, because fewer bytes also means fewer lost segments.
* **Link-adaptive is never worse than fixed zstd-3 by more than noise, and is sometimes better** (it was 0.3 s faster on the slow link).
  It matters most when the link is faster than the codec; in these conditions zstd-3 is already the right choice, so the two are close.
* **Incompressible data costs almost nothing:** random data takes the same time as raw plus the handshake. The handshake is the only
  overhead and it is **half an RTT** (the sender waits for the receiver's Hello): 10 Mb/s 200ms 0%: +0.10 s, 10 Mb/s 100ms 2%: +0.06 s, 1 Mb/s 300ms 3%: +0.16 s. Raw mode
  skips the handshake. For tiny transfers on high-latency links, negotiate in-band (HTTP headers) as described in `INTEGRATION.md`.
* Limits: 1 MB samples (short transfers favour fixed costs), a single run per cell, no rates above 100 Mbit/s here (the model proxy is
  Python); earlier real throttled-link runs up to 400 Mbit/s are in `bench/results_transfer/real_link_throttled.txt`.

## 6. Interrupted transfers

**TCP level** (`tests/test_interrupt.py`): the connection is cut after N bytes at 20 positions (header, first frames, 1%, 5%, 10%, 25%, 50%,
75%, 90%, 99%, the last bytes), each as a graceful close and as a hard reset (RST), for a raw transfer, AMDT with the built-in codecs, and AMDT with zstd.

| Mode | cases | output is a correct prefix | receiver exits non-zero | **short file silently accepted** | resume point reported |
|---|---|---|---|---|---|
| AMDT zstd | 40 | 40 | 40 | 0 | 38 |
| AMDT built-in | 40 | 40 | 40 | 0 | 38 |
| raw TCP | 40 | 40 | 0 | 38 | 0 |

AMDT never accepts a cut stream and never leaves wrong bytes; raw TCP accepted a truncated file as a success in 38 of 40 cases (the
others died before the first byte arrived). The two AMDT cases without a printed resume point are the cut at byte 0, where no frame
exists yet.

**Library level** (`tests/test_resume.cpp`): 16 stream configurations (built-in codecs and zstd, four data kinds, a short and an exact-multiple
final block) were cut at **every byte offset** (166,732 cut points), resumed with the recipe in `INTEGRATION.md` section 9, and required
to reassemble byte-identically: 999608 checks, 0 failed. This pinned down a corner that the recipe had to handle: if the last delivered
block was a *short final block*, resuming from `next_seq` is wrong (the end frame's total would not match), so the recipe resumes from the last
**aligned** boundary at or below `bytes_out`.

What AMDT does **not** do: the `amdct` command line has no resume option (it prints the resume point and stops), and `amdct serve` has no idle
timeout, so a peer that disappears without closing the connection leaves it waiting. Both are documented; timeouts belong to the application.

## 7. Malformed frames and resource limits

The pre-existing suites flip bits and truncate, which the frame checksum catches. `tests/test_hostile.cpp` (25790 checks) builds frames **with valid
checksums**, so the deeper validation is exercised: block length lies (0, over the block size, RAW length mismatch), unknown codec/frame type, FILL
shape, undecodable and wrong-size LZ4 payloads, wrong total or block count in the end frame, end frame with a codec or length, sequence gaps,
duplicates and late retransmissions, a block after a short block, data after the end frame, two end frames, header total mismatches, the exact
`max_total` boundary, wrong stream id and offset on resume, a throwing output callback, zstd payload lies (bad transform count, unknown transform,
invalid parameter, truncated frame, wrong content size), absurd length claims (up to 4 GiB) that must allocate nothing, byte-at-a-time feeding, 20,000
small frames, and a structured fuzzer that mutates one header field at a time and **re-signs** the frame (24000 mutations: 22287 rejected, 1713 finished
identical, 0 left incomplete). Invariants checked on every case: only `StreamError` is thrown, delivered bytes are always a prefix of the truth, and
a stream reported finished equals the original.

**Decompression bomb.** A *valid, correctly signed* stream of 200,758 bytes whose frames are real zstd frames of zeros claims 1024 MiB of output
(5,348:1). With `max_total` = 16 MiB it is refused after 16 MiB in 0.003 s. Without a limit it decodes at 5537 MB/s with **no memory growth**
(decoder memory is bounded by the block size, not the claimed output). **Codec 16 has no expansion-ratio guard** (the LZ4-format codec rejects more than 255:1), because
legitimate zero-heavy blocks exceed any fixed ratio; the safeguard is `max_total`, whose default is **1 TiB**. Setting it is therefore a mandatory
integrator step (`INTEGRATION.md` section 12).

**Defect C (medium-low): a failed decoder kept working.** After `feed()` threw, a later `feed()` could deliver more (still verified) blocks and even
report `finished()`, hiding the earlier failure. Fixed: failure is now sticky and later calls throw and deliver nothing. (The C API was already sticky.)

## 8. Cross-version compatibility

`tests/test_compat.py` against binaries built from the original `main` (no AMDT) and the first AMDT release: **89 checks, 0 failed**. Old and new encoders produce
**byte-identical** AMDT streams and AMDC-F containers; each decodes the other's output; a codec-16 stream is rejected cleanly by the old decoder with only correct bytes written; TCP
negotiation between mixed versions falls back correctly in both directions. 24 golden files produced by the old builds are committed (`tests/vectors/v0.1`) and decoded by the current
build in CI. Details and the policy for future releases: `COMPATIBILITY.md`.

## 9. Platforms and CI

**Executed here**

| Platform | How | Result |
|---|---|---|
| x86-64 Linux, gcc 13, 1 vCPU | native | the whole replay in section 4 |
| ARM64 (aarch64) | static build, run under qemu-user | zstd backend 156,139 checks; hostile 25,790; resume (every 11th offset) 90,962; AMDT stream suite in `--quick` mode (385) on the final sources (the full 225,319-check run passed on the sources before the last small changes but did not finish inside one call on the final ones) |
| 32-bit ARM (armhf), the Android armeabi-v7a class, which stresses 32-bit `size_t` | static build, qemu-user | AMDT streams 225,319; zstd backend 156,139; hostile 25,790 |
| s390x, **big-endian** | static build, qemu-user | AMDT streams 225,319; zstd backend 156,139; hostile 25,790; resume (every 11th offset) 90,962; fast codec 470,942 (on the sources before the attribute-only change) |
| Cross-architecture identity | `amdct enc` on x86-64, ARM64, s390x, same input | **byte-identical** output (stream id masked) in zstd, LZ4 level 1 and level 2 modes |
| JVM (OpenJDK 21) | JNI layer tested on a desktop JVM | 46 checks pass |
| clang 18 `-Wall -Wextra -Wpedantic` | all AMDT sources and tests | 0 warnings (the check found two real warnings in the endian helpers on little-endian hosts; fixed) |
| gcc `-Wall -Wextra` | every build above | 0 warnings |
| Windows x64 | **compiled only** with MinGW-w64 (all 6 test/tool binaries, 0 warnings) | not run: Wine crashes at startup in this sandbox |

**Real CI results.** Your repository's own history: 5 runs of workflow `ci` on `main`, all `success`; the newest, on 92bd872 (the base of this change set), took 5 m 40 s
on `ubuntu-latest` and 1 m 06 s on `windows-latest` (MSVC), both passing. **No CI result exists for this change set**, because nothing can be pushed from here (gates G1, G2). To get
them: push the branch and open a pull request, or run the workflow manually from the Actions tab. The CI now also builds the JNI library for four Android ABIs, runs the AMDT sanitizer jobs,
the hostile, resume, interruption, compatibility and example tests, and registers `hostile`, `resume` and `amdt_capi` with `ctest` so the Windows job runs them.

**Where the first red CI is most likely** (so a failure is not a surprise): MSVC on the new C/C++ (the code compiles warning-free on gcc and clang and uses only standard C++17, but MSVC was
not available); the zstd C sources under MSVC (built with `ZSTD_DISABLE_ASM`); and NDK-specific link flags in `android/CMakeLists.txt` (written to the NDK documentation, never built).

## 10. Findings log

| ID | Severity | Finding | Status |
|---|---|---|---|
| A | high | previous patch applied only to a branch that exists only in the supplied zip, not to your GitHub `main` | **fixed**: series against `main`, `git am` verified |
| B | low | zip contained untracked `__pycache__` files | **fixed**: `git archive` |
| C | medium-low | decoder kept accepting input after an error, and could report `finished()` | **fixed**: sticky failure |
| D | medium | AMDC-F used native-endian loads (hash, LZ4 decoder, bit reader, word delta): streams unreadable across endianness | **fixed** (earlier), re-verified on s390x |
| E | medium | `amdct send --plain` never read the receiver's Hello; closing with unread data sent an RST that could truncate a slow transfer | **fixed** (earlier) |
| F | medium | link-adaptive controller compared the raw rate with the link, over-compressing and idling the link (4.5 s instead of 1.1 s) | **fixed** (earlier); validated here under six conditions |
| G | low | two `-Wunused-function` warnings under clang in the endian helpers | **fixed** |
| H | info | the AMDT handshake costs half an RTT before data flows | documented; avoid with in-band negotiation |
| I | info | the `amdct` CLI does not resume; `amdct serve` has no idle timeout | documented; library resume is tested at every offset |
| J | info | default `max_total` is 1 TiB and codec 16 has no ratio guard | documented as a mandatory integrator setting |
| K | info | raw TCP silently accepts truncated transfers; AMDT never does | measured, section 6 |
| L | open | no Windows (MSVC) or Android (NDK) CI result for this change set | **gates G1, G2** |

## 11. Release checklist for the maintainer

1. Apply the series (`CHANGELOG.md`, "How to apply") and push a branch; open a pull request or start the workflow manually.
2. Confirm green: `linux`, `windows`, and all four `android-ndk` matrix entries. Fix anything MSVC or the NDK reports (section 9 lists the likely places).
3. Run the app side on an Android device or emulator using `android/README.md`.
4. Decide whether the `amdct` reference tool should gain an idle timeout before it is recommended for anything beyond testing.
5. Tag 0.2.0 only after steps 2 and 3; keep `tests/vectors/v0.1` forever and add a directory for each later format change (`COMPATIBILITY.md` section 4).

## 12. What this audit did not do

* No Windows MSVC build, no Android NDK build, no device or emulator run, no GitHub Actions run of this change set.
* No kernel-level packet loss (no `netem`); loss is a model. No real WAN, no rates above 400 Mbit/s, no multi-host test: sender, proxy and receiver shared one vCPU.
* Timings vary by about +/-30% on this shared VM; the shape of the results, not the third digit, is the evidence.
* ARM64/ARM32/s390x were emulated (qemu-user), not real hardware, and a few suites ran in their `--quick` mode where noted. `make tsan` was not repeated on the final tree.
* amdc1, amdcb and the solid-archive formats were not audited for endianness or for the new tests' concerns; only AMDC-F and AMDT were.
* Security review is limited to the fuzzing, hostile-input and sanitizer evidence above. It is not a cryptographic or independent security audit; AMDT is explicitly not an authentication or confidentiality layer.

## 13. Reproducing this audit

```
git clone https://github.com/MrGrimJoe/AMDC.git && cd AMDC && git checkout 92bd872 && git checkout -b amdt-0.2
git am --3way /path/to/patches/*.patch
# the Linux CI steps, in order:
make build/amdcf build/test_fast build/test_capi build/test_solid build/bench_pool build/amdct build/test_stream
./build/test_fast && ./build/test_capi && ./build/test_solid && ./build/test_stream
sh tests/test_amdct.sh build && make sanitize-stream tsan-stream
make test-hostile test-resume examples test-zstd sanitize-zstd tsan-zstd
python3 tests/test_compat_vectors.py build && python3 tests/test_interrupt.py build && python3 tests/test_http.py build
make test-reader crosscheck-fast sanitize-fast fuzz FUZZ_SECONDS=90
cmake -S . -B build/cm -DCMAKE_BUILD_TYPE=Release && cmake --build build/cm -j && ctest --test-dir build/cm -C Release --output-on-failure
cmake -S android -B build/jni -DCMAKE_BUILD_TYPE=Release && cmake --build build/jni -j     # then the javac/java lines in ci.yml
make ZSTD=0 build/test_stream build/test_zstd build/test_hostile                            # no third-party code
python3 bench/net_matrix.py --cond 10:100:2 FILE...                                         # network conditions
python3 tests/test_compat.py build --old-amdt OLD_AMDT_BUILD --old-main OLD_MAIN_BUILD      # needs builds of older commits
```
