# CrashPad

CrashPad is a C11 storage-engine prototype built to make persistence and recovery behavior inspectable. It includes a file block device, a deterministic simulated device, checksummed slotted pages, a clock buffer pool, a B+-tree index, a redo log, hash-sharded stores, and a parallel in-memory hash join.

## Current implementation status

| Area | Status |
|---|---|
| File and simulated block devices | Implemented; writes are sector aligned; simulator can lose, reorder, and tear unsynced writes. |
| Slotted pages | Implemented with CRC32C, validation, compaction, and page I/O. |
| Clock buffer pool | Implemented with pinning, dirty-page eviction, and a WAL-flush callback; used when writing snapshots. |
| B+-tree | Insert, update, lookup, range scan, leaf/internal splits; leaf key/value pages are persisted at checkpoints and the index is rebuilt on open. |
| WAL | Paired prepare/commit sectors with CRC; acknowledged `put` syncs the log before returning. An ambiguous WAL write/sync error poisons the live store until successful recovery. |
| Checkpoint | Writes a checksummed leaf snapshot to one of two alternating regions, syncs it, then publishes generation-tagged metadata to the alternate metadata page. Recovery selects the newest valid metadata/snapshot pair. WAL slots are reusable after publication; records carry a generation so stale slots cannot replay. |
| Crash explorer | Sweeps trace boundaries, write loss, reordering, and sector tears. An exact reference map checks lookups, scans, and operation counts before and after repeated recovery. |
| Scans and joins | File-backed hash shards support parallel range scans. The join repartitions input across worker threads and splits keys with frequency at least 8 by salting left rows and replicating hot right rows. |
| Shell and benchmarks | Small key/value shell; both benchmarks use monotonic timers. The store benchmark uses a no-op in-memory device to isolate tree/WAL CPU overhead, not durable I/O. |

The checkpoint persists leaf key/value pages; internal index nodes are rebuilt from those pages on open. Each WAL generation accepts up to 4,096 transactions, after which a successful checkpoint publishes the full snapshot and allows tx slots to be reused from zero. Snapshot slots each reserve 4 MiB (1,024 leaf pages); a larger snapshot returns `CP_E_RANGE`. For allocation-failure safety, each `put` currently clones the in-memory B+-tree before logging, making write preparation O(tree size); `crashpad-store-bench` makes this scaling visible. Replacing it with path copying or rollback is deferred until that behavior has dedicated correctness coverage.

## Build and run

On Linux or WSL:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Enable AddressSanitizer and UndefinedBehaviorSanitizer with `-DCRASHPAD_SANITIZERS=ON`. Build the page-fuzz smoke target with the normal build, then run `./build/crashpad-page-fuzz`. For a compiler-driven libFuzzer run, compile `tests/fuzz_page.c` with `LLVMFuzzerTestOneInput` as the entry point and link the CrashPad library.

Run the tools with:

```sh
./build/crashpad-shell ./crashpad-data
./build/crashpad-explore
./build/crashpad-bench 10000 4 zipf mitigated
./build/crashpad-bench 10000 4 zipf baseline
./build/crashpad-store-bench 2048
```

On Windows, build with MinGW-w64 and Ninja from the MSYS2 UCRT64 environment. For example, configure with `cmake -S . -B build-ninja -G Ninja -DCMAKE_BUILD_TYPE=Debug` and build with `cmake --build build-ninja`. Then run `.\build-ninja\crashpad-explore.exe --table --broken-demo` in PowerShell. CMake links the MinGW pthread and GCC runtime libraries statically into the executables.

The shell accepts `put KEY VALUE`, `get KEY`, `scan FIRST LAST`, `join LEFT_FILE RIGHT_FILE`, `explain LEFT_FILE RIGHT_FILE`, and `quit`. Each relation file contains one unsigned `KEY VALUE` pair per line, separated by whitespace or a comma. Join output contains the join key and both values.

The join plan reports each worker's input sizes and how many assignments go to a shard other than the row's home shard. This counts each additional right-side replica sent to a different shard.

Coordinator scans collect matches from shards in parallel, with a separate read view per shard. The caller's thread then delivers matches in shard order and ascending key order within each shard, with the shard locks released. A callback can stop delivery by returning zero. The coordinator buffers the matching rows until delivery.

## Durability contract and limits

