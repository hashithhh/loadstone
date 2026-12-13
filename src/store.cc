// Store implementation: WAL, recovery, checkpoint, VectorTable.
//
// Stub, so the build links.
// Design: Obsidian "Lodestone - Architecture" -> On-disk format, WAL and
// recovery protocol. Test points: include "lodestone/test_point.h".
#include "lodestone/store.h"

namespace lodestone {

std::string Status::ToString() const {
  static constexpr const char* kNames[] = {"OK",      "NotFound", "InvalidArgument", "Corruption",
                                           "IOError", "Busy",     "NotImplemented"};
  std::string s = kNames[static_cast<int>(code_)];
  if (!msg_.empty()) s += ": " + msg_;
  return s;
}

// ---- implementation starts here ---------------------------------------------

Status Store::Open(const std::string& /*dir*/, const Options& /*opts*/,
                   std::unique_ptr<Store>* /*out*/) {
  return Status::NotImplemented("Store::Open");
}

}  // namespace lodestone
