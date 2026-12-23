#pragma once
#ifdef UNIFIED_BUFFER_HAS_CUDA
#include <cuda_runtime.h>

namespace unified_buffer {
namespace internal {

// CUDA's current device belongs to the calling thread, and a buffer can be used
// from any thread.  A call that depends on the current device selects the
// buffer's device for its duration and puts the caller's choice back.
class DeviceScope {
 public:
  explicit DeviceScope(int device) {
    if (device < 0) return;
    if (cudaGetDevice(&previous_) != cudaSuccess) previous_ = -1;
    if (previous_ == device) { previous_ = -1; return; }
    error_ = cudaSetDevice(device);
  }
  ~DeviceScope() { if (previous_ >= 0) cudaSetDevice(previous_); }
  DeviceScope(const DeviceScope&) = delete;
  DeviceScope& operator=(const DeviceScope&) = delete;
  cudaError_t error() const { return error_; }

 private:
  int previous_ = -1;  // the device to go back to, -1 for none
  cudaError_t error_ = cudaSuccess;
};

}  // namespace internal
}  // namespace unified_buffer
#endif  // UNIFIED_BUFFER_HAS_CUDA
