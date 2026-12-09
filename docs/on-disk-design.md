# CrashPad on-disk design

Every shard owns an independent file. The block device writes 512-byte sectors.
Checksummed metadata and leaf pages occupy 4,096 bytes each.

[Open the interactive disk layout](on-disk-layout.html).

| Region | Byte offsets inclusive | Contents |
|---|---|---|
| Metadata A | `0x000000–0x000FFF` | Checkpoint descriptor for slot A |
| WAL | `0x001000–0x400FFF` | 4,096 prepare/commit pairs of 512-byte sectors |
| Reserved | `0x401000–0x7FEFFF` | Unused space |
| Metadata B | `0x7FF000–0x7FFFFF` | Checkpoint descriptor for slot B |
| Snapshot A | `0x800000–0xBFFFFF` | Up to 1,024 leaf pages |
| Snapshot B | `0xC00000–0xFFFFFF` | Up to 1,024 leaf pages |

Checkpoint publications alternate between the two metadata/snapshot pairs.
The writer persists the inactive slot's leaf pages before it writes and syncs
that slot's metadata. A descriptor gives the generation, first leaf, page and
row counts, and transaction position. A torn page or metadata checksum invalidates
that candidate. Recovery loads the highest valid generation, rebuilds internal
B+-tree nodes from its sorted rows, and replays contiguous WAL pairs whose
checksums, transaction identities, and payloads agree.

A two-sector WAL pair consumes one slot. A write is acknowledged after the WAL
sync succeeds. A write interrupted before acknowledgement may be recovered if
both sectors reached the device. Read errors abort recovery. A live store keeps
its published state on a recovery error.


## WAL ring and checkpoint publication

The version 3 checkpoint stores the next global transaction ID. Every WAL
transaction uses slot `transaction_id % 4096`, with prepare first and commit
second. Both records identify their transaction and generation. Recovery begins
at the snapshot transaction ID and stops at the first missing, stale, or
mismatched pair. The limit is 4,096 live transactions between checkpoints. A put
at capacity checkpoints before reuse, and the IDs continue across checkpoints.

While a checkpoint is being written, recovery can use the previously published
snapshot and its WAL. The new WAL starting point takes effect after the new
metadata sync succeeds. If a live metadata write or sync fails ambiguously,
the store recovers and syncs before permitting reuse.

Recovery reads both metadata descriptors before loading the newest snapshot.
If those leaf pages are corrupt, the older checkpoint and WAL must recover
at least the operation count in the newer descriptor. A valid newer-generation
prepare at a reused WAL slot also rules out fallback. In-place recovery returns
`CP_E_CORRUPT` and keeps the existing tree if the disk would roll back
acknowledged writes.

Versions 1 and 2 are readable. The next successful checkpoint publishes version
3 while leaving the old metadata and WAL intact until publication. File offsets
stay the same. A file can be sparse and extends as pages are written.
