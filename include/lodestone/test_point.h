// Named test points for the stratified kill test (1.6c).
//
// The author places LODESTONE_TEST_POINT("name") at dangerous moments in the
// core, e.g. "wal.after_write", "wal.after_fsync", "ckpt.after_snapshot",
// "ckpt.after_manifest_rename", "wal.after_roll".
//
// In normal builds the macro compiles to nothing. When built with
// -DLODESTONE_TEST_POINTS=ON, the process kills itself with SIGKILL the N-th
// time it reaches the point named in the environment:
//   LODESTONE_KILL_AT=ckpt.after_manifest_rename      (first hit)
//   LODESTONE_KILL_AT=wal.after_fsync:37              (37th hit)
// LODESTONE_TEST_POINT_LOG=<path> appends each point name once per process,
// so the kill test can list the points that exist.
#pragma once

#ifdef LODESTONE_TEST_POINTS
namespace lodestone::testpoint {
void Hit(const char* name);
}
#define LODESTONE_TEST_POINT(name) ::lodestone::testpoint::Hit(name)
#else
#define LODESTONE_TEST_POINT(name) ((void)0)
#endif
