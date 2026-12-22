# ADR-022 — Fetch fresh vectors early and check visibility once on clean versions

Accepted for the laptop experiment, 2026-12-22.

A search used to wait until each distance calculation to request the vector.
It also read birth and death records when admitting candidates, even in
a freshly loaded store with no obsolete rows.

## Decision

After copying a neighbour list with the acquire loads in ADR-015, mark
visited nodes in order. Write each first encounter back into the same
scratch list, always at or behind the read position. Ask the CPU to fetch
one address per 32 floats for up to the first 128 floats of each new vector.
Then process the compacted list in its original order. No heap decision
affects which neighbours have been visited within that list. This also
applies to construction. Prefetch hints may waste bandwidth or be ignored.

Add one atomic flag to each in-memory Version. Set it on the first delete
or replacement before publishing the write. Copy it on map growth.
Compaction starts a clean version because it copies only live slots.
The flag can stay set even if a particular query would not see any deaths.

A reader acquires the visible LSN before checking the flag. A death visible
at that LSN must therefore have set the flag, even with a relaxed flag load.
A later death cannot invalidate that snapshot. An old version frozen at
map growth need not track later deaths in the shared slots.

Birth LSNs are nondecreasing in slot order, including equal LSNs on
snapshot restore. Acquiring the row count publishes the last row's birth.
If it is already visible and the flag is clear, all rows in that prefix are
live. Check each candidate against the captured row count because the graph
can still grow. If the last row is too new or the flag is set, use the
original per-slot check. Comparing live and row counts alone could mix
values from different writes.

No new locks, persistent fields, vector layout changes or page policy.
The extra flag and the last-birth read trade a little per-query work for
fewer random reads on clean versions. See [D5b](../measurements/d5b-laptop.md)
for the measured scope. Revisit for workloads with sustained churn.
