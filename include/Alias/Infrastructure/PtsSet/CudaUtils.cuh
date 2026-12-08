#ifndef SBV_CUDA_UTILS_CUH
#define SBV_CUDA_UTILS_CUH

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <utility>

#ifdef __CUDACC__
#include <cuda_runtime.h>

#define CUDA_CHECK(call)                                                       \
  do {                                                                         \
    cudaError_t err__ = (call);                                                \
    if (err__ != cudaSuccess) {                                                \
      std::cerr << "CUDA error at " << __FILE__ << ":" << __LINE__ << " ("     \
                << #call << "): " << cudaGetErrorString(err__) << "\n";        \
      std::exit(EXIT_FAILURE);                                                 \
    }                                                                          \
  } while (0)

#define CUDA_CHECK_LAST_KERNEL() CUDA_CHECK(cudaGetLastError())

template <typename T>
class DeviceBuffer {
 public:
  DeviceBuffer() = default;
  explicit DeviceBuffer(size_t count) { allocate(count); }
  ~DeviceBuffer() { release(); }

  DeviceBuffer(const DeviceBuffer&) = delete;
  DeviceBuffer& operator=(const DeviceBuffer&) = delete;

  DeviceBuffer(DeviceBuffer&& other) noexcept
      : ptr_(other.ptr_), count_(other.count_) {
    other.ptr_ = nullptr;
    other.count_ = 0;
  }

  DeviceBuffer& operator=(DeviceBuffer&& other) noexcept {
    if (this != &other) {
      release();
      ptr_ = other.ptr_;
      count_ = other.count_;
      other.ptr_ = nullptr;
      other.count_ = 0;
    }
    return *this;
  }

  void allocate(size_t count) {
    release();
    count_ = count;
    if (count_ > 0) {
      CUDA_CHECK(cudaMalloc(&ptr_, count_ * sizeof(T)));
    }
  }

  void zero() {
    if (ptr_ && count_ > 0) {
      CUDA_CHECK(cudaMemset(ptr_, 0, count_ * sizeof(T)));
    }
  }

  void zeroAsync(cudaStream_t stream) {
    if (ptr_ && count_ > 0) {
      CUDA_CHECK(cudaMemsetAsync(ptr_, 0, count_ * sizeof(T), stream));
    }
  }

  void fillByte(int value) {
    if (ptr_ && count_ > 0) {
      CUDA_CHECK(cudaMemset(ptr_, value, count_ * sizeof(T)));
    }
  }

  void fillByteAsync(int value, cudaStream_t stream) {
    if (ptr_ && count_ > 0) {
      CUDA_CHECK(cudaMemsetAsync(ptr_, value, count_ * sizeof(T), stream));
    }
  }

  void upload(const T* hostSrc, size_t count) {
    if (count > count_) {
      allocate(count);
    }
    if (count > 0) {
      CUDA_CHECK(
          cudaMemcpy(ptr_, hostSrc, count * sizeof(T), cudaMemcpyHostToDevice));
    }
  }

  void uploadAsync(const T* hostSrc, size_t count, cudaStream_t stream) {
    if (count > count_) {
      allocate(count);
    }
    if (count > 0) {
      CUDA_CHECK(cudaMemcpyAsync(ptr_, hostSrc, count * sizeof(T),
                                 cudaMemcpyHostToDevice, stream));
    }
  }

  void download(T* hostDst, size_t count) const {
    if (count > 0) {
      CUDA_CHECK(
          cudaMemcpy(hostDst, ptr_, count * sizeof(T), cudaMemcpyDeviceToHost));
    }
  }

  void downloadAsync(T* hostDst, size_t count, cudaStream_t stream) const {
    if (count > 0) {
      CUDA_CHECK(cudaMemcpyAsync(hostDst, ptr_, count * sizeof(T),
                                 cudaMemcpyDeviceToHost, stream));
    }
  }

  void release() {
    if (ptr_) {
      cudaFree(ptr_);
      ptr_ = nullptr;
      count_ = 0;
    }
  }

  T* data() { return ptr_; }
  const T* data() const { return ptr_; }
  size_t size() const { return count_; }
  bool empty() const { return count_ == 0; }

 private:
  T* ptr_ = nullptr;
  size_t count_ = 0;
};

struct CudaTimer {
  cudaEvent_t start_{}, stop_{};
  cudaStream_t stream_{nullptr};

  explicit CudaTimer(unsigned flags = 0, cudaStream_t stream = nullptr)
      : stream_(stream) {
    CUDA_CHECK(cudaEventCreateWithFlags(&start_, flags));
    CUDA_CHECK(cudaEventCreateWithFlags(&stop_, flags));
    CUDA_CHECK(cudaEventRecord(start_, stream_));
  }

  ~CudaTimer() {
    cudaEventDestroy(start_);
    cudaEventDestroy(stop_);
  }

  float stop_ms() {
    CUDA_CHECK(cudaEventRecord(stop_, stream_));
    CUDA_CHECK(cudaEventSynchronize(stop_));
    float ms = 0.f;
    CUDA_CHECK(cudaEventElapsedTime(&ms, start_, stop_));
    return ms;
  }
};

template <class Fn>
float time_cuda_ms(Fn&& fn, cudaStream_t stream = nullptr) {
  CudaTimer t(0, stream);
  std::forward<Fn>(fn)();
  return t.stop_ms();
}

#endif  // __CUDACC__
#endif  // SBV_CUDA_UTILS_CUH
