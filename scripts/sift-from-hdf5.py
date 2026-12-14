#!/usr/bin/env python3
"""Converts ann-benchmarks' sift-128-euclidean.hdf5 to texmex .fvecs/.ivecs.

Used when ftp.irisa.fr (texmex) is unreachable, e.g. in the cloud container.
  train -> sift_base.fvecs, test -> sift_query.fvecs,
  neighbors -> sift_groundtruth.ivecs (100 per query)
Source: https://storage.googleapis.com/ann-datasets/ann-benchmarks/sift-128-euclidean.hdf5
`lodestone_hnsw_bench gt <dir>` checks the result against the exact index.
"""
import sys

import h5py
import numpy as np


def write_vecs(path, a, dtype):
    a = np.ascontiguousarray(a, dtype=dtype)
    n, d = a.shape
    out = np.empty((n, d + 1), dtype=dtype)
    out.view(np.int32)[:, 0] = d
    out[:, 1:] = a
    out.tofile(path)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    with h5py.File(src, "r") as f:
        write_vecs(f"{dst}/sift_base.fvecs", f["train"][:], np.float32)
        write_vecs(f"{dst}/sift_query.fvecs", f["test"][:], np.float32)
        write_vecs(f"{dst}/sift_groundtruth.ivecs", f["neighbors"][:], np.int32)
    print("wrote", dst)


if __name__ == "__main__":
    main()
