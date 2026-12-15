# Allow build type specification
ARG BUILD_TYPE="debug"

### Base image for development and build. Should only contain env setup
FROM docker.io/rust:1.92-bookworm AS base 
RUN apt update && apt install -y \
    # Sys deps
    git-lfs \
    # Dependencies for cpp
    build-essential clang cmake gdb \
    # Dependencies for protobuf and gRPC
    protobuf-compiler libprotobuf-dev libgrpc++-dev protobuf-compiler-grpc \
    # Depnedencies for ffmpeg
    libavformat-dev libavcodec-dev libavutil-dev \
    # Dependencies for opencv
    libopencv-dev \
    # Node
    nodejs npm

# Python dependencies
# Setup uv
COPY --from=ghcr.io/astral-sh/uv:0.13 /uv /uvx /bin/

### Development image
FROM base AS develop

# Install dev rust deps
RUN rustup component add rust-docs rustfmt clippy

# Pre-warm C++ (_deps) and Rust (target) caches for fast ephemeral agent runs.
# In human mode (`docker-compose.dev.yml`), `/usr/src/viduce` is bind-mounted
# over this directory, so host files take precedence.
WORKDIR /usr/src/viduce
COPY . .
RUN cmake -S viduce-engine -B viduce-engine/build \
        -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_C_COMPILER=clang \
        -DCMAKE_CXX_COMPILER=clang++ && \
    cmake --build viduce-engine/build -j"$(nproc)" && \
    cp viduce-engine/build/lib/libengine_api.so /lib/ && \
    cargo test --no-run

### Temporary stages for build type
FROM base AS build-debug
ENV ENGINE_BUILD="Debug"
ENV SERVICE_BUILD=""
ENV SERVICE_PATH="debug"

FROM base AS build-release
ENV ENGINE_BUILD="Release"
ENV SERVICE_BUILD="--release"
ENV SERVICE_PATH="release"

### Build stage
FROM build-$BUILD_TYPE AS build
WORKDIR /usr/src/viduce
COPY . .

# Build cpp engine
WORKDIR viduce-engine
RUN cmake -B build -DCMAKE_BUILD_TYPE=${ENGINE_BUILD} -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
RUN cmake --build build -j8

WORKDIR build
RUN ctest -VV

RUN cp lib/libengine_api.so /lib/

# Build Rust
# TODO: Leverage Docker caching for Rust dependencies
WORKDIR /usr/src/viduce
RUN cargo test

RUN cargo build ${SERVICE_BUILD}
RUN cp target/${SERVICE_PATH}/cmd /bin/viduce

### ThreadSanitizer stage: runs the engine tests labelled `tsan`
FROM base AS test-tsan
WORKDIR /usr/src/viduce
COPY . .

WORKDIR viduce-engine
RUN cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DVIDUCE_SANITIZER=thread
RUN cmake --build build-tsan --target tsan_tests -j8

WORKDIR build-tsan
RUN ctest -L tsan -VV

### Execution stage
## Image for deployment
FROM docker.io/debian:bookworm-slim

RUN apt update
RUN apt install -y ffmpeg

COPY --from=build /bin/viduce /bin/viduce
COPY --from=build /lib/libengine_api.so /lib/

ENTRYPOINT ["/bin/viduce"]
