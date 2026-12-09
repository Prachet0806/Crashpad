#include "crashpad/store.h"
#include "../src/disk_layout.h"
#include <stdio.h>
#include <string.h>

enum { KEYS = 40, PUTS = 48, CHECKPOINTS = 3, DEVICE_BYTES = 16 * 1024 * 1024 };

typedef struct {
    uint64_t key, value;
    size_t end;
} put_event;

typedef enum {
    INITIAL,
    PREPARE,
    COMMIT,
    WAL_SYNC,
    CHECKPOINT_BARRIER,
    LEAF_WRITE,
    LEAF_SYNC,
    META_WRITE,
    META_SYNC,
    STAGE_COUNT
} crash_stage;

static const char *const stage_names[] = {"Before first write",
                                          "After WAL prepare",
                                          "After WAL commit",
                                          "After WAL sync",
                                          "After checkpoint WAL barrier",
                                          "After snapshot leaf write",
                                          "After snapshot leaf sync",
                                          "After checkpoint metadata write",
                                          "After checkpoint metadata sync"};

typedef struct {
    size_t points, scenarios, passed, unacknowledged, tears;
} stage_results;

typedef struct {
    cp_kv rows[KEYS];
    size_t count, next;
} expected_scan;

static int compare_row(uint64_t key, uint64_t value, void *context) {
    expected_scan *scan = context;
    if (scan->next == scan->count || scan->rows[scan->next].key != key ||
        scan->rows[scan->next].value != value)
        return 0;
    ++scan->next;
    return 1;
}

static int check_state(cp_store *store, const put_event *puts, size_t count) {
    uint64_t values[KEYS] = {0};
    unsigned char present[KEYS] = {0};
    for (size_t i = 0; i < count; ++i) {
        values[puts[i].key] = puts[i].value;
        present[puts[i].key] = 1;
    }
    expected_scan scan = {0};
    for (uint64_t key = 0; key < KEYS; ++key) {
        uint64_t value;
        cp_status status = cp_store_get(store, key, &value);
        if (!present[key]) {
            if (status != CP_E_RANGE)
                return 0;
        } else {
            if (status != CP_OK || value != values[key])
                return 0;
            scan.rows[scan.count++] = (cp_kv){key, values[key]};
        }
    }
    return cp_store_operation_count(store) == count &&
           cp_store_scan(store, 0, UINT64_MAX, compare_row, &scan) == CP_OK &&
           scan.next == scan.count;
}

static cp_status build_workload(cp_store *store, const cp_sim_dev *sim, put_event *puts,
                                size_t *checkpoints) {
    size_t checkpoint = 0;
    for (size_t i = 0; i < PUTS; ++i) {
        uint64_t key = i < KEYS ? i : i % 2;
        uint64_t value = i < KEYS ? i * 17 + 5 : PUTS - i;
        cp_status status = cp_store_put(store, key, value);
        if (status != CP_OK)
            return status;
        puts[i] = (put_event){key, value, cp_sim_trace_len(sim)};
        if (i + 1 == KEYS || i + 1 == KEYS + 4 || i + 1 == PUTS) {
            status = cp_store_checkpoint(store);
            if (status != CP_OK)
                return status;
            checkpoints[checkpoint++] = cp_sim_trace_len(sim);
        }
    }
    return CP_OK;
}

static crash_stage stage_at(const cp_sim_dev *sim, size_t point, size_t acked,
                            const put_event *puts, size_t count, const size_t *checkpoints,
                            size_t checkpoint_count) {
    if (!point)
        return INITIAL;
    if (acked && point == puts[acked - 1].end)
        return WAL_SYNC;
    if (acked < count && point + 2 == puts[acked].end)
        return PREPARE;
    if (acked < count && point + 1 == puts[acked].end)
        return COMMIT;
    for (size_t i = 0; i < checkpoint_count; ++i) {
        if (point == checkpoints[i])
            return META_SYNC;
        if (point + 1 == checkpoints[i])
            return META_WRITE;
    }
    if (cp_sim_trace_at(sim, point - 1)->kind == CP_OP_WRITE)
        return LEAF_WRITE;
    if (cp_sim_trace_at(sim, point - 2)->kind == CP_OP_WRITE)
        return LEAF_SYNC;
    return CHECKPOINT_BARRIER;
}

