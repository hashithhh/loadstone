# ADR-012: Every D1/D2 number carries its platform (OD-8)
**Status:** Accepted (2026-12-13)

**Decision.** The kill-test and recovery scripts write `platform.txt`
(`scripts/platform-info.sh`) next to every result: kernel, OS, CPU,
filesystem with mount options, the block-device stack, compiler and git
commit. A number without that file is not reported.

**Why.** fsync cost and semantics depend on the filesystem, mount options and
what sits under it (here ext4 on LVM on dm-crypt on NVMe). LazyFS adds its own
layer. Without the platform a reader cannot tell what the result covers.

**Scope.** Results so far cover Linux/ext4 only. Other filesystems (xfs, btrfs)
are untested and the README must not imply otherwise.
