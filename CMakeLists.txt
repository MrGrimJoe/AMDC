cmake_minimum_required(VERSION 3.14)
project(amdc LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
find_package(Threads REQUIRED)

add_library(amdcf STATIC src/fast.cpp src/amdcf_c.cpp)                       # fast-decode codec: link this into your own program
target_include_directories(amdcf PUBLIC src)
target_link_libraries(amdcf PUBLIC Threads::Threads)

# Optional zstd backend for AMDT (codec 16, per-block transforms). OFF removes all third-party code from the build.
option(AMDT_ZSTD "Build the optional zstd backend (vendored third_party/zstd, BSD)" ON)
add_library(amdcstream STATIC src/stream.cpp src/zbackend.cpp src/amdt_c.cpp)  # AMDT streaming transfer format on top of amdcf
target_include_directories(amdcstream PUBLIC src)
target_link_libraries(amdcstream PUBLIC amdcf)
if(AMDT_ZSTD)
  file(GLOB ZSTD_SRC third_party/zstd/lib/common/*.c third_party/zstd/lib/compress/*.c third_party/zstd/lib/decompress/*.c)
  add_library(amdt_zstd STATIC ${ZSTD_SRC})
  target_include_directories(amdt_zstd PUBLIC third_party/zstd/lib)
  target_compile_definitions(amdt_zstd PRIVATE ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0)
  target_sources(amdcstream PRIVATE src/zxf.cpp)
  target_compile_definitions(amdcstream PUBLIC AMDT_HAVE_ZSTD)
  target_link_libraries(amdcstream PUBLIC amdt_zstd)
endif()

add_library(amdcs STATIC src/solid.cpp)                       # optional solid multi-file mode on top of amdcf
target_include_directories(amdcs PUBLIC src)
target_link_libraries(amdcs PUBLIC amdcf)

add_library(amdc1lib STATIC src/cm.cpp src/transforms.cpp src/container.cpp)   # max-ratio context-mixing codec
target_include_directories(amdc1lib PUBLIC src)
target_link_libraries(amdc1lib PUBLIC Threads::Threads)

add_executable(amdcf_cli src/amdcf_main.cpp)
target_link_libraries(amdcf_cli amdcf)
set_target_properties(amdcf_cli PROPERTIES OUTPUT_NAME amdcf)

add_executable(amdc1_cli src/main.cpp)
target_link_libraries(amdc1_cli amdc1lib)
set_target_properties(amdc1_cli PROPERTIES OUTPUT_NAME amdc1)

add_executable(amdcs_cli src/solid_main.cpp)
target_link_libraries(amdcs_cli amdcs)
set_target_properties(amdcs_cli PROPERTIES OUTPUT_NAME amdcs)

add_library(amdcb_lib STATIC src/bwt.cpp src/bwtcodec.cpp)     # BWT codec
target_include_directories(amdcb_lib PUBLIC src)
target_link_libraries(amdcb_lib PUBLIC Threads::Threads)

add_executable(amdcread src/amdcread.cpp)                      # reader for AMDC / AMDF / AMDB / AMDS files
target_link_libraries(amdcread amdcs amdc1lib amdcb_lib)

add_executable(amdct src/amdct_main.cpp)                       # reference sender/receiver for AMDT (TCP part is POSIX only)
target_link_libraries(amdct amdcstream)

enable_testing()
add_executable(test_capi tests/test_capi.c)                    # the C header compiled as C
target_link_libraries(test_capi amdcf)
add_test(NAME capi COMMAND test_capi)
add_executable(test_solid tests/test_solid.cpp)
target_link_libraries(test_solid amdcs)
add_test(NAME solid COMMAND test_solid)
add_executable(test_fast tests/test_fast.cpp)
target_link_libraries(test_fast amdcf)
add_executable(test_amdc1 tests/test_amdc1.cpp)
target_link_libraries(test_amdc1 amdc1lib)
add_test(NAME fast COMMAND test_fast)
add_test(NAME cm COMMAND test_amdc1)
add_executable(test_stream tests/test_stream.cpp)
target_link_libraries(test_stream amdcstream)
add_test(NAME stream COMMAND test_stream)
add_executable(test_zstd tests/test_zstd.cpp)
target_link_libraries(test_zstd amdcstream)
add_test(NAME zstd_backend COMMAND test_zstd)
add_executable(test_hostile tests/test_hostile.cpp)
target_link_libraries(test_hostile amdcstream)
add_test(NAME hostile COMMAND test_hostile)
add_executable(test_resume tests/test_resume.cpp)
target_link_libraries(test_resume amdcstream)
add_test(NAME resume COMMAND test_resume --quick)    # the full every-byte-offset run is `make test-resume`
add_executable(test_amdt_capi tests/test_amdt_capi.c)
target_link_libraries(test_amdt_capi amdcstream)
add_test(NAME amdt_capi COMMAND test_amdt_capi)
