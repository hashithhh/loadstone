// Deliberately broken builds for the mutation check (1.6b). A kill test that
// cannot fail proves nothing: both mutants below MUST fail the power-loss run.
//
// The author consults these at the fsync and ack sites in the core, e.g.
//   if constexpr (!lodestone::mutants::kSkipFsync) { if (::fdatasync(fd) != 0) ... }
// CMake: -DLODESTONE_MUTANT=skip_fsync | ack_before_flush | publish_before_write
// (never in releases).
#pragma once

namespace lodestone::mutants {

#ifdef LODESTONE_MUTANT_SKIP_FSYNC
inline constexpr bool kSkipFsync = true;
#else
inline constexpr bool kSkipFsync = false;
#endif

#ifdef LODESTONE_MUTANT_ACK_BEFORE_FLUSH
inline constexpr bool kAckBeforeFlush = true;
#else
inline constexpr bool kAckBeforeFlush = false;
#endif

// D3 (phase 2): the writer publishes a slot before copying its vector in, so a
// concurrent reader can see a half-written vector. The concurrency stress test
// and the kill test with readers MUST fail on this build.
#ifdef LODESTONE_MUTANT_PUBLISH_BEFORE_WRITE
inline constexpr bool kPublishBeforeWrite = true;
#else
inline constexpr bool kPublishBeforeWrite = false;
#endif

}  // namespace lodestone::mutants
