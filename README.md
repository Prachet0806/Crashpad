# CrashPad

**CrashPad makes crash recovery testable by reconstructing disk state at each simulated crash point and checking which writes survive.**

The C11 storage engine includes file and simulated block devices, checksummed slotted pages, a clock buffer pool, a B+-tree, a redo log, hash-sharded stores, and a parallel in-memory hash join.

## Current implementation status

| Area | Status |
|---|---|
| File and simulated block devices | Implemented; writes are sector aligned; simulator can lose, reorder, and tear unsynced writes. |
| Slotted pages | Implemented with CRC32C, validation, compaction, and page I/O. |
| Clock buffer pool | Implemented with pinning, dirty-page eviction, and a WAL-flush callback; used when writing snapshots. |
| B+-tree | Insert, update, lookup, range scan, and leaf and internal splits. Open rebuilds the B+-tree in memory from checkpointed leaf rows, then replays the WAL. |
| WAL | Circular WAL with 4,096 physical prepare/commit pairs. A full ring triggers a checkpoint before slot reuse. |
| Checkpoint | Alternates checksummed snapshot and metadata pages. Recovery selects the newest valid pair and replays from its logical transaction position. |
| Crash explorer | Checks historical boundaries, write loss, reordering, sector tears, checkpoint publication, and WAL wraparound. It tests recovery against an exact reference map. |
| Scans and joins | File-backed hash shards support parallel range scans and joins over stored rows. The hash join uses deterministic sampling to identify skew. |
| Shell and benchmarks | Small key/value shell. The store benchmark uses a no-op device to measure B+-tree and WAL CPU overhead. |

