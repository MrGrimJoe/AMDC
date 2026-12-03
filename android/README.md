# AMDT for Android (and any JVM)

`libamdt.so` = AMDT streaming format + optional zstd backend (codec 16, per-block transforms) + JNI glue, wrapped by a small
Java API in `com.amdt`:

```java
// compress while writing, decompress while reading (any InputStream/OutputStream, e.g. a network socket or a file)
try (OutputStream os = new AmdtOutputStream(socket.getOutputStream(), Amdt.DEFAULT_LEVEL)) { os.write(data); }
try (InputStream is = new AmdtInputStream(connection.getInputStream())) { is.read(buf); }   // throws AmdtException if damaged/truncated

byte[] z = Amdt.compress(bytes);            byte[] back = Amdt.decompress(z);          // one-shot
AmdtEncoder e = new AmdtEncoder(3, 18, 1, linkMbps, true);                             // push style; linkMbps > 0 = link-adaptive
AmdtDecoder d = new AmdtDecoder(); d.feed(chunk, 0, n); d.nextSeq();                   // resume point after an interrupted transfer
```

Always close encoders/decoders (they own native memory). Handles are not thread-safe; use one per stream.

## Build

* **Android Studio / Gradle** (NDK installed): in the module's `build.gradle`
  `android { externalNativeBuild { cmake { path "<repo>/android/CMakeLists.txt" } } }`, and add `<repo>/android/java` as a Java
  source dir. ABIs: arm64-v8a, armeabi-v7a, x86_64, x86 (all built by the `android-ndk` CI job). The CMake file links with
  16 KiB page alignment for newer Android versions.
* **Desktop JVM** (this is how the JNI layer is tested): `cmake -S android -B build/jni -DCMAKE_BUILD_TYPE=Release && cmake --build build/jni`,
  then `javac -d build/jcls android/java/com/amdt/*.java android/test/AmdtJniTest.java && java -Djava.library.path=build/jni -cp build/jcls AmdtJniTest`.
* `-DAMDT_ZSTD=OFF` builds without the zstd backend (and without any third-party code); `Amdt.hasZstd()` tells you at runtime.

## Status

Tested: the C API (pure C11), the JNI glue and Java API on a real JVM (46 checks: round trips, awkward chunking, damaged and
truncated input, limits, misuse, parallel handles), plus the same AMDT sources on ARM64 under emulation. **Not tested here:** an actual
NDK build and a run on an Android device or emulator; the `android-ndk` CI job is there to catch build problems.
