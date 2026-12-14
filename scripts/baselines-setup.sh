#!/usr/bin/env bash
# Builds the D5 baselines at pinned versions (phase 4.3). Bench-only
# dependencies (ADR-001): nothing in the store links against them.
#
#   scripts/baselines-setup.sh [prefix]     default prefix: ./build/baselines
#
# hnswlib is header-only and is just cloned. FAISS is built from source with
# its AVX2 code path, no GPU, no Python, OpenBLAS for BLAS
# (apt: libopenblas-dev libomp-dev). Pass the prefix to CMake:
#   cmake --preset bench -DLODESTONE_BASELINES_PREFIX=<prefix>
# (the bench preset defaults to ./build/baselines)
set -euo pipefail
HNSWLIB_TAG=v0.9.0
FAISS_TAG=v1.16.1
prefix=$(realpath -m "${1:-build/baselines}")
src="$prefix/src"
mkdir -p "$src"

if [ ! -d "$src/hnswlib" ]; then
  git clone -q --depth 1 -b "$HNSWLIB_TAG" https://github.com/nmslib/hnswlib "$src/hnswlib"
fi
mkdir -p "$prefix/include"
rm -rf "$prefix/include/hnswlib" && cp -r "$src/hnswlib/hnswlib" "$prefix/include/hnswlib"

if [ ! -f "$prefix/lib/libfaiss_avx2.so" ]; then
  [ -d "$src/faiss" ] || git clone -q --depth 1 -b "$FAISS_TAG" https://github.com/facebookresearch/faiss "$src/faiss"
  cmake -S "$src/faiss" -B "$src/faiss/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DFAISS_ENABLE_GPU=OFF -DFAISS_ENABLE_PYTHON=OFF -DFAISS_ENABLE_C_API=OFF \
    -DBUILD_TESTING=OFF -DBUILD_SHARED_LIBS=ON -DFAISS_OPT_LEVEL=avx2 -DBLA_VENDOR=OpenBLAS
  cmake --build "$src/faiss/build" --target faiss_avx2
  # FAISS's install rule expects the generic libfaiss too; copy what we built instead.
  mkdir -p "$prefix/lib"
  cp "$src/faiss/build/faiss/libfaiss_avx2.so" "$prefix/lib/"
  (cd "$src/faiss" && find faiss -name '*.h' -exec cp --parents {} "$prefix/include/" \;)
fi
printf 'hnswlib %s\nfaiss %s\n' "$HNSWLIB_TAG" "$FAISS_TAG" > "$prefix/VERSIONS"
echo "baselines in $prefix: $(tr '\n' ' ' < "$prefix/VERSIONS")"
