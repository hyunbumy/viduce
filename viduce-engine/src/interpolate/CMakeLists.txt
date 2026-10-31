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
