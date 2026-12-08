include(GoogleTest)

file(COPY data DESTINATION ${CMAKE_CURRENT_BINARY_DIR})

add_compile_options(-fsanitize=address)
add_link_options(-fsanitize=address)

add_executable(frame_test frame_test.cc)
target_link_libraries(frame_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    gtest_main
)
target_link_libraries(frame_test PRIVATE frame)
gtest_discover_tests(frame_test)

add_executable(frame_reader_test frame_reader_test.cc)
target_link_libraries(frame_reader_test PRIVATE absl::status absl::status_matchers gtest_main)
target_link_libraries(frame_reader_test PRIVATE frame frame_reader)
gtest_discover_tests(frame_reader_test)

add_executable(frame_writer_test frame_writer_test.cc)
target_link_libraries(frame_writer_test
    PRIVATE
    absl::status
    absl::status_matchers
    gtest_main
)
target_link_libraries(frame_writer_test PRIVATE frame frame_writer)
gtest_discover_tests(frame_writer_test)

add_executable(frame_header_test frame_header_test.cc)
target_link_libraries(frame_header_test PRIVATE gtest_main wire_ingest)
gtest_discover_tests(frame_header_test)

add_executable(engine_service_impl_test engine_service_impl_test.cc)
target_link_libraries(engine_service_impl_test PRIVATE gmock gtest_main)
target_link_libraries(engine_service_impl_test PRIVATE engine_service_impl)
# A session that fails to stop hangs rather than fails; the timeout turns that
# into a test failure.
gtest_discover_tests(engine_service_impl_test PROPERTIES TIMEOUT 10)

add_executable(engine_session_test engine_session_test.cc)
target_link_libraries(engine_session_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    gmock
    gtest_main
)
target_link_libraries(engine_session_test PRIVATE engine_session)
gtest_discover_tests(engine_session_test PROPERTIES TIMEOUT 10)

add_executable(enhancement_pipeline_test enhancement_pipeline_test.cc)
target_link_libraries(enhancement_pipeline_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    avutil
    enhancement_pipeline
    frame
    frame_reader
    gmock
    gtest_main
)
gtest_discover_tests(enhancement_pipeline_test)

add_executable(engine_api_test engine_api_test.cc)
target_link_libraries(engine_api_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::str_format
    absl::strings
    engine_api
    frame
    frame_reader
    gRPC::grpc++
    gtest_main
    proto_grpc
    rt
    shm_buffer
)
gtest_discover_tests(engine_api_test)

add_subdirectory(interpolate)
add_subdirectory(upscale)

