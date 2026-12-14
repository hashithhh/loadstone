// Which distance kernel this process uses (OD-9, ADR-018). The default is
// picked once from the CPU: AVX2+FMA when available, else scalar.
// SetDistanceKernel exists for benchmarks and tests that compare the two;
// switch only before any Store is open, because distances computed under
// different kernels can differ in the last bits.
#pragma once

namespace lodestone {

enum class DistanceKernel { kScalar, kAvx2 };

DistanceKernel ActiveDistanceKernel();
bool SetDistanceKernel(DistanceKernel k);  // false if the CPU cannot run it
const char* DistanceKernelName(DistanceKernel k);

}  // namespace lodestone