- A `put` is acknowledged after its prepare and commit sectors have been written and the device sync succeeds.
- Recovery replays contiguous, CRC-valid prepare/commit pairs in transaction order. Replaying the log repeatedly is idempotent because each key's latest committed value replaces its earlier value.
- Checkpoints alternate between snapshot regions and metadata pages. The previous valid pair remains available until the new metadata is synced; WAL records are tagged with the snapshot generation and stale records are ignored.
- The simulator reconstructs the durable image at the selected historical trace point, then applies the selected fate of unsynced writes.
- An acknowledged write must be recovered. An unacknowledged write may be absent or present if its complete commit pair reached the simulated disk.
- After an ambiguous WAL write or sync error, reads continue to see the last published in-memory tree, but puts return `CP_E_IO` until `cp_store_recover()` succeeds. Recovery may include the failed operation if a complete pair is present.
- Recovery returns device read errors. A failed in-place recovery preserves the previously published state. Reopening from a checkpoint or recovering after an ambiguous write syncs the recovered state before permitting WAL reuse.
- Cross-key transactions, cross-shard transactions, concurrent snapshots, networking, deletes, and variable-length keys are out of scope. A scan callback returning zero cancels the scan and yields `CP_E_IO`.

Skew detection uses exact in-memory frequency counts. Benchmark timings cover the local in-memory execution paths.

## Layout

```text
include/crashpad/   public block device, page, pager, and store interfaces
src/                block device, page, pager, store, coordinator, and shell
tools/              crash explorer and join benchmark
tests/              regression tests and page-decoder fuzz harness
docs/bug-ledger.md  reproduced failures, causes, fixes, and regressions
```

## Crash-point results

The explorer ran 48 puts across 40 keys, including decreasing-value overwrites, and three checkpoints with two leaf pages each. It tested all 169 boundaries of the 168-operation trace. At each boundary it dropped all unsynced writes, kept all in either order, and tried four seeded subsets. Each leaf and metadata write also got all seven sector-boundary cuts. Every passing schedule matched the full key/value map and operation count on open and after a second recovery.

| Crash point | Boundaries | Schedules | Torn-page schedules | Passed | Extra unacknowledged put recovered |
|---|---:|---:|---:|---:|---:|
| Before first write | 1 | 7 | 0 | 7 | 0 |
| After WAL prepare | 48 | 336 | 0 | 336 | 0 |
| After WAL commit | 48 | 336 | 0 | 336 | 144 |
| After WAL sync | 48 | 336 | 0 | 336 | 0 |
| After checkpoint WAL barrier | 6 | 42 | 0 | 42 | 0 |
| After snapshot leaf write | 6 | 84 | 42 | 84 | 0 |
| After snapshot leaf sync | 6 | 42 | 0 | 42 | 0 |
| After checkpoint metadata write | 3 | 42 | 21 | 42 | 0 |
| After checkpoint metadata sync | 3 | 21 | 0 | 21 | 0 |
| **Total** | **169** | **1,246** | **63** | **1,246** | **144** |

The 144 pre-sync recoveries occurred when both WAL sectors survived. Dropping prepare while acknowledging the put produced one expected violation in the separate `--broken-demo` control. Run `crashpad-explore --table --broken-demo` to reproduce the results.

## Other local checks

| Claim | Check | Result |
|---|---|---|
| B+-tree matches reference map | deterministic permutation, 1,000 keys, and reopen | Pass |
| Page decoder rejects malformed input | boundary/corruption tests and 100,000 deterministic fuzz mutations | Pass |
| Hot-key join returns exact duplicate matches | duplicate-heavy reference cases, mitigation on/off | Pass |
| Zipf join, 5,000 rows per side, alpha 1.1, 4 shards | Windows MinGW Release, 16 available logical cores; 7 runs per mode; same parallel hash join in both modes; nested-loop result multiset built and checked outside timed region | 951,876 rows in both; median 0.0201 s mitigated, 0.0321 s unmitigated |
| Store put CPU scaling | Windows MinGW Release; no-op in-memory device; 3 runs; B+-tree/WAL code path, no disk latency | 128 puts: 0.000182 s; 512: 0.001541 s; 2,048: 0.017419 s median |
| WAL prepare, commit, and sync failures | one-shot injected failures; second put rejected until recovery | Pass |
| Recovery read and checkpoint publication failures | partial reads of WAL and snapshot data, metadata sync retry before WAL reuse, and reopen after an empty checkpoint | Pass |
| WAL capacity and checkpoint reuse | 4,096 transaction limit reached; checkpoint permits next-generation put | Pass |
| Buffer pool partial-read failure | injected one-sector read followed by I/O error preserves cached page | Pass |
| Parallel shard scans | exact range and order across four shards, empty and upper-bound ranges, callback cancellation, an in-callback lookup, and a same-shard write during delivery | Pass |
| Debug and Release CTest | Windows MinGW and Ninja | 4/4 test targets pass in each configuration; hosted CI not run |
| Hosted CI | Linux Debug/Release, Linux ASan/UBSan, Windows Debug | Workflow added; hosted runs pending |

The recorded local build used GCC 15.2 through MinGW and Ninja on Windows. WSL was unavailable, and this MinGW installation lacks ASAN/UBSAN runtime libraries, so sanitizer runs remain unverified. The join timings are local wall-clock measurements of the in-memory path, not a disk or distributed-systems measurement.
