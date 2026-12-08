add_executable(chunk_buffer_test chunk_buffer_test.cc)
target_link_libraries(chunk_buffer_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    avutil
    chunk_buffer
    frame
    GTest::gmock
    GTest::gtest_main
)
gtest_discover_tests(chunk_buffer_test)

add_executable(shm_buffer_test shm_buffer_test.cc)
target_link_libraries(shm_buffer_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    absl::str_format
    GTest::gmock
    GTest::gtest_main
    rt
    shm_buffer
)
gtest_discover_tests(shm_buffer_test)

add_executable(shm_frame_packer_test shm_frame_packer_test.cc)
target_link_libraries(shm_frame_packer_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    absl::str_format
    avutil
    frame
    GTest::gmock
    GTest::gtest_main
    rt
    shm_buffer
    shm_frame_packer
)
gtest_discover_tests(shm_frame_packer_test)

add_executable(ldf_vfi_client_test ldf_vfi_client_test.cc)
target_link_libraries(ldf_vfi_client_test
    PRIVATE
    absl::status
    absl::status_matchers
    absl::statusor
    absl::str_format
    absl::strings
    avutil
    frame
    gRPC::grpc++
    GTest::gmock
    GTest::gtest_main
    ldf_vfi_client
    ldfvfi_service_proto
    rt
    shm_buffer
)
gtest_discover_tests(ldf_vfi_client_test)
