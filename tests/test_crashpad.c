#include "crashpad/store.h"
#include "crashpad/pager.h"
#include <assert.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <process.h>
#define CP_TEST_PID _getpid()
#else
#include <unistd.h>
#define CP_TEST_PID getpid()
#endif
#undef assert
#define assert(condition)                                                                          \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #condition, __FILE__, __LINE__);         \
            abort();                                                                               \
        }                                                                                          \
    } while (0)
static int count_cb(uint64_t k, uint64_t v, void *p) {
    (void)k;
    (void)v;
    (*(size_t *)p)++;
    return 1;
}
typedef struct {
    cp_blockdev *inner;
    int fail_write_at, writes, fail_sync, syncs, fail_read_at, reads, partial_read;
} fail_dev_ctx;
static cp_status fail_read(cp_blockdev *d, uint64_t o, void *b, size_t n) {
    fail_dev_ctx *c = d->ctx;
    c->reads++;
    if (c->partial_read && c->fail_read_at == c->reads) {
        size_t partial = n >= CP_SECTOR_SIZE ? CP_SECTOR_SIZE : n;
        (void)cp_dev_read(c->inner, o, b, partial);
        return CP_E_IO;
    }
    return cp_dev_read(c->inner, o, b, n);
}
static cp_status fail_write(cp_blockdev *d, uint64_t o, const void *b, size_t n) {
    fail_dev_ctx *c = d->ctx;
    c->writes++;
    if (c->fail_write_at == c->writes)
        return CP_E_IO;
    return cp_dev_write(c->inner, o, b, n);
}
static cp_status fail_sync(cp_blockdev *d) {
    fail_dev_ctx *c = d->ctx;
    c->syncs++;
    if (c->fail_sync == c->syncs)
        return CP_E_IO;
    return cp_dev_sync(c->inner);
}
static cp_status fail_size(cp_blockdev *d, uint64_t *out) {
    return cp_dev_size(((fail_dev_ctx *)d->ctx)->inner, out);
}
static void fail_close(cp_blockdev *d) { (void)d; }
static const cp_blockdev_ops fail_ops = {fail_read, fail_write, fail_sync, fail_size, fail_close};
typedef struct {
    uint64_t bytes;
} noop_dev_ctx;
static cp_status noop_read(cp_blockdev *d, uint64_t o, void *b, size_t n) {
    noop_dev_ctx *c = d->ctx;
    if (o > c->bytes || n > c->bytes - o)
        return CP_E_RANGE;
    memset(b, 0, n);
    return CP_OK;
}
static cp_status noop_write(cp_blockdev *d, uint64_t o, const void *b, size_t n) {
    (void)b;
    noop_dev_ctx *c = d->ctx;
    return o <= c->bytes && n <= c->bytes - o ? CP_OK : CP_E_RANGE;
}
static cp_status noop_sync(cp_blockdev *d) {
    (void)d;
    return CP_OK;
}
static cp_status noop_size(cp_blockdev *d, uint64_t *out) {
    *out = ((noop_dev_ctx *)d->ctx)->bytes;
    return CP_OK;
}
static void noop_close(cp_blockdev *d) {
    if (d) {
        free(d->ctx);
        free(d);
    }
}
static const cp_blockdev_ops noop_ops = {noop_read, noop_write, noop_sync, noop_size, noop_close};
static void test_wal_io_failures(void) {
    for (int failure = 1; failure <= 3; failure++) {
        cp_sim_dev *sim;
        cp_blockdev *inner;
        assert(cp_sim_dev_create(16u * 1024u * 1024u, &sim, &inner) == CP_OK);
        fail_dev_ctx ctx = {inner, 0, 0, 0, 0};
        cp_blockdev wrapped = {&fail_ops, &ctx};
        cp_store *s;
        assert(cp_store_open(&wrapped, 4, &s) == CP_OK);
        if (failure == 1)
            ctx.fail_write_at = 1;
        else if (failure == 2)
            ctx.fail_write_at = 2;
        else
            ctx.fail_sync = 1;
        assert(cp_store_put(s, 41, 410) == CP_E_IO);
        assert(cp_store_put(s, 42, 420) == CP_E_IO);
        ctx.fail_write_at = 0;
        ctx.fail_sync = 0;
        assert(cp_store_recover(s) == CP_OK);
        uint64_t value = 0;
        cp_status found = cp_store_get(s, 41, &value);
        assert(found == CP_OK || found == CP_E_RANGE);
        assert(cp_store_put(s, 42, 420) == CP_OK);
        assert(cp_store_get(s, 42, &value) == CP_OK && value == 420);
        cp_store_close(s);
        assert(cp_store_open(&wrapped, 4, &s) == CP_OK);
        assert(cp_store_get(s, 42, &value) == CP_OK && value == 420);
        cp_store_close(s);
        cp_sim_dev_destroy(sim);
        cp_dev_close(inner);
    }
}
static void test_checkpoint_metadata_failures(void) {
    for (int failure = 1; failure <= 2; failure++) {
        cp_sim_dev *sim;
        cp_blockdev *inner;
        assert(cp_sim_dev_create(16u * 1024u * 1024u, &sim, &inner) == CP_OK);
        fail_dev_ctx ctx = {0};
        ctx.inner = inner;
        cp_blockdev wrapped = {&fail_ops, &ctx};
        cp_store *s;
        assert(cp_store_open(&wrapped, 4, &s) == CP_OK);
        assert(cp_store_put(s, 7, 70) == CP_OK);
        if (failure == 1)
            ctx.fail_write_at = 4;
        else
            ctx.fail_sync = 4;
        assert(cp_store_checkpoint(s) == CP_E_IO);
        assert(cp_store_put(s, 8, 80) == CP_E_IO);
        assert(cp_store_checkpoint(s) == CP_E_IO);
        ctx.fail_write_at = 0;
        ctx.fail_sync = 0;
        assert(cp_store_recover(s) == CP_OK);
        uint64_t value = 0;
        assert(cp_store_get(s, 7, &value) == CP_OK && value == 70);
        assert(cp_store_put(s, 8, 80) == CP_OK);
        cp_store_close(s);
        assert(cp_store_open(&wrapped, 4, &s) == CP_OK);
        assert(cp_store_get(s, 7, &value) == CP_OK && value == 70);
        assert(cp_store_get(s, 8, &value) == CP_OK && value == 80);
        cp_store_close(s);
        cp_sim_dev_destroy(sim);
        cp_dev_close(inner);
    }
}
static void test_recovery_read_failures(void) {
    for (int with_snapshot = 0; with_snapshot <= 1; ++with_snapshot) {
        cp_sim_dev *sim;
        cp_blockdev *inner;
        assert(cp_sim_dev_create(16u * 1024u * 1024u, &sim, &inner) == CP_OK);
        fail_dev_ctx ctx = {0};
        ctx.inner = inner;
        ctx.partial_read = 1;
        cp_blockdev wrapped = {&fail_ops, &ctx};
        cp_store *store;
        assert(cp_store_open(&wrapped, 4, &store) == CP_OK);
        assert(cp_store_put(store, 7, 70) == CP_OK);
        if (with_snapshot)
            assert(cp_store_checkpoint(store) == CP_OK);
        /* Snapshot metadata/leaf, or WAL prepare/commit after the metadata probes. */
        int first = with_snapshot ? 2 : 3;
        for (int read = first; read <= first + 1; ++read) {
            cp_store *opened = NULL;
            ctx.fail_read_at = ctx.reads + read;
            assert(cp_store_open(&wrapped, 4, &opened) == CP_E_IO && !opened);
            ctx.fail_read_at = ctx.reads + read;
            assert(cp_store_recover(store) == CP_E_IO);
            uint64_t value;
            assert(cp_store_operation_count(store) == 1);
            assert(cp_store_get(store, 7, &value) == CP_OK && value == 70);
            ctx.fail_read_at = 0;
            assert(cp_store_recover(store) == CP_OK);
            assert(cp_store_get(store, 7, &value) == CP_OK && value == 70);
        }
        cp_store_close(store);
        cp_dev_close(inner);
        cp_sim_dev_destroy(sim);
    }
}

