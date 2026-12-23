# Unit tests for clipboard-helper (Linux).
#
# Like the Windows helper's tests, we rebuild the small set of
# production sources we want to exercise as part of the test
# executable rather than depending on an OBJECT library. Most tests
# stay free of Qt6 transitive deps (pure POSIX, no display required);
# the echo_suppressor tests link Qt6::Core only — QMimeData + QPointer
# are pure QtCore state and need no QGuiApplication / display.

add_executable(clipboard_helper_tests
    main.cpp
    proto_wire_test.cpp
    backend_detector_test.cpp
    log_test.cpp
    dispatch_codec_test.cpp
    dispatch_test.cpp
    socket_server_test.cpp
    provide_wait_test.cpp
    parent_watchdog_test.cpp
    uri_list_format_test.cpp
    webp_decode_test.cpp
    echo_suppressor_test.cpp
    uri_list_parse_test.cpp
    dispatch_codec_files_test.cpp
    dispatch_files_test.cpp
    dispatch_image_test.cpp
    image_encode_test.cpp
    x11_manager_test.cpp
    x11_image_test.cpp
    x11_dispatch_integration_test.cpp
    ${CMAKE_SOURCE_DIR}/src/proto_wire.cpp
    ${CMAKE_SOURCE_DIR}/src/backend_detector.cpp
    ${CMAKE_SOURCE_DIR}/src/log.cpp
    ${CMAKE_SOURCE_DIR}/src/dispatch_codec.cpp
    ${CMAKE_SOURCE_DIR}/src/dispatch.cpp
    ${CMAKE_SOURCE_DIR}/src/socket_server.cpp
    ${CMAKE_SOURCE_DIR}/src/parent_watchdog.cpp
    ${CMAKE_SOURCE_DIR}/src/uri_list_format.cpp
    ${CMAKE_SOURCE_DIR}/src/webp_decode.cpp
    ${CMAKE_SOURCE_DIR}/src/image_encode.cpp
    ${CMAKE_SOURCE_DIR}/src/echo_suppressor.cpp
    ${CMAKE_SOURCE_DIR}/src/clipboard_manager_x11.cpp
)

target_include_directories(clipboard_helper_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_options(clipboard_helper_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
    -Wno-unused-parameter
    $<$<CONFIG:Release>:-O2>
    $<$<CONFIG:Debug>:-O0 -g>
)

target_link_libraries(clipboard_helper_tests PRIVATE
    PkgConfig::LIBWEBP
    Qt6::Core
    Qt6::Gui
    pthread
)

set_target_properties(clipboard_helper_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    OUTPUT_NAME clipboard_helper_tests
)

add_test(NAME clipboard_helper_tests
         COMMAND clipboard_helper_tests)

# Modest timeout: socket_server tests do up to ~2s per case for
# connect / EOF waits; the suite has ~10 such cases.
set_tests_properties(clipboard_helper_tests PROPERTIES TIMEOUT 60)