static void print_failure(const cp_sim_dev *sim, const cp_crash_spec *spec, crash_stage stage,
                          const char *step, size_t expected) {
    fprintf(stderr,
            "first failing schedule: point=%llu stage=%s policy=%d seed=%llu "
            "window=%u tear=%d expected_puts=%zu step=%s\n",
            (unsigned long long)spec->crash_point, stage_names[stage], (int)spec->policy,
            (unsigned long long)spec->seed, (unsigned)spec->reorder_window, spec->tear_last_write,
            expected, step);
    size_t first = spec->crash_point > 64 ? (size_t)spec->crash_point - 64 : 0;
    for (size_t i = first; i < spec->crash_point; ++i) {
        const cp_trace_op *op = cp_sim_trace_at(sim, i);
        if (op->kind == CP_OP_WRITE)
            fprintf(stderr, "  %zu WRITE off=%llu len=%u\n", i, (unsigned long long)op->off,
                    (unsigned)op->len);
        else
            fprintf(stderr, "  %zu SYNC\n", i);
    }
}

static const char recovery_corruption[] = "recovery reported corruption";
static const char recovered_mismatch[] = "check recovered state";

static const char *run_schedule(const cp_sim_dev *sim, const cp_crash_spec *spec,
                                const put_event *puts, size_t expected) {
    cp_blockdev *image = NULL;
    cp_store *recovered = NULL;
    const char *failure = NULL;
    cp_status status = cp_sim_crash_image(sim, spec, &image);
    if (status != CP_OK)
        failure = "construct crash image";
    else if ((status = cp_store_open(image, 8, &recovered)) != CP_OK)
        failure = status == CP_E_CORRUPT ? recovery_corruption : "open crash image";
    else if (!check_state(recovered, puts, expected))
        failure = recovered_mismatch;
    else if (cp_store_recover(recovered) != CP_OK)
        failure = "repeat recovery";
    else if (!check_state(recovered, puts, expected))
        failure = "check repeated recovery";
    cp_store_close(recovered);
    cp_dev_close(image);
    return failure;
}

typedef enum { COMMIT_FIRST, SKIP_SYNC, EARLY_TRUNCATION, EARLY_META, MUTANT_COUNT } mutation;

static const char *const mutant_names[] = {"commit before prepare", "skipped WAL sync",
                                           "early truncation", "metadata before snapshot pages"};

typedef struct {
    cp_blockdev *inner;
    cp_sim_dev *sim;
    mutation kind;
    size_t crash_at, deferred_len;
    uint64_t deferred_off;
    uint8_t deferred[CP_PAGE_SIZE];
} broken_device;

static cp_status broken_read(cp_blockdev *dev, uint64_t off, void *buf, size_t len) {
    return cp_dev_read(((broken_device *)dev->ctx)->inner, off, buf, len);
}
static cp_status broken_size(cp_blockdev *dev, uint64_t *size) {
    return cp_dev_size(((broken_device *)dev->ctx)->inner, size);
}

static cp_status broken_write(cp_blockdev *dev, uint64_t off, const void *buf, size_t len) {
    broken_device *broken = dev->ctx;
    int leaf = off >= CP_SNAPSHOT_BASE_A && len == CP_PAGE_SIZE;
    if ((broken->kind == COMMIT_FIRST && off == CP_PAGE_SIZE) ||
        (broken->kind == EARLY_META && leaf)) {
        if (broken->deferred_len || len > sizeof broken->deferred)
            return CP_E_IO;
        memcpy(broken->deferred, buf, len);
        broken->deferred_len = len;
        broken->deferred_off = off;
        return CP_OK;
    }
    if (broken->kind == EARLY_TRUNCATION && leaf && !broken->crash_at) {
        uint8_t zero[CP_SECTOR_SIZE] = {0};
        cp_status status = cp_dev_write(broken->inner, CP_PAGE_SIZE, zero, sizeof zero);
        if (status == CP_OK)
            status = cp_dev_sync(broken->inner);
        if (status != CP_OK)
            return status;
        broken->crash_at = cp_sim_trace_len(broken->sim);
    }
    cp_status status = cp_dev_write(broken->inner, off, buf, len);
    if (status == CP_OK && broken->kind == EARLY_META && off == CP_PAGE_SIZE &&
        broken->deferred_len) {
        /* Publish metadata and let the next prepare reuse a live WAL slot
           before the deferred snapshot page reaches the device. */
        broken->crash_at = cp_sim_trace_len(broken->sim);
        status = cp_dev_write(broken->inner, broken->deferred_off, broken->deferred,
                              broken->deferred_len);
        broken->deferred_len = 0;
    }
    return status;
}

static cp_status broken_sync(cp_blockdev *dev) {
    broken_device *broken = dev->ctx;
    if (broken->kind == SKIP_SYNC)
        return CP_OK;
    cp_status status = cp_dev_sync(broken->inner);
    if (status == CP_OK && broken->kind == COMMIT_FIRST && broken->deferred_len) {
        status = cp_dev_write(broken->inner, broken->deferred_off, broken->deferred,
                              broken->deferred_len);
        broken->deferred_len = 0;
    }
    return status;
}

