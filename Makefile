CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O3 -Wall -Wextra -pthread
CM_SRC   := src/cm.cpp src/transforms.cpp src/container.cpp
FAST_SRC := src/fast.cpp
CAPI_SRC := src/fast.cpp src/amdcf_c.cpp
BWT_SRC  := src/bwt.cpp src/bwtcodec.cpp

all: build/amdc1 build/amdcf build/amdcb build/test_amdc1 build/test_fast build/test_bwt build/amdcs build/test_solid build/test_capi build/amdct build/test_stream

build:
	mkdir -p build

build/amdc1: $(CM_SRC) src/main.cpp src/amdc1.hpp src/transforms.hpp | build
	$(CXX) $(CXXFLAGS) $(CM_SRC) src/main.cpp -o $@

build/amdcf: $(FAST_SRC) src/amdcf_main.cpp src/fast.hpp src/pagecache.hpp | build
	$(CXX) $(CXXFLAGS) $(FAST_SRC) src/amdcf_main.cpp -o $@

build/amdcs: $(FAST_SRC) src/solid.cpp src/solid_main.cpp src/solid.hpp src/fast.hpp | build
	$(CXX) $(CXXFLAGS) $(FAST_SRC) src/solid.cpp src/solid_main.cpp -o $@

build/test_solid: $(FAST_SRC) src/solid.cpp tests/test_solid.cpp src/solid.hpp src/fast.hpp | build
	$(CXX) $(CXXFLAGS) $(FAST_SRC) src/solid.cpp tests/test_solid.cpp -o $@

build/decode_bench: $(FAST_SRC) bench/decode_bench.cpp src/fast.hpp | build
	$(CXX) $(CXXFLAGS) $(FAST_SRC) bench/decode_bench.cpp -o $@

build/amdcb: $(BWT_SRC) src/amdcb_main.cpp src/bwt.hpp src/bwtcodec.hpp | build
	$(CXX) $(CXXFLAGS) $(BWT_SRC) src/amdcb_main.cpp -o $@

build/test_bwt: $(BWT_SRC) tests/test_bwt.cpp src/bwt.hpp src/bwtcodec.hpp | build
	$(CXX) $(CXXFLAGS) $(BWT_SRC) tests/test_bwt.cpp -o $@

build/test_amdc1: $(CM_SRC) tests/test_amdc1.cpp src/amdc1.hpp src/transforms.hpp | build
	$(CXX) $(CXXFLAGS) $(CM_SRC) tests/test_amdc1.cpp -o $@

build/test_fast: $(FAST_SRC) tests/test_fast.cpp src/fast.hpp src/pagecache.hpp | build
	$(CXX) $(CXXFLAGS) $(FAST_SRC) tests/test_fast.cpp -o $@

READ_SRC := src/cm.cpp src/transforms.cpp src/container.cpp src/bwt.cpp src/bwtcodec.cpp src/fast.cpp src/solid.cpp
build/amdcread: $(READ_SRC) src/amdcread.cpp | build
	$(CXX) $(CXXFLAGS) $(READ_SRC) src/amdcread.cpp -o $@

# end-to-end: archives from the real compressors, read back with amdcread (any file name, damaged input, output cap)
test-reader: build/amdcread build/amdc1 build/amdcf build/amdcb build/amdcs
	sh tests/test_amdcread.sh build

build/test_capi: $(CAPI_SRC) tests/test_capi.c src/amdcf.h src/fast.hpp | build
	$(CC) -std=c11 -Wall -Wextra -c tests/test_capi.c -o build/test_capi.o
	$(CXX) $(CXXFLAGS) $(CAPI_SRC) build/test_capi.o -o $@

build/bench_pool: $(FAST_SRC) bench/bench_pool.cpp src/fast.hpp | build
	$(CXX) $(CXXFLAGS) -march=native $(FAST_SRC) bench/bench_pool.cpp -o $@

build/bench_matchcopy: $(FAST_SRC) bench/matchcopy_bench.cpp src/fast.hpp | build
	$(CXX) $(CXXFLAGS) $(FAST_SRC) bench/matchcopy_bench.cpp -o $@

