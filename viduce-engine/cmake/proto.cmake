# C++ protobuf/gRPC codegen for the repo-root protocol/proto/ tree.
# Requires Protobuf_PROTOC_EXECUTABLE and GRPC_CPP_PLUGIN from deps/grpc.cmake.

set(VIDUCE_PROTO_ROOT "${PROJECT_SOURCE_DIR}/../protocol/proto")
set(VIDUCE_PROTO_GEN_DIR "${PROJECT_BINARY_DIR}/proto_gen")

# viduce_proto_library(<target> <proto>)
#
# Generates C++ protobuf and gRPC stubs for <proto>, a path relative to
# protocol/proto/, into a static library <target>. Every library shares one
# generated tree, so stubs are included by their proto path, e.g.
# "engine/v1/engine_service.pb.h".
#
# protoc is invoked directly because CMake 3.25's protobuf_generate assumes
# protos live under the current source directory.
function(viduce_proto_library target proto)
    get_filename_component(proto_dir "${proto}" DIRECTORY)
    get_filename_component(proto_name "${proto}" NAME_WE)
    set(proto_file "${VIDUCE_PROTO_ROOT}/${proto}")
    set(gen "${VIDUCE_PROTO_GEN_DIR}/${proto_dir}/${proto_name}")

    file(MAKE_DIRECTORY "${VIDUCE_PROTO_GEN_DIR}/${proto_dir}")
    add_custom_command(
        OUTPUT
            "${gen}.pb.h"
            "${gen}.pb.cc"
            "${gen}.grpc.pb.h"
            "${gen}.grpc.pb.cc"
        COMMAND "${Protobuf_PROTOC_EXECUTABLE}"
            -I "${VIDUCE_PROTO_ROOT}"
            --cpp_out "${VIDUCE_PROTO_GEN_DIR}"
            --grpc_out "${VIDUCE_PROTO_GEN_DIR}"
            "--plugin=protoc-gen-grpc=${GRPC_CPP_PLUGIN}"
            "${proto_file}"
        DEPENDS "${proto_file}"
        COMMENT "Generating C++ protobuf/gRPC stubs for ${proto}"
        VERBATIM
    )

    add_library(${target} STATIC "${gen}.pb.cc" "${gen}.grpc.pb.cc")
    target_include_directories(${target} SYSTEM PUBLIC "${VIDUCE_PROTO_GEN_DIR}")
    target_link_libraries(${target} PUBLIC protobuf::libprotobuf gRPC::grpc++)
endfunction()
