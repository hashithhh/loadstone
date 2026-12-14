#!/usr/bin/env bash
# Builds LazyFS into third_party/lazyfs (1.6a). Needs, once, with sudo:
#   sudo apt install libfuse3-dev fuse3
#   echo user_allow_other | sudo tee -a /etc/fuse.conf
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="$ROOT/third_party/lazyfs"
REF="${LAZYFS_REF:-main}"   # pin a commit here once a run is recorded

pkg-config --exists fuse3 || { echo "libfuse3-dev missing: sudo apt install libfuse3-dev fuse3" >&2; exit 1; }
grep -q '^user_allow_other' /etc/fuse.conf || { echo "add 'user_allow_other' to /etc/fuse.conf (sudo)" >&2; exit 1; }

if [[ ! -d "$DEST/.git" ]]; then
  git clone https://github.com/dsrhaslab/lazyfs.git "$DEST"
fi
git -C "$DEST" fetch -q origin && git -C "$DEST" checkout -q "$REF"
echo "LazyFS at $(git -C "$DEST" rev-parse --short HEAD)"
# LazyFS's toml dependency declares cmake_minimum_required < 3.5, which CMake 4 rejects.
export CMAKE_POLICY_VERSION_MINIMUM=3.5
# LAZYFS_SPDLOG_FROM_GIT=1: fetch spdlog with git instead of the archive URL
# libpcache's CMakeLists uses (that URL is blocked in some sandboxes, e.g. the
# cloud container used on 2026-12-14). Same tag, v1.10.0.
if [[ "${LAZYFS_SPDLOG_FROM_GIT:-0}" == 1 ]]; then
  SP="$DEST/libs/libpcache/build/_deps/spdlog-src"
  [[ -d "$SP/.git" ]] || git clone -q --depth 1 -b v1.10.0 https://github.com/gabime/spdlog "$SP"
  (cd "$DEST/libs/libpcache/build" && cmake .. -DFETCHCONTENT_SOURCE_DIR_SPDLOG="$SP" && cmake --build .)
else
  (cd "$DEST/libs/libpcache" && ./build.sh)
fi
(cd "$DEST/lazyfs" && ./build.sh)
echo "built: $DEST/lazyfs/build/lazyfs"
