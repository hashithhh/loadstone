// Distance kernels (OD-9, ADR-018).
//
// Two implementations of the same two functions:
//   scalar  plain loops. Without -ffast-math the compiler may not reorder a
//           float sum, so this does not auto-vectorise; it runs one lane.
//   avx2    8 floats per instruction with FMA, two accumulators. Chosen at
//           first use when the CPU reports AVX2 and FMA (x86-64 only).
// The two can differ in the last bits of a distance because they add in a
// different order. Everything in one process uses the same kernel, so the
// exact scan, HNSW and the kill-test checkers agree with each other.
#include <atomic>
#include <cstdlib>

#include "lodestone/distance.h"
#include "lodestone/exact_index.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define LODESTONE_HAVE_AVX2_KERNEL 1
#endif

namespace lodestone {
namespace {

float L2Scalar(const float* a, const float* b, size_t dim) {
  float acc = 0.f;
  for (size_t i = 0; i < dim; ++i) {
    float d = a[i] - b[i];
    acc += d * d;
  }
  return acc;
}
float IpScalar(const float* a, const float* b, size_t dim) {
  float acc = 0.f;
  for (size_t i = 0; i < dim; ++i) acc += a[i] * b[i];
  return -acc;
}

#ifdef LODESTONE_HAVE_AVX2_KERNEL
__attribute__((target("avx2,fma"))) inline float HSum(__m256 v) {
  __m128 lo = _mm256_castps256_ps128(v), hi = _mm256_extractf128_ps(v, 1);
  lo = _mm_add_ps(lo, hi);
  lo = _mm_add_ps(lo, _mm_movehl_ps(lo, lo));
  lo = _mm_add_ss(lo, _mm_shuffle_ps(lo, lo, 0x55));
  return _mm_cvtss_f32(lo);
}
__attribute__((target("avx2,fma"))) float L2Avx2(const float* a, const float* b, size_t dim) {
  __m256 s0 = _mm256_setzero_ps(), s1 = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 16 <= dim; i += 16) {
    __m256 d0 = _mm256_sub_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i));
    __m256 d1 = _mm256_sub_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8));
    s0 = _mm256_fmadd_ps(d0, d0, s0);
    s1 = _mm256_fmadd_ps(d1, d1, s1);
  }
  for (; i + 8 <= dim; i += 8) {
    __m256 d0 = _mm256_sub_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i));
    s0 = _mm256_fmadd_ps(d0, d0, s0);
  }
  float acc = HSum(_mm256_add_ps(s0, s1));
  for (; i < dim; ++i) {
    float d = a[i] - b[i];
    acc += d * d;
  }
  return acc;
}
__attribute__((target("avx2,fma"))) float IpAvx2(const float* a, const float* b, size_t dim) {
  __m256 s0 = _mm256_setzero_ps(), s1 = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 16 <= dim; i += 16) {
    s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
    s1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), s1);
  }
  for (; i + 8 <= dim; i += 8) s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
  float acc = HSum(_mm256_add_ps(s0, s1));
  for (; i < dim; ++i) acc += a[i] * b[i];
  return -acc;
}
#endif

using Fn = float (*)(const float*, const float*, size_t);
struct Kernels {
  Fn l2, ip;
  DistanceKernel which;
};
constexpr Kernels kScalar{L2Scalar, IpScalar, DistanceKernel::kScalar};
#ifdef LODESTONE_HAVE_AVX2_KERNEL
constexpr Kernels kAvx2{L2Avx2, IpAvx2, DistanceKernel::kAvx2};
#endif

bool CpuHasAvx2() {
#ifdef LODESTONE_HAVE_AVX2_KERNEL
  __builtin_cpu_init();
  return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#else
  return false;
#endif
}

const Kernels* Pick() {
#ifdef LODESTONE_HAVE_AVX2_KERNEL
  if (CpuHasAvx2()) return &kAvx2;
#endif
  return &kScalar;
}

std::atomic<const Kernels*>& Active() {
  static std::atomic<const Kernels*> k{Pick()};
  return k;
}

}  // namespace

float Distance(Metric m, const float* a, const float* b, size_t dim) {
  const Kernels* k = Active().load(std::memory_order_relaxed);
  return m == Metric::kL2 ? k->l2(a, b, dim) : k->ip(a, b, dim);
}

DistanceKernel ActiveDistanceKernel() { return Active().load(std::memory_order_relaxed)->which; }

bool SetDistanceKernel(DistanceKernel want) {
  if (want == DistanceKernel::kScalar) {
    Active().store(&kScalar, std::memory_order_relaxed);
    return true;
  }
#ifdef LODESTONE_HAVE_AVX2_KERNEL
  if (CpuHasAvx2()) {
    Active().store(&kAvx2, std::memory_order_relaxed);
    return true;
  }
#endif
  return false;
}

const char* DistanceKernelName(DistanceKernel k) { return k == DistanceKernel::kAvx2 ? "avx2+fma" : "scalar"; }

}  // namespace lodestone
