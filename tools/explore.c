#include "crashpad/store.h"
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
                            const put_event *puts, const size_t *checkpoints) {
    if (!point)
        return INITIAL;
    if (acked && point == puts[acked - 1].end)
        return WAL_SYNC;
    if (acked < PUTS && point + 2 == puts[acked].end)
        return PREPARE;
    if (acked < PUTS && point + 1 == puts[acked].end)
        return COMMIT;
    for (size_t i = 0; i < CHECKPOINTS; ++i) {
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
    for (size_t i = 0; i < spec->crash_point; ++i) {
        const cp_trace_op *op = cp_sim_trace_at(sim, i);
        if (op->kind == CP_OP_WRITE)
            fprintf(stderr, "  %zu WRITE off=%llu len=%u\n", i, (unsigned long long)op->off,
                    (unsigned)op->len);
        else
            fprintf(stderr, "  %zu SYNC\n", i);
    }
}

static const char *run_schedule(const cp_sim_dev *sim, const cp_crash_spec *spec,
                                const put_event *puts, size_t expected) {
    cp_blockdev *image = NULL;
    cp_store *recovered = NULL;
    const char *failure = NULL;
    if (cp_sim_crash_image(sim, spec, &image) != CP_OK)
        failure = "construct crash image";
    else if (cp_store_open(image, 8, &recovered) != CP_OK)
        failure = "open crash image";
    else if (!check_state(recovered, puts, expected))
        failure = "check recovered state";
    else if (cp_store_recover(recovered) != CP_OK)
        failure = "repeat recovery";
    else if (!check_state(recovered, puts, expected))
        failure = "check repeated recovery";
    cp_store_close(recovered);
    cp_dev_close(image);
    return failure;
}

typedef struct {
    cp_blockdev *inner;
    int dropped_prepare;
} broken_device;

static cp_status broken_read(cp_blockdev *dev, uint64_t off, void *buf, size_t len) {
    return cp_dev_read(((broken_device *)dev->ctx)->inner, off, buf, len);
}
static cp_status broken_write(cp_blockdev *dev, uint64_t off, const void *buf, size_t len) {
    broken_device *broken = dev->ctx;
    if (!broken->dropped_prepare) {
        broken->dropped_prepare = 1;
        return CP_OK;
    }
    return cp_dev_write(broken->inner, off, buf, len);
}
static cp_status broken_sync(cp_blockdev *dev) {
    return cp_dev_sync(((broken_device *)dev->ctx)->inner);
}
static cp_status broken_size(cp_blockdev *dev, uint64_t *size) {
    return cp_dev_size(((broken_device *)dev->ctx)->inner, size);
}

static int broken_wal_demo(void) {
    const cp_blockdev_ops ops = {broken_read, broken_write, broken_sync, broken_size, NULL};
    cp_sim_dev *sim = NULL;
    cp_blockdev *dev = NULL, *image = NULL;
    cp_store *store = NULL, *recovered = NULL;
    if (cp_sim_dev_create(DEVICE_BYTES, &sim, &dev) != CP_OK)
        return 0;
    broken_device broken = {dev, 0};
    cp_blockdev wrapper = {&ops, &broken};
    const put_event put = {0, 9001, 0};
    cp_status status = cp_store_open(&wrapper, 8, &store);
    if (status == CP_OK)
        status = cp_store_put(store, put.key, put.value);
    cp_crash_spec spec = {cp_sim_trace_len(sim), CP_UNSYNCED_DROP_ALL, 1, 0, 0};
    if (status == CP_OK)
        status = cp_sim_crash_image(sim, &spec, &image);
    if (status == CP_OK)
        status = cp_store_open(image, 8, &recovered);
    int caught = status == CP_OK && broken.dropped_prepare && check_state(store, &put, 1) &&
                 check_state(recovered, &put, 0) && !check_state(recovered, &put, 1);
    printf("broken WAL acknowledged-key violations=%d (expected 1)\n", caught);
    cp_store_close(recovered);
    cp_store_close(store);
    cp_dev_close(image);
    cp_dev_close(dev);
    cp_sim_dev_destroy(sim);
    return caught;
}

int main(int argc, char **argv) {
    int broken_demo = 0, table = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--broken-demo") == 0)
            broken_demo = 1;
        else if (strcmp(argv[i], "--table") == 0)
            table = 1;
        else {
            fprintf(stderr, "usage: crashpad-explore [--table] [--broken-demo]\n");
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

    /* Subset seeds 1..4 retain both, commit only, prepare only, or neither
       when the pending writes are a prepare/commit pair. */
    const cp_crash_spec schedules[] = {
        {0, CP_UNSYNCED_DROP_ALL, 1, 1, 0}, {0, CP_UNSYNCED_KEEP_ALL, 1, 1, 0},
        {0, CP_UNSYNCED_KEEP_ALL, 1, 0, 0}, {0, CP_UNSYNCED_SUBSET, 1, 0, 0},
        {0, CP_UNSYNCED_SUBSET, 2, 0, 0},   {0, CP_UNSYNCED_SUBSET, 3, 0, 0},
        {0, CP_UNSYNCED_SUBSET, 4, 0, 0}};
    const size_t base_schedules = sizeof schedules / sizeof schedules[0];
    stage_results results[STAGE_COUNT] = {0};
    size_t points = cp_sim_trace_len(sim) + 1, violations = 0, cases = 0, acked = 0;
    for (size_t point = 0; point < points; ++point) {
        if (acked < PUTS && workload[acked].end == point)
            ++acked;
        crash_stage stage = stage_at(sim, point, acked, workload, checkpoints);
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
            ++cases;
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
    printf("crash points=%zu scenarios=%zu violations=%zu workload_puts=%u checkpoints=%u\n",
           points, cases, violations, (unsigned)PUTS, (unsigned)CHECKPOINTS);
    cp_sim_dev_destroy(sim);
    return violations || (broken_demo && !broken_wal_demo()) ? 2 : 0;
}
