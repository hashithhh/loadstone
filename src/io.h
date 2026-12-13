// Small POSIX file helpers. Every durable step goes through here so the
// fsync discipline lives in one place.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "lodestone/store.h"

namespace lodestone::io {

std::string Join(const std::string& dir, const std::string& name);
Status ErrnoStatus(const std::string& what, const std::string& path, int err);

// Reads the whole file. Returns NotFound if it does not exist.
Status ReadFile(const std::string& path, std::vector<uint8_t>* out);

// Writes all n bytes, retrying short writes and EINTR.
Status WriteAll(int fd, const uint8_t* p, size_t n, const std::string& path);

// fsync on a directory: makes creates, renames and unlinks in it durable.
Status SyncDir(const std::string& dir);

// Replaces dir/name with `bytes` atomically and durably:
//   write dir/name.tmp -> fsync -> rename over dir/name -> fsync(dir).
// The test-point names may be nullptr; they fire after the file fsync, after
// the rename and after the directory fsync.
Status WriteFileAtomic(const std::string& dir, const std::string& name, std::span<const uint8_t> bytes,
                       const char* after_fsync, const char* after_rename, const char* after_dir_fsync);

// Cuts the file to `size` and fsyncs it.
Status TruncateDurably(const std::string& path, uint64_t size);

// unlink(); a missing file is not an error. Does not sync the directory.
Status RemoveFile(const std::string& path);

}  // namespace lodestone::io
