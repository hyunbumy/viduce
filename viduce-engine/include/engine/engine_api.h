#pragma once

#include <cstdint>
#include <cstdlib>

extern "C" {

// Test function to call from other languages
int DecodeVideo(const char* input_path);

// Enhance the input video.
int EnhanceVideo(const char* input_path, const char* output_dir);

// Enhance the input video with LDF-VFI temporal interpolation over gRPC and
// optional spatial upscaling (when enable_upscale != 0, using
// VIDUCE_UPSCALER_PATH). Returns absl::Status::raw_code() (0 = OK).
int EnhanceVideoWithVfi(const char* input_path, const char* output_path,
                        int temporal_scale_factor, int sampling_steps,
                        int enable_upscale, const char* grpc_endpoint);

// TODO: Actual implementation
int ReceiveFrame(const uint8_t* data, size_t size);

}  // extern "C"