static int catch_mutant(mutation kind) {
    const cp_blockdev_ops ops = {broken_read, broken_write, broken_sync, broken_size, NULL};
    cp_sim_dev *sim = NULL;
    cp_blockdev *dev = NULL;
    cp_store *store = NULL;
    if (cp_sim_dev_create(DEVICE_BYTES, &sim, &dev) != CP_OK)
        return 0;
    broken_device broken = {.inner = dev, .sim = sim, .kind = kind};
    cp_blockdev wrapper = {&ops, &broken};
    put_event workload[CP_WAL_SLOTS + 1];
    size_t acked = kind == EARLY_META ? CP_WAL_SLOTS : 1;
    cp_status status = cp_store_open(&wrapper, 8, &store);
    for (size_t i = 0; i < acked && status == CP_OK; ++i) {
        workload[i] = (put_event){0, i + 1, 0};
        status = cp_store_put(store, 0, i + 1);
    }
    int live_ok = status == CP_OK && check_state(store, workload, acked);
    if (status == CP_OK && kind == EARLY_TRUNCATION)
        status = cp_store_checkpoint(store);
    if (status == CP_OK && kind == EARLY_META)
        status = cp_store_put(store, 0, acked + 1);
    if (kind == COMMIT_FIRST || kind == SKIP_SYNC)
        broken.crash_at = cp_sim_trace_len(sim);
    cp_crash_spec spec = {
        broken.crash_at, kind == EARLY_META ? CP_UNSYNCED_KEEP_ALL : CP_UNSYNCED_DROP_ALL, 1, 0, 0};
    const char *failure = status == CP_OK && live_ok && broken.crash_at
                              ? run_schedule(sim, &spec, workload, acked)
                              : NULL;
    int caught =
        failure == recovered_mismatch || (kind == EARLY_META && failure == recovery_corruption);
    printf("mutant %s: %s (trace boundary %zu)\n", mutant_names[kind],
           caught ? "caught" : "not caught", broken.crash_at);
    cp_store_close(store);
    cp_dev_close(dev);
    cp_sim_dev_destroy(sim);
    return caught;
}

static cp_status build_wrap_workload(cp_store *store, const cp_sim_dev *sim, put_event *workload,
                                     size_t count, size_t *checkpoint_end) {
    for (size_t i = 0; i < count; ++i) {
        uint64_t key = i % KEYS;
        cp_status status = cp_store_put(store, key, i + 1);
        if (status != CP_OK)
            return status;
        size_t end = cp_sim_trace_len(sim);
        workload[i] = (put_event){key, i + 1, end};
        if (i == CP_WAL_SLOTS)
            *checkpoint_end = end - 3;
    }
    const cp_trace_op *first_reused = cp_sim_trace_at(sim, *checkpoint_end);
    if (*checkpoint_end < 2)
        return CP_E_CORRUPT;
    const cp_trace_op *publication = cp_sim_trace_at(sim, *checkpoint_end - 2);
    if (!publication || publication->kind != CP_OP_WRITE || publication->off != CP_SNAPSHOT_META_B)
        return CP_E_CORRUPT;
    return first_reused && first_reused->kind == CP_OP_WRITE && first_reused->off == CP_PAGE_SIZE
               ? CP_OK
               : CP_E_CORRUPT;
}

static size_t sweep(const cp_sim_dev *sim, size_t first, const put_event *workload, size_t count,
                    const size_t *checkpoints, size_t checkpoint_count, stage_results *results) {
    /* Subset seeds 1..4 retain both, commit only, prepare only, or neither
       when the pending writes are a prepare/commit pair. */
    const cp_crash_spec schedules[] = {
        {0, CP_UNSYNCED_DROP_ALL, 1, 1, 0}, {0, CP_UNSYNCED_KEEP_ALL, 1, 1, 0},
        {0, CP_UNSYNCED_KEEP_ALL, 1, 0, 0}, {0, CP_UNSYNCED_SUBSET, 1, 0, 0},
        {0, CP_UNSYNCED_SUBSET, 2, 0, 0},   {0, CP_UNSYNCED_SUBSET, 3, 0, 0},
        {0, CP_UNSYNCED_SUBSET, 4, 0, 0}};
    const size_t base_schedules = sizeof schedules / sizeof schedules[0];
    size_t points = cp_sim_trace_len(sim) + 1, violations = 0, acked = 0;
    while (acked < count && workload[acked].end < first)
        ++acked;
    for (size_t point = first; point < points; ++point) {
        if (acked < count && workload[acked].end == point)
            ++acked;
        crash_stage stage =
            stage_at(sim, point, acked, workload, count, checkpoints, checkpoint_count);
        stage_results *row = &results[stage];
        ++row->points;
        /* Seeds 1..7 cover all seven sector-boundary cuts for retained pages. */
        size_t cuts =
            stage == LEAF_WRITE || stage == META_WRITE ? CP_PAGE_SIZE / CP_SECTOR_SIZE - 1 : 0;
        for (size_t i = 0; i < base_schedules + cuts; ++i) {
            cp_crash_spec spec = i < base_schedules ? schedules[i]
                                                    : (cp_crash_spec){0, CP_UNSYNCED_KEEP_ALL,
                                                                      i - base_schedules + 1, 0, 1};
            spec.crash_point = point;
            int extra = stage == COMMIT && (spec.policy == CP_UNSYNCED_KEEP_ALL ||
                                            (spec.policy == CP_UNSYNCED_SUBSET && spec.seed == 1));
            const char *failure = run_schedule(sim, &spec, workload, acked + (size_t)extra);
            ++row->scenarios;
            row->tears += (size_t)spec.tear_last_write;
            if (failure) {
                if (!violations)
                    print_failure(sim, &spec, stage, failure, acked + (size_t)extra);
                ++violations;
            } else {
                ++row->passed;
                row->unacknowledged += (size_t)extra;
            }
        }
    }

    return violations;
}

