# ADR-008: Mid-log corruption refuses to start (OD-10)
**Status:** Accepted (2026-12-13)

**Decision.** A bad record (length, CRC or LSN) with valid records after it, or in any segment but the last, is corruption: `Open` returns `Corruption` with the LSN and does not start. Only a bad record at the very end of the last segment, with nothing valid after it, is treated as a torn tail and truncated.

**Why.** A torn tail is the expected result of a crash. Anything else means the disk or the code lost data that may include confirmed writes; silently dropping the rest of the log would turn that into undetected loss, which D1 forbids.

**Tested by.** `RecoveryTest.MidLogCorruptionRefusesToStart`, `TornLastRecordAtEveryByteOffset`, `BitFlipInLastRecordDropsOnlyThatRecord`.