static void test_checkpoint_recovery_before_wal_reuse(void) {
    for (int reopen = 0; reopen <= 1; ++reopen) {
        cp_sim_dev *sim;
        cp_blockdev *inner, *image;
        assert(cp_sim_dev_create(16u * 1024u * 1024u, &sim, &inner) == CP_OK);
        fail_dev_ctx ctx = {0};
        ctx.inner = inner;
        cp_blockdev wrapped = {&fail_ops, &ctx};
        cp_store *store;
        assert(cp_store_open(&wrapped, 4, &store) == CP_OK);
        assert(cp_store_put(store, 7, 70) == CP_OK);
        ctx.fail_sync = ctx.syncs + 3; /* WAL barrier, leaf sync, metadata sync. */
        assert(cp_store_checkpoint(store) == CP_E_IO);
        ctx.fail_sync = ctx.syncs + 1;
        if (reopen) {
            cp_store_close(store);
            store = NULL;
            assert(cp_store_open(&wrapped, 4, &store) == CP_E_IO && !store);
            assert(cp_store_open(&wrapped, 4, &store) == CP_OK);
        } else {
            assert(cp_store_recover(store) == CP_E_IO);
            assert(cp_store_put(store, 8, 80) == CP_E_IO);
            assert(cp_store_recover(store) == CP_OK);
        }
        size_t start = cp_sim_trace_len(sim);
        assert(cp_store_put(store, 8, 80) == CP_OK);
        /* Retain the next prepare that overwrites tx 0 after checkpoint recovery. */
        cp_crash_spec spec = {start + 1, CP_UNSYNCED_KEEP_ALL, 1, 0, 0};
        assert(cp_sim_crash_image(sim, &spec, &image) == CP_OK);
        cp_store *recovered;
        assert(cp_store_open(image, 4, &recovered) == CP_OK);
        uint64_t value;
        assert(cp_store_get(recovered, 7, &value) == CP_OK && value == 70);
        assert(cp_store_get(recovered, 8, &value) == CP_E_RANGE);
        cp_store_close(recovered);
        cp_dev_close(image);
        cp_store_close(store);
        cp_dev_close(inner);
        cp_sim_dev_destroy(sim);
    }
}

