# helper_bench — end-to-end benchmark, see README.md "Benchmark". Timings need
# a quiet machine, so ctest only runs it with --smoke: every scenario once,
# checking the contents that come back.

# Point this at another checkout's linux/src to build the same benchmark
# against older helper sources, for --baseline.
set(CH_BENCH_SOURCE_DIR "${CMAKE_SOURCE_DIR}/src" CACHE PATH
    "Helper sources compiled into helper_bench")

add_executable(helper_bench
    helper_bench.cpp
    ${CH_BENCH_SOURCE_DIR}/dispatch.cpp
    ${CH_BENCH_SOURCE_DIR}/dispatch_codec.cpp
    ${CH_BENCH_SOURCE_DIR}/image_encode.cpp
    ${CH_BENCH_SOURCE_DIR}/log.cpp
    ${CH_BENCH_SOURCE_DIR}/proto_wire.cpp
    ${CH_BENCH_SOURCE_DIR}/socket_server.cpp
    ${CH_BENCH_SOURCE_DIR}/uri_list_format.cpp
    ${CH_BENCH_SOURCE_DIR}/webp_decode.cpp
)

target_include_directories(helper_bench PRIVATE
    ${CH_BENCH_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tests   # wire_decode.h
)

target_compile_options(helper_bench PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
    -Wno-unused-parameter
    $<$<CONFIG:Release>:-O2>
    $<$<CONFIG:Debug>:-O0 -g>
)

target_link_libraries(helper_bench PRIVATE
    PkgConfig::LIBWEBP
    Qt6::Core
    Qt6::Gui
    pthread
)

set_target_properties(helper_bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME helper_end_to_end COMMAND helper_bench --smoke)
set_tests_properties(helper_end_to_end PROPERTIES TIMEOUT 120)
