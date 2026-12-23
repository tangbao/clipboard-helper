# helper_bench — end-to-end benchmark, see README.md "Benchmark". Timings need
# a quiet machine, so ctest only runs it with --smoke: every scenario once,
# checking the contents that come out of the real helper executable.
add_executable(helper_bench
    helper_bench.cpp
    ${CMAKE_SOURCE_DIR}/src/clipboard_format.cpp
    ${CMAKE_SOURCE_DIR}/src/clipboard_ops.cpp
    ${CMAKE_SOURCE_DIR}/src/dispatch_codec.cpp
    ${CMAKE_SOURCE_DIR}/src/log.cpp
    ${CMAKE_SOURCE_DIR}/src/proto_wire.cpp
    ${CMAKE_SOURCE_DIR}/src/string_utils.cpp
    ${CMAKE_SOURCE_DIR}/src/wic_image.cpp
)

target_include_directories(helper_bench PRIVATE ${CMAKE_SOURCE_DIR}/src)

target_compile_definitions(helper_bench PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
)

target_compile_options(helper_bench PRIVATE
    /W4
    /WX
    /permissive-
    /utf-8
    /EHsc
    $<$<CONFIG:Release>:/O2>
    $<$<CONFIG:Debug>:/Od /Zi>
)

target_link_libraries(helper_bench PRIVATE
    ole32 oleaut32 user32 shell32 shlwapi uuid windowscodecs advapi32 winmm
)

set_target_properties(helper_bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME helper_end_to_end
         COMMAND helper_bench --smoke --helper $<TARGET_FILE:leviathan-clipboard-helper>)
set_tests_properties(helper_end_to_end PROPERTIES TIMEOUT 300)