static void test_empty_checkpoint_file(void) {
    const char *path = "test-empty-checkpoint.db";
    cp_blockdev *dev;
    cp_store *store;
    assert(cp_file_dev_open(path, 1, &dev) == CP_OK);
    assert(cp_store_open(dev, 4, &store) == CP_OK);
    assert(cp_store_checkpoint(store) == CP_OK);
    assert(cp_store_put(store, 7, 70) == CP_OK);
    cp_store_close(store);
    cp_dev_close(dev);

    assert(cp_file_dev_open(path, 0, &dev) == CP_OK);
    assert(cp_store_open(dev, 4, &store) == CP_OK);
    uint64_t value;
    assert(cp_store_operation_count(store) == 1);
    assert(cp_store_get(store, 7, &value) == CP_OK && value == 70);
    cp_store_close(store);
    cp_dev_close(dev);
    remove(path);
}

static void test_wal_capacity_reclamation(void) {
    cp_blockdev *d = calloc(1, sizeof(*d));
    noop_dev_ctx *ctx = calloc(1, sizeof(*ctx));
    assert(d && ctx);
    ctx->bytes = 16u * 1024u * 1024u;
    d->ops = &noop_ops;
    d->ctx = ctx;
    cp_store *s;
    assert(cp_store_open(d, 8, &s) == CP_OK);
    for (uint64_t i = 0; i < 4096; i++)
        assert(cp_store_put(s, i, i + 9) == CP_OK);
    assert(cp_store_put(s, 5000, 1) == CP_E_RANGE);
    assert(cp_store_checkpoint(s) == CP_OK);
    assert(cp_store_operation_count(s) == 4096);
    cp_status after_checkpoint = cp_store_put(s, 5000, 1);
    if (after_checkpoint != CP_OK)
        fprintf(stderr, "post-checkpoint WAL put status=%d\n", after_checkpoint);
    assert(after_checkpoint == CP_OK);
    uint64_t value = 0;
    assert(cp_store_get(s, 5000, &value) == CP_OK && value == 1);
    cp_store_close(s);
    cp_dev_close(d);
}
typedef struct {
    cp_coordinator *c;
    uint64_t start;
    cp_status status;
} writer_arg;
static void *writer_thread(void *context) {
    writer_arg *a = context;
    a->status = CP_OK;
    for (uint64_t i = 0; i < 16; i++)
        if (cp_coordinator_put(a->c, a->start + i, a->start + i * 3) != CP_OK) {
            a->status = CP_E_IO;
            break;
        }
    return NULL;
}
typedef struct {
    cp_kv rows[32];
    size_t count, stop_after;
} scan_capture;

