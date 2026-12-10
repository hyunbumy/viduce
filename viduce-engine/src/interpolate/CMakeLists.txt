add_library(chunk_buffer STATIC chunk_buffer.cc)
target_include_directories(chunk_buffer PUBLIC ../../include)
target_link_libraries(chunk_buffer
    PUBLIC
    absl::statusor
    frame
    PRIVATE
    absl::status
    avutil
)

add_library(shm_buffer STATIC shm_buffer.cc)
target_include_directories(shm_buffer PUBLIC ../../include)
target_link_libraries(shm_buffer
    PUBLIC
    absl::status
    absl::statusor
    PRIVATE
    absl::cleanup
    absl::str_format
    rt
)

add_library(shm_frame_packer STATIC shm_frame_packer.cc)
target_include_directories(shm_frame_packer PUBLIC ../../include)
target_link_libraries(shm_frame_packer
    PUBLIC
    absl::status
    absl::statusor
    avutil
    frame
    shm_buffer
    swscale
    PRIVATE
    absl::str_format
    util
)

add_library(ldf_vfi_client STATIC ldf_vfi_client.cc)
target_include_directories(ldf_vfi_client PUBLIC ../../include)
target_link_libraries(ldf_vfi_client
    PUBLIC
    absl::statusor
    avutil
    frame
    gRPC::grpc++
    ldfvfi_service_proto
    PRIVATE
    absl::cleanup
    absl::status
    absl::str_format
    absl::strings
    shm_buffer
    shm_frame_packer
    spdlog::spdlog
)
