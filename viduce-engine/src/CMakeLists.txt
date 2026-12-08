# TODO: Figure out how to encapsulate compilation units

add_subdirectory(upscale)

include(${PROJECT_SOURCE_DIR}/cmake/proto.cmake)

viduce_proto_library(engine_service_proto engine/v1/engine_service.proto)
viduce_proto_library(ldfvfi_service_proto ldfvfi/v1/service.proto)

add_library(engine_service_impl STATIC engine_service_impl.cc)
target_include_directories(engine_service_impl PUBLIC ../include)
target_link_libraries(engine_service_impl PUBLIC engine_service_proto engine_session)
target_link_libraries(engine_service_impl
    PRIVATE
    absl::status
    absl::statusor
    Boost::uuid
)

# Ingest -> engine wire format headers, shared with viduce-ingest from the
# repo-root protocol/wire/ tree. Include as "wire/ingest/frame_header.h".
add_library(wire_ingest INTERFACE)
target_include_directories(wire_ingest INTERFACE "${CMAKE_SOURCE_DIR}/../protocol")

add_library(engine_session STATIC engine_session.cpp)
target_include_directories(engine_session PUBLIC ../include)
target_link_libraries(engine_session PUBLIC absl::status absl::statusor Boost::asio wire_ingest)
target_link_libraries(engine_session PRIVATE absl::str_format spdlog::spdlog)

add_executable(engine_server engine_server.cc)
target_link_libraries(engine_server
    PRIVATE
    absl::flags
    absl::flags_parse
    engine_service_impl
    spdlog::spdlog
)

add_library(util STATIC util.cc)
target_include_directories(util PUBLIC ../include)
target_link_libraries(util PRIVATE avutil)

add_library(frame STATIC frame.cc)
target_include_directories(frame PUBLIC ../include)
target_link_libraries(frame
    PRIVATE
    absl::statusor
    avcodec
    avformat
    avutil
)

add_library(frame_reader STATIC frame_reader.cc)
target_include_directories(frame_reader PUBLIC ../include)
target_link_libraries(frame_reader
    PRIVATE
    absl::status
    absl::statusor
    absl::strings
    avcodec
    avformat
    avutil
    swscale
)
target_link_libraries(frame_reader PRIVATE frame util)

add_library(frame_writer STATIC frame_writer.cc)
target_include_directories(frame_writer PUBLIC ../include)
target_link_libraries(frame_writer
    PRIVATE
    absl::status
    absl::statusor
    absl::strings
    avcodec
    avformat
    avutil
    spdlog::spdlog
    swscale
)
target_link_libraries(frame_writer PRIVATE frame util)

add_subdirectory(interpolate)

add_library(enhancement_pipeline STATIC enhancement_pipeline.cc)
target_include_directories(enhancement_pipeline PUBLIC ../include)
target_link_libraries(enhancement_pipeline
    PUBLIC
    absl::status
    absl::statusor
    avutil
    frame
    PRIVATE
    absl::str_format
    chunk_buffer
    frame_reader
    frame_writer
    upscaler
)

add_library(engine_api SHARED engine_api.cc)
target_include_directories(engine_api PUBLIC ../include)
target_link_libraries(engine_api
    PRIVATE
    absl::status
    absl::statusor
    avcodec
    avutil
    spdlog::spdlog
)
target_link_libraries(engine_api
    PRIVATE
    frame_reader
    frame_writer
    ldfvfi_service_proto
    model_impl
    upscaler
)

set_target_properties(engine_api PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

add_executable(demo demo.cc)
target_link_libraries(demo PRIVATE engine_api)
target_compile_options(demo PRIVATE -fsanitize=address)
target_link_options(demo PRIVATE -fsanitize=address)