static int capture_scan_row(uint64_t key, uint64_t value, void *context) {
    scan_capture *capture = context;
    assert(capture->count < sizeof capture->rows / sizeof capture->rows[0]);
    capture->rows[capture->count++] = (cp_kv){key, value};
    return capture->count != capture->stop_after;
}

typedef struct {
    cp_coordinator *coordinator;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    pthread_t caller;
    int entered, release, writer_done;
    uint64_t first_key, written_key;
    size_t count;
    cp_status scan_status, write_status;
} scan_gate;

static int gated_scan_cb(uint64_t key, uint64_t value, void *context) {
    scan_gate *gate = context;
    uint64_t current;
    assert(pthread_equal(pthread_self(), gate->caller));
    assert(cp_coordinator_get(gate->coordinator, key, &current) == CP_OK);
    assert(current == value);
    pthread_mutex_lock(&gate->mutex);
    if (!gate->entered) {
        gate->entered = 1;
        gate->first_key = key;
        pthread_cond_broadcast(&gate->changed);
        while (!gate->release)
            pthread_cond_wait(&gate->changed, &gate->mutex);
    }
    ++gate->count;
    pthread_mutex_unlock(&gate->mutex);
    return 1;
}

static void *scan_thread(void *context) {
    scan_gate *gate = context;
    gate->caller = pthread_self();
    gate->scan_status = cp_coordinator_scan(gate->coordinator, 0, 100, gated_scan_cb, gate);
    return NULL;
}

static void *scan_writer_thread(void *context) {
    scan_gate *gate = context;
    uint64_t key = 1000;
    size_t shard = cp_coordinator_shard_for(gate->coordinator, gate->first_key);
    while (cp_coordinator_shard_for(gate->coordinator, key) != shard)
        ++key;
    gate->written_key = key;
    gate->write_status = cp_coordinator_put(gate->coordinator, key, 987654);
    pthread_mutex_lock(&gate->mutex);
    gate->writer_done = 1;
    pthread_cond_broadcast(&gate->changed);
    pthread_mutex_unlock(&gate->mutex);
    return NULL;
}