# Synthetic decoder microbenchmark (hot-cache best case, not real-data throughput)
bench-fast: build/bench_matchcopy
	./build/bench_matchcopy 4096


# AMDT streaming transfer format (src/stream.*) + reference tool and tests
# Optional zstd backend (codec 16). ZSTD=0 builds without it (no third-party code at all).
ZSTD ?= 1
ZSTD_LIB := third_party/zstd/lib
ZSTD_CSRC := $(wildcard $(ZSTD_LIB)/common/*.c $(ZSTD_LIB)/compress/*.c $(ZSTD_LIB)/decompress/*.c)
ifeq ($(ZSTD),1)
ZSTD_OBJ := $(patsubst $(ZSTD_LIB)/%.c,build/zstd/%.o,$(ZSTD_CSRC))
STREAM_DEFS := -DAMDT_HAVE_ZSTD -I$(ZSTD_LIB) -I$(ZSTD_LIB)/common
STREAM_EXTRA := src/zxf.cpp $(ZSTD_OBJ)
else
ZSTD_OBJ :=
STREAM_DEFS :=
STREAM_EXTRA :=
endif
build/zstd/%.o: $(ZSTD_LIB)/%.c | build
	@mkdir -p $(dir $@)
	$(CC) -O2 -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -I$(ZSTD_LIB) -c $< -o $@

STREAM_SRC := src/fast.cpp src/stream.cpp src/zbackend.cpp src/amdt_c.cpp $(STREAM_EXTRA)
build/amdct: $(STREAM_SRC) src/amdct_main.cpp src/stream.hpp src/fast.hpp src/zbackend.hpp | build
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) src/amdct_main.cpp -o $@

build/test_stream: $(STREAM_SRC) tests/test_stream.cpp src/stream.hpp src/fast.hpp src/zbackend.hpp | build
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_stream.cpp -o $@

build/test_zstd: $(STREAM_SRC) tests/test_zstd.cpp src/stream.hpp src/zbackend.hpp | build
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_zstd.cpp -o $@

# Integration examples (compiled and run in CI so the documentation cannot rot)
build/amdt_cpp_example: examples/amdt_cpp_example.cpp $(STREAM_SRC) src/stream.hpp | build
	$(CXX) $(CXXFLAGS) -Isrc $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) examples/amdt_cpp_example.cpp -o $@
build/amdt_c_example: examples/amdt_c_example.c $(STREAM_SRC) src/amdt_c.h | build
	$(CC) -std=c11 -Wall -Wextra -Isrc -c examples/amdt_c_example.c -o build/amdt_c_example.o
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) build/amdt_c_example.o -o $@

examples: build/amdt_cpp_example build/amdt_c_example
	./build/amdt_cpp_example
	./build/amdt_c_example examples/amdt_c_example.c

# Interrupted transfers: cut at every byte offset, resume, reassemble
build/test_resume: tests/test_resume.cpp $(STREAM_SRC) src/stream.hpp | build
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_resume.cpp -o $@

test-resume: build/test_resume
	./build/test_resume

# Hostile-input tests: frames with valid checksums, valid zstd decompression bomb, memory bounds, structured fuzzer
build/test_hostile: tests/test_hostile.cpp $(STREAM_SRC) src/stream.hpp | build
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_hostile.cpp -o $@

test-hostile: build/test_hostile
	./build/test_hostile

# AMDT C API (pure C11 test; also what the Android/JNI layer wraps)
build/test_amdt_capi: tests/test_amdt_capi.c $(STREAM_SRC) src/amdt_c.h | build
	$(CC) -std=c11 -Wall -Wextra -c tests/test_amdt_capi.c -o build/test_amdt_capi.o
	$(CXX) $(CXXFLAGS) $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) build/test_amdt_capi.o -o $@

test-zstd: build/test_zstd build/amdct build/test_amdt_capi
	./build/test_zstd
	./build/test_amdt_capi
	sh tests/test_amdct_zstd.sh build
	python3 tests/test_http.py build

tsan-zstd: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=thread -pthread $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_zstd.cpp -o build/test_zstd_tsan
	./build/test_zstd_tsan --quick

sanitize-zstd: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_zstd.cpp -o build/test_zstd_san
	./build/test_zstd_san

test-stream: build/test_stream build/amdct
	./build/test_stream
	sh tests/test_amdct.sh build

sanitize-stream: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_stream.cpp -o build/test_stream_san
	./build/test_stream_san

tsan-stream: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=thread -pthread $(STREAM_DEFS) $(filter %.cpp,$(STREAM_SRC)) $(ZSTD_OBJ) tests/test_stream.cpp -o build/test_stream_tsan
	./build/test_stream_tsan --quick

# AMDC-F C++ <-> pure-Python reference interoperability
crosscheck-fast: build/amdcf
	python3 tests/crosscheck_fast.py

test: all
	./build/test_amdc1
	./build/test_fast
	./build/test_capi
	./build/test_solid
	./build/test_bwt
	./build/test_stream
	$(MAKE) test-zstd
	sh tests/test_amdct.sh build
	sh tests/crosscheck.sh
	python3 tests/crosscheck_fast.py

# Memory-safety run of the fast codec (decoder fuzz included)
sanitize: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(FAST_SRC) tests/test_fast.cpp -o build/test_fast_san
	./build/test_fast_san
	$(CC) -std=c11 -Wall -Wextra -c tests/test_capi.c -o build/test_capi_san.o
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(CAPI_SRC) build/test_capi_san.o -o build/test_capi_san
	./build/test_capi_san
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(FAST_SRC) src/solid.cpp tests/test_solid.cpp -o build/test_solid_san
	./build/test_solid_san
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(BWT_SRC) tests/test_bwt.cpp -o build/test_bwt_san
	./build/test_bwt_san

# Same as `sanitize` but only the fast codec + C interface (what CI runs; the full target also builds the slow codecs)
sanitize-fast: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(FAST_SRC) tests/test_fast.cpp -o build/test_fast_san
	./build/test_fast_san
	$(CC) -std=c11 -Wall -Wextra -c tests/test_capi.c -o build/test_capi_san.o
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(CAPI_SRC) build/test_capi_san.o -o build/test_capi_san
	./build/test_capi_san

# Random + mutated inputs through the page/block decoders and a compress/decompress round trip, under ASan/UBSan.
# (tests/fuzz_pages.cpp is also a libFuzzer target: clang++ -fsanitize=fuzzer,address,undefined ...)
FUZZ_SECONDS ?= 30
fuzz: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread $(FAST_SRC) tests/fuzz_pages.cpp tests/fuzz_driver.cpp -o build/fuzz_driver
	./build/fuzz_driver $(FUZZ_SECONDS)

# Data-race check of the page cache (concurrent put/get/erase test)
tsan: | build
	$(CXX) -std=c++17 -O1 -g -fsanitize=thread -pthread $(FAST_SRC) tests/test_fast.cpp -o build/test_fast_tsan
	./build/test_fast_tsan

# Windows x64 executables via MinGW-w64 (apt install g++-mingw-w64-x86-64-posix); static, no DLLs needed
windows: | build
	x86_64-w64-mingw32-g++ -std=c++17 -O3 -Wall -Wextra -static -pthread $(FAST_SRC) src/amdcf_main.cpp -o build/amdcf.exe
	x86_64-w64-mingw32-g++ -std=c++17 -O3 -Wall -Wextra -static -pthread $(CM_SRC) src/main.cpp -o build/amdc1.exe
	x86_64-w64-mingw32-g++ -std=c++17 -O3 -Wall -Wextra -static -pthread $(BWT_SRC) src/amdcb_main.cpp -o build/amdcb.exe
	x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -static -pthread $(FAST_SRC) tests/test_fast.cpp -o build/test_fast.exe

clean:
	rm -rf build

.PHONY: all test examples test-resume test-hostile test-zstd sanitize-zstd tsan-zstd test-stream sanitize-stream tsan-stream crosscheck-fast sanitize tsan bench-fast windows clean
