#include "lodestone/exact_index.h"

namespace lodestone {

// Scalar kernels. Whether to hand-write SIMD is OD-9 (phase 3); until then
// these rely on -O2/-O3 auto-vectorisation.
float Distance(Metric m, const float* a, const float* b, size_t dim) {
  float acc = 0.f;
  if (m == Metric::kL2) {
    for (size_t i = 0; i < dim; ++i) {
      float d = a[i] - b[i];
      acc += d * d;
    }
    return acc;
  }
  for (size_t i = 0; i < dim; ++i) acc += a[i] * b[i];
  return -acc;
}

}  // namespace lodestone