static void test_parallel_scan(void) {
    char dir[80];
    snprintf(dir, sizeof dir, "coordinator-test-scan-%ld", (long)CP_TEST_PID);
    cp_coordinator *coordinator;
    assert(cp_coordinator_open(dir, 4, 8, &coordinator) == CP_OK);
    for (uint64_t key = 0; key < 32; ++key)
        assert(cp_coordinator_put(coordinator, key, key + 1) == CP_OK);
    assert(cp_coordinator_put(coordinator, UINT64_MAX, 2026) == CP_OK);

    scan_capture range = {0};
    assert(cp_coordinator_scan(coordinator, 3, 26, capture_scan_row, &range) == CP_OK);
    size_t index = 0, matching_shards = 0;
    for (size_t shard = 0; shard < 4; ++shard) {
        size_t start = index;
        for (uint64_t key = 3; key <= 26; ++key) {
            if (cp_coordinator_shard_for(coordinator, key) != shard)
                continue;
            assert(index < range.count && range.rows[index].key == key);
            assert(range.rows[index++].value == key + 1);
        }
        matching_shards += (size_t)(index > start);
    }
    assert(range.count == 24 && index == range.count && matching_shards == 4);

    scan_capture cancelled = {.stop_after = 3};
    assert(cp_coordinator_scan(coordinator, 3, 26, capture_scan_row, &cancelled) == CP_E_IO);
    assert(cancelled.count == 3);
    for (size_t i = 0; i < cancelled.count; ++i) {
        assert(cancelled.rows[i].key == range.rows[i].key);
        assert(cancelled.rows[i].value == range.rows[i].value);
    }
    scan_capture empty = {0};
    assert(cp_coordinator_scan(coordinator, 50, 80, capture_scan_row, &empty) == CP_OK);
    assert(cp_coordinator_scan(coordinator, 80, 50, capture_scan_row, &empty) == CP_OK);
    assert(empty.count == 0);
    scan_capture endpoint = {0};
    assert(cp_coordinator_scan(coordinator, UINT64_MAX, UINT64_MAX, capture_scan_row, &endpoint) ==
           CP_OK);
    assert(endpoint.count == 1 && endpoint.rows[0].key == UINT64_MAX);
    assert(endpoint.rows[0].value == 2026);

    scan_gate gate = {.coordinator = coordinator};
    assert(pthread_mutex_init(&gate.mutex, NULL) == 0);
    assert(pthread_cond_init(&gate.changed, NULL) == 0);
    pthread_t scan, writer;
    assert(pthread_create(&scan, NULL, scan_thread, &gate) == 0);
    pthread_mutex_lock(&gate.mutex);
    struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC);
    deadline.tv_sec += 10;
    while (!gate.entered)
        assert(pthread_cond_timedwait(&gate.changed, &gate.mutex, &deadline) == 0);
    assert(pthread_create(&writer, NULL, scan_writer_thread, &gate) == 0);
    while (!gate.writer_done)
        assert(pthread_cond_timedwait(&gate.changed, &gate.mutex, &deadline) == 0);
    gate.release = 1;
    pthread_cond_broadcast(&gate.changed);
    pthread_mutex_unlock(&gate.mutex);

    assert(pthread_join(scan, NULL) == 0 && gate.scan_status == CP_OK);
    assert(pthread_join(writer, NULL) == 0 && gate.write_status == CP_OK);
    assert(gate.count == 32);
    uint64_t value;
    assert(cp_coordinator_get(coordinator, gate.written_key, &value) == CP_OK);
    assert(value == 987654);
    pthread_cond_destroy(&gate.changed);
    pthread_mutex_destroy(&gate.mutex);
    cp_coordinator_close(coordinator);
}
static cp_status flush_lsn(void *ctx, uint64_t lsn) {
    uint64_t *last = ctx;
    if (lsn > *last)
        *last = lsn;
    return CP_OK;
}
static void test_buffer_pool(void) {
    cp_sim_dev *sim;
    cp_blockdev *d;
    cp_buffer_pool *p;
    cp_page *page;
    uint64_t flushed = 0;
    assert(cp_sim_dev_create(64 * 1024, &sim, &d) == CP_OK);
    assert(cp_buffer_pool_create(d, 1, flush_lsn, &flushed, &p) == CP_OK);
    assert(cp_buffer_pool_new(p, 1, CP_PAGE_BTREE_LEAF, &page) == CP_OK);
    uint64_t value = 88;
    assert(cp_page_insert_cell(page, 0, &value, sizeof value) == CP_OK);
    assert(cp_buffer_pool_mark_dirty(p, 1, 4) == CP_OK);
    assert(cp_buffer_pool_new(p, 2, CP_PAGE_BTREE_LEAF, &page) == CP_E_BUSY);
    assert(cp_buffer_pool_flush(p) == CP_E_BUSY);
    assert(cp_buffer_pool_unpin(p, 1) == CP_OK);
    assert(cp_buffer_pool_flush(p) == CP_OK && flushed == 4);
    assert(cp_buffer_pool_fetch(p, 1, &page) == CP_OK);
    const void *cell;
    uint16_t len;
    assert(cp_page_get_cell(page, 0, &cell, &len) == CP_OK && len == sizeof value &&
           *(const uint64_t *)cell == value);
    assert(cp_buffer_pool_unpin(p, 1) == CP_OK);
    cp_buffer_pool_destroy(p);
    cp_sim_dev_destroy(sim);
    cp_dev_close(d);
}
static void test_buffer_pool_partial_read(void) {
    cp_sim_dev *sim;
    cp_blockdev *inner;
    assert(cp_sim_dev_create(64 * 1024, &sim, &inner) == CP_OK);
    cp_page page;
    uint64_t first = 123, second = 456;
    cp_page_init(&page, 1, CP_PAGE_BTREE_LEAF);
    assert(cp_page_insert_cell(&page, 0, &first, sizeof first) == CP_OK);
    assert(cp_page_write(inner, 1, &page) == CP_OK);
    cp_page_init(&page, 2, CP_PAGE_BTREE_LEAF);
    assert(cp_page_insert_cell(&page, 0, &second, sizeof second) == CP_OK);
    assert(cp_page_write(inner, 2, &page) == CP_OK);
    fail_dev_ctx ctx = {0};
    ctx.inner = inner;
    ctx.fail_read_at = 2;
    ctx.partial_read = 1;
    cp_blockdev wrapped = {&fail_ops, &ctx};
    cp_buffer_pool *pool;
    cp_page *frame;
    assert(cp_buffer_pool_create(&wrapped, 1, NULL, NULL, &pool) == CP_OK);
    assert(cp_buffer_pool_fetch(pool, 1, &frame) == CP_OK);
    assert(cp_buffer_pool_unpin(pool, 1) == CP_OK);
    assert(cp_buffer_pool_fetch(pool, 2, &frame) == CP_E_IO);
    assert(cp_buffer_pool_fetch(pool, 1, &frame) == CP_OK);
    const void *cell = NULL;
    uint16_t len = 0;
    assert(cp_page_get_cell(frame, 0, &cell, &len) == CP_OK && len == sizeof first &&
           *(const uint64_t *)cell == first);
    assert(cp_buffer_pool_unpin(pool, 1) == CP_OK);
    cp_buffer_pool_destroy(pool);
    cp_sim_dev_destroy(sim);
    cp_dev_close(inner);
}
static void test_page(void) {
    cp_page p;
    cp_page_init(&p, 7, CP_PAGE_BTREE_LEAF);
    uint64_t a = 11, b = 22;
    assert(cp_page_insert_cell(&p, 0, &a, sizeof a) == CP_OK);
    assert(cp_page_insert_cell(&p, 1, &b, sizeof b) == CP_OK);
    assert(cp_page_delete_cell(&p, 0) == CP_OK);
    cp_page_compact(&p);
    cp_page_seal(&p);
    cp_status verified = cp_page_verify(&p, 7);
    if (verified != CP_OK) {
        const cp_page_header *h = cp_page_chdr(&p);
        const cp_slot *s = (const cp_slot *)(p.bytes + CP_PAGE_HEADER_SIZE);
        cp_page copy = p;
        uint32_t stored = h->checksum;
        cp_page_hdr(&copy)->checksum = 0;
        fprintf(stderr,
                "page debug: verify=%d crc=%x stored=%x magic=%x version=%u type=%u id=%llu "
                "lower=%u upper=%u n=%u slot=(%u,%u)\n",
                verified, cp_crc32c(copy.bytes, CP_PAGE_SIZE, 0), stored, h->magic, h->version,
                h->type, (unsigned long long)h->page_id, h->free_lower, h->free_upper, h->nslots,
                s->off, s->len);
    }
    assert(verified == CP_OK);
    const void *x;
    uint16_t n;
    assert(cp_page_get_cell(&p, 0, &x, &n) == CP_OK && n == 8 && *(const uint64_t *)x == 22);
    p.bytes[200] ^= 1;
    assert(cp_page_verify(&p, 7) == CP_E_CORRUPT);
    cp_page_init(&p, 8, CP_PAGE_BTREE_LEAF);
    unsigned char byte = 0;
    assert(cp_page_insert_cell(&p, 0, &byte, UINT16_MAX) == CP_E_RANGE);
    unsigned char full[CP_PAGE_SIZE] = {0};
    assert(cp_page_insert_cell(&p, 0, full,
                               (uint16_t)(CP_PAGE_SIZE - CP_PAGE_HEADER_SIZE - sizeof(cp_slot))) ==
           CP_OK);
    cp_page_seal(&p);
    assert(cp_page_verify(&p, 8) == CP_OK);
    cp_page_init(&p, 9, CP_PAGE_BTREE_LEAF);
    assert(cp_page_insert_cell(&p, 0, &a, sizeof a) == CP_OK);
    assert(cp_page_insert_cell(&p, 1, &b, sizeof b) == CP_OK);
    cp_slot first = *(cp_slot *)(p.bytes + CP_PAGE_HEADER_SIZE);
    *(cp_slot *)(p.bytes + CP_PAGE_HEADER_SIZE + sizeof(cp_slot)) = first;
    cp_page_seal(&p);
    assert(cp_page_verify(&p, 9) == CP_E_CORRUPT);
    cp_page_compact(&p);
}
static void test_tree_wal(void) {
    cp_sim_dev *sim;
    cp_blockdev *d;
    uint64_t oracle[1000];
    assert(cp_sim_dev_create(16u * 1024u * 1024u, &sim, &d) == CP_OK);
    cp_store *s;
    assert(cp_store_open(d, 8, &s) == CP_OK);
    for (uint64_t i = 0; i < 1000; i++) {
        uint64_t key = (i * 7919) % 1000, value = i + 10;
        oracle[key] = value;
        assert(cp_store_put(s, key, value) == CP_OK);
    }
    for (uint64_t key = 0; key < 1000; key++) {
        uint64_t v;
        assert(cp_store_get(s, key, &v) == CP_OK);
        assert(v == oracle[key]);
    }
    size_t n = 0;
    assert(cp_store_scan(s, 200, 299, count_cb, &n) == CP_OK && n == 100);
    assert(cp_store_checkpoint(s) == CP_OK);
    assert(cp_store_put(s, 1001, 7001) == CP_OK);
    cp_store_close(s);
    assert(cp_store_open(d, 8, &s) == CP_OK);
    assert(cp_store_operation_count(s) == 1001);
    uint64_t v;
    assert(cp_store_get(s, 501, &v) == CP_OK && v == oracle[501]);
    assert(cp_store_get(s, 1001, &v) == CP_OK && v == 7001);
    assert(cp_store_recover(s) == CP_OK);
    assert(cp_store_get(s, 1001, &v) == CP_OK && v == 7001);
    cp_store_close(s);
    cp_sim_dev_destroy(sim);
    cp_dev_close(d);
}
static void test_tree_boundaries_and_updates(void) {
    cp_sim_dev *sim;
    cp_blockdev *d;
    cp_store *s;
    assert(cp_sim_dev_create(16u * 1024u * 1024u, &sim, &d) == CP_OK);
    assert(cp_store_open(d, 8, &s) == CP_OK);
    uint64_t keys[] = {UINT64_MAX, 0, UINT64_MAX - 1, 1, UINT64_C(1) << 63, 31, 32, 33};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        assert(cp_store_put(s, keys[i], i) == CP_OK);
    for (uint64_t i = 0; i < 40; i++)
        assert(cp_store_put(s, 32, i + 1000) == CP_OK);
    uint64_t v;
    assert(cp_store_get(s, 32, &v) == CP_OK && v == 1039);
    size_t n = 0;
    assert(cp_store_scan(s, 31, 33, count_cb, &n) == CP_OK && n == 3);
    assert(cp_store_checkpoint(s) == CP_OK);
    assert(cp_store_recover(s) == CP_OK);
    assert(cp_store_get(s, UINT64_MAX, &v) == CP_OK && v == 0);
    assert(cp_store_get(s, UINT64_MAX - 1, &v) == CP_OK && v == 2);
    assert(cp_store_get(s, 32, &v) == CP_OK && v == 1039);
    cp_store_close(s);
    cp_sim_dev_destroy(sim);
    cp_dev_close(d);
}
static void test_file_persistence(void) {
    const char *path = "test-store-persistence.db";
    remove(path);
    cp_blockdev *d;
    cp_store *s;
    assert(cp_file_dev_open(path, 1, &d) == CP_OK);
    assert(cp_store_open(d, 4, &s) == CP_OK);
    assert(cp_store_put(s, 123, 456) == CP_OK);
    assert(cp_store_checkpoint(s) == CP_OK);
    assert(cp_store_put(s, 124, 457) == CP_OK);
    cp_store_close(s);
    cp_dev_close(d);
    assert(cp_file_dev_open(path, 0, &d) == CP_OK);
    assert(cp_store_open(d, 4, &s) == CP_OK);
    uint64_t v;
    assert(cp_store_get(s, 123, &v) == CP_OK && v == 456);
    assert(cp_store_get(s, 124, &v) == CP_OK && v == 457);
    cp_store_close(s);
    cp_dev_close(d);
    remove(path);
}
static void test_coordinator_storage(void) {
    char dir[80];
    snprintf(dir, sizeof dir, "coordinator-test-%ld", (long)CP_TEST_PID);
    cp_coordinator *c;
    assert(cp_coordinator_open(dir, 4, 8, &c) == CP_OK);
    pthread_t threads[4];
    writer_arg args[4];
    for (size_t i = 0; i < 4; i++) {
        args[i] = (writer_arg){c, i * 16, CP_OK};
        assert(pthread_create(&threads[i], NULL, writer_thread, &args[i]) == 0);
    }
    for (size_t i = 0; i < 4; i++) {
        assert(pthread_join(threads[i], NULL) == 0 && args[i].status == CP_OK);
    }
    for (uint64_t key = 0; key < 64; key++) {
        uint64_t value;
        assert(cp_coordinator_get(c, key, &value) == CP_OK);
        assert(value == (key / 16) * 16 + (key % 16) * 3);
    }
    size_t n = 0;
    assert(cp_coordinator_scan(c, 0, 63, count_cb, &n) == CP_OK && n == 64);
    cp_coordinator_close(c);
    assert(cp_coordinator_open(dir, 4, 8, &c) == CP_OK);
    uint64_t value = 0;
    cp_status status = cp_coordinator_get(c, 47, &value);
    if (status != CP_OK || value != 77)
        fprintf(stderr, "reopen key 47 status=%d value=%llu\n", status, (unsigned long long)value);
    assert(status == CP_OK && value == 77);
    cp_coordinator_close(c);
}
static void test_join(void) {
    cp_coordinator *c;
    assert(cp_coordinator_open("test-data", 3, 8, &c) == CP_OK);
    cp_kv l[] = {{1, 10}, {2, 20}, {2, 21}}, r[] = {{2, 90}, {2, 91}, {3, 30}};
    cp_join_row *rows = NULL;
    size_t n = 0;
    assert(cp_coordinator_join(c, l, 3, r, 3, &rows, &n) == CP_OK && n == 4);
    free(rows);
    cp_kv hot_l[20], hot_r[10];
    for (size_t i = 0; i < 20; i++)
        hot_l[i] = (cp_kv){777, i};
    for (size_t i = 0; i < 10; i++)
        hot_r[i] = (cp_kv){777, i + 100};
    assert(cp_coordinator_join(c, hot_l, 20, hot_r, 10, &rows, &n) == CP_OK && n == 200);
    free(rows);
    assert(cp_coordinator_join_ex(c, hot_l, 20, hot_r, 10, 0, &rows, &n) == CP_OK && n == 200);
    free(rows);
    assert(cp_coordinator_join(c, NULL, 0, NULL, 0, &rows, &n) == CP_OK && n == 0 && rows == NULL);
    cp_coordinator_close(c);
}
static void test_join_redistribution(void) {
    cp_coordinator *coordinator;
    assert(cp_coordinator_open("test-data", 3, 8, &coordinator) == CP_OK);
    cp_kv left[9], right[] = {{777, 90}, {777, 91}};
    for (size_t i = 0; i < 9; ++i)
        left[i] = (cp_kv){777, i};
    size_t home = cp_coordinator_shard_for(coordinator, 777);
    const char *path = "test-join-explain.txt";
    FILE *report = fopen(path, "w+");
    assert(report);
    for (int mitigate = 0; mitigate <= 1; ++mitigate)
        cp_coordinator_explain_ex(coordinator, left, 9, right, 2, mitigate, report);
    rewind(report);
    for (int mitigate = 0; mitigate <= 1; ++mitigate) {
        size_t shards, left_count, right_count, hot;
        assert(fscanf(report, " shards=%zu left=%zu right=%zu hot_keys=%zu", &shards, &left_count,
                      &right_count, &hot) == 4);
        assert(shards == 3 && left_count == 9 && right_count == 2 && hot == 1);
        for (size_t i = 0; i < shards; ++i) {
            size_t shard, moved;
            assert(fscanf(report, " shard %zu: left_rows=%zu right_rows=%zu rows_moved=%zu", &shard,
                          &left_count, &right_count, &moved) == 4);
            assert(shard == i);
            if (mitigate) {
                assert(left_count == 3 && right_count == 2);
                assert(moved == (shard == home ? 0u : 5u));
            } else {
                assert(left_count == (shard == home ? 9u : 0u));
                assert(right_count == (shard == home ? 2u : 0u) && moved == 0);
            }
        }
    }
    fclose(report);
    remove(path);
    cp_coordinator_close(coordinator);
}

int main(void) {
    test_page();
    test_buffer_pool();
    test_buffer_pool_partial_read();
    test_tree_wal();
    test_tree_boundaries_and_updates();
    test_wal_io_failures();
    test_checkpoint_metadata_failures();
    test_recovery_read_failures();
    test_checkpoint_recovery_before_wal_reuse();
    test_empty_checkpoint_file();
    test_wal_capacity_reclamation();
    test_file_persistence();
    test_coordinator_storage();
    test_parallel_scan();
    test_join();
    test_join_redistribution();
    puts("CrashPad tests passed");
    return 0;
}
