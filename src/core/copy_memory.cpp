#include "internal.hpp"
#include <cstring>
#ifdef UNIFIED_BUFFER_HAS_CUDA
#include "cuda_scope.hpp"
#endif

namespace unified_buffer {
namespace internal {

Status copy_memory(void* dst, const void* src, std::uint64_t len, int dst_device, int src_device) {
  if (len == 0) return ok_status();
#ifdef UNIFIED_BUFFER_HAS_CUDA
  const bool dst_is_device = dst_device != kHostSide;
  const bool src_is_device = src_device != kHostSide;
  if (dst_is_device || src_is_device) {
    DeviceScope scope(dst_is_device ? dst_device : src_device);
    if (scope.error() != cudaSuccess) return Error(ErrorCode::backend_failure, std::string("cudaSetDevice: ") + cudaGetErrorString(scope.error()));
    cudaMemcpyKind kind;
    if (dst_is_device && src_is_device) kind = cudaMemcpyDeviceToDevice;
    else if (dst_is_device && !src_is_device) kind = cudaMemcpyHostToDevice;
    else kind = cudaMemcpyDeviceToHost;
    cudaError_t e = cudaMemcpy(dst, src, static_cast<std::size_t>(len), kind);
    if (e != cudaSuccess) return Error(ErrorCode::backend_failure, std::string("cudaMemcpy: ") + cudaGetErrorString(e));
    if (cudaDeviceSynchronize() != cudaSuccess) return Error(ErrorCode::backend_failure, "copy sync failed");
    return ok_status();
  }
#else
  (void)dst_device; (void)src_device;
#endif
  std::memmove(dst, src, static_cast<std::size_t>(len));  // a buffer may be copied onto itself
  return ok_status();
}

}  // namespace internal
}