int main(int argc, char **argv) {
    int broken_demo = 0, table = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--broken-demo") == 0 || strcmp(argv[i], "--mutants") == 0)
            broken_demo = 1;
        else if (strcmp(argv[i], "--table") == 0)
            table = 1;
        else {
            fprintf(stderr, "usage: crashpad-explore [--table] [--mutants]\n");
            return 1;
        }
    }

    cp_sim_dev *sim = NULL;
    cp_blockdev *dev = NULL;
    cp_store *store = NULL;
    put_event workload[PUTS];
    size_t checkpoints[CHECKPOINTS];
    cp_status status = cp_sim_dev_create(DEVICE_BYTES, &sim, &dev);
    if (status == CP_OK)
        status = cp_store_open(dev, 8, &store);
    if (status == CP_OK)
        status = build_workload(store, sim, workload, checkpoints);
    cp_store_close(store);
    cp_dev_close(dev);
    if (status != CP_OK) {
        fprintf(stderr, "explorer workload failed: %d\n", status);
        cp_sim_dev_destroy(sim);
        return 1;
    }

    stage_results results[STAGE_COUNT] = {0};
    size_t violations = sweep(sim, 0, workload, PUTS, checkpoints, CHECKPOINTS, results);
    cp_sim_dev_destroy(sim);

    enum { WRAP_PUTS = CP_WAL_SLOTS + 3 };
    put_event wrap[WRAP_PUTS];
    size_t checkpoint_end = 0;
    sim = NULL;
    dev = NULL;
    store = NULL;
    status = cp_sim_dev_create(DEVICE_BYTES, &sim, &dev);
    if (status == CP_OK)
        status = cp_store_open(dev, 8, &store);
    if (status == CP_OK)
        status = build_wrap_workload(store, sim, wrap, WRAP_PUTS, &checkpoint_end);
    cp_store_close(store);
    cp_dev_close(dev);
    if (status != CP_OK) {
        fprintf(stderr, "explorer wrap workload failed: %d\n", status);
        cp_sim_dev_destroy(sim);
        return 1;
    }
    violations +=
        sweep(sim, wrap[CP_WAL_SLOTS - 2].end, wrap, WRAP_PUTS, &checkpoint_end, 1, results);
    cp_sim_dev_destroy(sim);

    size_t points = 0, cases = 0;
    for (size_t i = 0; i < STAGE_COUNT; ++i) {
        points += results[i].points;
        cases += results[i].scenarios;
    }

    if (table) {
        puts("| Crash point | Boundaries | Schedules | Torn-page schedules | Passed | Extra "
             "unacknowledged put recovered |");
        puts("|---|---:|---:|---:|---:|---:|");
        for (size_t i = 0; i < STAGE_COUNT; ++i) {
            stage_results row = results[i];
            printf("| %s | %zu | %zu | %zu | %zu | %zu |\n", stage_names[i], row.points,
                   row.scenarios, row.tears, row.passed, row.unacknowledged);
        }
    }
    printf("crash points=%zu scenarios=%zu violations=%zu workload_puts=%u wrap_puts=%u\n", points,
           cases, violations, (unsigned)PUTS, (unsigned)WRAP_PUTS);
    size_t caught = 0;
    if (broken_demo) {
        for (mutation kind = COMMIT_FIRST; kind < MUTANT_COUNT; ++kind)
            caught += (size_t)catch_mutant(kind);
        printf("mutants caught: %zu/%u\n", caught, (unsigned)MUTANT_COUNT);
    }
    return violations || (broken_demo && caught != MUTANT_COUNT) ? 2 : 0;
}