Before writing the WAL, a put reserves every node that a split could require. After the WAL sync, applying the insert allocates no memory.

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
./build/crashpad-explore --table --mutants
./build/crashpad-bench 10000 4 zipf mitigated
./build/crashpad-bench 10000 4 zipf baseline
./build/crashpad-store-bench 4096
```

On Windows, build with MinGW-w64 and Ninja from the MSYS2 UCRT64 environment. For example, configure with `cmake -S . -B build-ninja -G Ninja -DCMAKE_BUILD_TYPE=Debug` and build with `cmake --build build-ninja`. Then run `.\build-ninja\crashpad-explore.exe --table --mutants` in PowerShell. CMake links the MinGW pthread and GCC runtime libraries statically into the executables.

The shell accepts `put KEY VALUE`, `get KEY`, `scan FIRST LAST`, `join LEFT_FILE RIGHT_FILE`, `join-store RIGHT_DIRECTORY`, `explain LEFT_FILE RIGHT_FILE`, and `quit`. Each relation file contains one unsigned `KEY VALUE` pair per line, separated by whitespace or a comma. Join output contains the join key and both values. `join-store` scans the current store and a second four-shard store directory. The C API also supports stores with different shard counts. Each source shard has its own read view.

The join samples up to 1,024 rows from each side, one deterministic pick per stratum. A fully sampled input uses an eight-hit threshold. Larger inputs use `max(2, ceil(8 * sampled_rows / total_rows))` sample hits. The plan reports both sample sizes, both thresholds, and per-worker row assignments outside the row's home shard. Hot left rows are spread across workers and hot right rows are replicated. Sampling affects placement while every input row participates in the join.

Coordinator scans collect matches from shards in parallel, with a separate read view per shard. The caller's thread then delivers matches in shard order and ascending key order within each shard, with the shard locks released. A callback can stop delivery by returning zero. The coordinator buffers the matching rows until delivery.

See the [on-disk design](docs/on-disk-design.md) for offsets and the checkpoint layout.

## Durability contract and limits

- A `put` is acknowledged after its prepare and commit sectors have been written and the device sync succeeds.
- Recovery replays contiguous, CRC-valid prepare/commit pairs in transaction order. Replaying the log repeatedly is idempotent because each key's latest committed value replaces its earlier value.
- Checkpoints alternate between metadata/snapshot pairs. Active WAL slots are reusable only after the new metadata sync succeeds. Logical transaction IDs and generations distinguish reused slots from stale records.
- The next storage capacity limit is the fixed snapshot slot. A checkpoint over **1,024 leaf pages (4 MiB)** returns `CP_E_RANGE`. Once the WAL fills, further puts return that error if the checkpoint cannot fit.
- Recovery reads both metadata descriptors, then loads the newest candidate first. If its leaf pages are corrupt, the older snapshot and WAL must recover at least the newer descriptor's operation count. A valid newer-generation prepare at a reused slot also rules out fallback.
- The simulator reconstructs the durable image at the selected historical trace point, then applies the selected fate of unsynced writes.
- An acknowledged write must be recovered. An unacknowledged write may be absent or present if its complete commit pair reached the simulated disk.
- After an ambiguous WAL write or sync error, reads continue to see the last published in-memory tree, but puts return `CP_E_IO` until `cp_store_recover()` succeeds. Recovery may include the failed operation if a complete pair is present.
- Recovery returns device read errors from metadata, required snapshot pages, and WAL records. In-place recovery that would lose acknowledged writes returns `CP_E_CORRUPT`, preserves the published tree, and blocks further writes until recovery succeeds. Reopening from a checkpoint or recovering after an ambiguous write syncs the recovered state before permitting WAL reuse.
- Cross-key transactions, cross-shard transactions, concurrent snapshots, networking, deletes, and variable-length keys are out of scope. A scan callback returning zero cancels the scan and yields `CP_E_IO`.

## Layout

```text
include/crashpad/   public block device, page, pager, and store interfaces
src/                block device, pager, B+-tree, WAL, snapshots, coordinator, and shell
tools/              crash explorer and join benchmark
tests/              regression tests and page-decoder fuzz harness
docs/bug-ledger.md  reproduced failures, causes, fixes, and regressions
```

## Crash-point results

The explorer swept all 169 boundaries of the 48-put workload, including three manual checkpoints. It also checked the 21 boundaries around a full WAL ring, the automatic checkpoint, and slot reuse in a 4,099-put workload. Each boundary tests write loss, both persistence orders, and four seeded subsets. Each leaf and metadata write also gets all seven sector-boundary cuts. Every passing schedule matched the full key/value map and operation count on open and after a second recovery.

| Crash point | Boundaries | Schedules | Torn-page schedules | Passed | Extra unacknowledged put recovered |
|---|---:|---:|---:|---:|---:|
| Before first write | 1 | 7 | 0 | 7 | 0 |
| After WAL prepare | 52 | 364 | 0 | 364 | 0 |
| After WAL commit | 52 | 364 | 0 | 364 | 156 |
| After WAL sync | 53 | 371 | 0 | 371 | 0 |
| After checkpoint WAL barrier | 8 | 56 | 0 | 56 | 0 |
| After snapshot leaf write | 8 | 112 | 56 | 112 | 0 |
| After snapshot leaf sync | 8 | 56 | 0 | 56 | 0 |
| After checkpoint metadata write | 4 | 56 | 28 | 56 | 0 |
| After checkpoint metadata sync | 4 | 28 | 0 | 28 | 0 |
| **Total** | **190** | **1,414** | **84** | **1,414** | **156** |

**Mutants caught: 4/4.** The same recovery oracle rejected commit-before-prepare, a skipped WAL sync, early truncation, and metadata publication before snapshot pages. Run `crashpad-explore --table --mutants` to reproduce the sweep and mutation checks.

## Other local checks

| Claim | Check | Result |
|---|---|---|
| B+-tree matches reference map | deterministic permutation, 1,000 keys, and reopen | Pass |
| Allocation failure before WAL write | empty tree, both allocations for a leaf split and new root, clean retry and replay | Pass |
| Page decoder rejects malformed input | boundary/corruption tests and 100,000 deterministic fuzz mutations | Pass |
| Joins over shards and skewed input | two persisted inputs reopened with different shard counts; bounded sample and duplicate-heavy reference cases | Pass |
| Zipf join, 5,000 rows per side, alpha 1.1, 4 shards | Windows MinGW Release, 16 available logical cores, 7 runs per mode. The nested-loop reference multiset is checked outside the timed interval. | 951,876 rows in both modes. Median 18.09 ms mitigated and 20.13 ms baseline. The sample took 1,024 rows per side with a two-hit threshold. |
| Store put CPU scaling | Windows MinGW Release, no-op device, median of three runs | 128 puts took 0.172 ms. 256 took 0.336 ms. 512 took 0.682 ms. 1,024 took 1.406 ms. 2,048 took 2.880 ms. 4,096 took 5.770 ms. |
| WAL prepare, commit, and sync failures | one-shot injected failures; second put rejected until recovery | Pass |
| Recovery read and checkpoint publication failures | partial reads of WAL and snapshot data, metadata sync retry before WAL reuse, and reopen after an empty checkpoint | Pass |
| WAL wraparound and format compatibility | 8,209 acknowledged puts, two automatic checkpoints, simulated crash and reopen, then continued writes; v2 checkpoint upgrade fixture | Pass |
| Checkpoint selection and fallback | Unreadable older leaf with a usable newer snapshot, valid fallback while the older WAL survives, crashes during a checkpoint at a nonzero ring position, and rejection after slot reuse would lose acknowledged writes | Pass |
| Buffer pool partial-read failure | injected one-sector read followed by I/O error preserves cached page | Pass |
| Parallel shard scans | exact range and order across four shards, empty and upper-bound ranges, callback cancellation, an in-callback lookup, and a same-shard write during delivery | Pass |

The recorded Windows build used GCC 15.2 through MinGW and Ninja. The join timings measure the local in-memory path.

## Final local verification

These local results cover the WAL wraparound and checkpoint recovery fixes.

| Configuration | Environment | Compiler | CTest result |
|---|---|---|---:|
| Linux Debug | Ubuntu 22.04 under WSL2 | GCC 11.4 | 4/4 passed |
| Linux Release | Ubuntu 22.04 under WSL2 | GCC 11.4 | 4/4 passed |
| Linux Debug with ASan and UBSan | Ubuntu 22.04 under WSL2 | Clang 14.0 | 4/4 passed |
| Windows Debug | MSYS2 UCRT64 and Ninja | GCC 15.2 | 4/4 passed |
| Windows Release | MSYS2 UCRT64 and Ninja | GCC 15.2 | 4/4 passed |

The sanitizer run enabled leak detection and halted on sanitizer errors. It passed after the build adopted non-PIE linking for sanitizer executables built with Clang earlier than 17 on Linux x86-64, addressing an intermittent ASan startup crash.

## Hosted CI

All four hosted jobs passed on the rerun of commit `b815d00`. The jobs covered Linux Debug, Linux Release, Linux ASan/UBSan, and Windows Debug. [GitHub Actions run 48259249447, attempt 2](https://github.com/Prachet0806/Crashpad/actions/runs/48259249447)
