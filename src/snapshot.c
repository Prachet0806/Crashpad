#define _POSIX_C_SOURCE 200809L
#include "store_internal.h"
#include "crashpad/pager.h"
#include "disk_codec.h"

#define CP_SNAPSHOT_MAGIC 0x4e535043u
typedef struct {
    uint64_t generation, first, rows, checkpoint_tx, operations, meta_id;
    uint32_t version, pages;
} snapshot_descriptor;

static cp_status read_snapshot_descriptor(cp_blockdev *dev, uint64_t size, uint64_t meta_id,
                                          snapshot_descriptor *out) {
    if (meta_id >= size / CP_PAGE_SIZE)
        return CP_E_CORRUPT;
    cp_page meta;
    cp_status status = cp_page_read(dev, meta_id, &meta);
    if (status != CP_OK)
        return status;
    const cp_page_header *header = cp_page_chdr(&meta);
    const void *raw = NULL;
    uint16_t len = 0;
    if (header->type != CP_PAGE_META || header->nslots != 1 ||
        cp_page_get_cell(&meta, 0, &raw, &len) != CP_OK || (len != 40 && len != 56))
        return CP_E_CORRUPT;

    const uint8_t *m = raw;
    if (get32(m) != CP_SNAPSHOT_MAGIC || get32(m + 28) != 0)
        return CP_E_CORRUPT;
    uint32_t version = get32(m + 4), pages = get32(m + 24);
    uint64_t first = get64(m + 16), rows = get64(m + 32);
    uint64_t generation = 0, base = CP_SNAPSHOT_BASE_A;
    uint64_t checkpoint_tx, operations;
    if (version == 1 && len == 40) {
        checkpoint_tx = get64(m + 8);
        operations = checkpoint_tx;
    } else if ((version == 2 || version == 3) && len == 56) {
        generation = get64(m + 8);
        if (!generation)
            return CP_E_CORRUPT;
        base = (generation & 1) ? CP_SNAPSHOT_BASE_B : CP_SNAPSHOT_BASE_A;
        operations = get64(m + 40);
        checkpoint_tx = get64(m + 48);
    } else {
        return CP_E_CORRUPT;
    }

    uint64_t expected_meta = generation & 1 ? CP_SNAPSHOT_META_B / CP_PAGE_SIZE : 0;
    if (meta_id != expected_meta || (version < 3 && checkpoint_tx > CP_WAL_SLOTS) ||
        (version == 3 && operations != checkpoint_tx) || operations < checkpoint_tx ||
        first != (pages ? base / CP_PAGE_SIZE : 0) || header->lsn != checkpoint_tx ||
        header->aux != first || rows > operations || rows < pages ||
        rows > (uint64_t)pages * CP_NODE_KEYS || pages > CP_SNAPSHOT_REGION_SIZE / CP_PAGE_SIZE ||
        (pages && (size < base || pages > (size - base) / CP_PAGE_SIZE)))
        return CP_E_CORRUPT;

    *out = (snapshot_descriptor){generation, first,   rows,    checkpoint_tx,
                                 operations, meta_id, version, pages};
    return CP_OK;
}

static cp_status load_snapshot_tree(cp_store *out, const snapshot_descriptor *descriptor) {
    uint32_t pages = descriptor->pages;
    uint64_t first = descriptor->first;
    uint64_t checkpoint_tx = descriptor->checkpoint_tx;
    uint64_t seen = 0, last_key = 0;
    for (uint32_t i = 0; i < pages; ++i) {
        uint64_t id = first + i;
        cp_page page;
        cp_status status = cp_page_read(out->dev, id, &page);
        if (status != CP_OK)
            return status;
        const cp_page_header *header = cp_page_chdr(&page);
        if (header->type != CP_PAGE_BTREE_LEAF || header->lsn != checkpoint_tx ||
            header->aux != (i + 1 < pages ? id + 1 : 0) || !header->nslots ||
            header->nslots > CP_NODE_KEYS)
            return CP_E_CORRUPT;

        for (uint16_t j = 0; j < header->nslots; ++j) {
            const void *cell = NULL;
            uint16_t cell_len = 0;
            if (cp_page_get_cell(&page, j, &cell, &cell_len) != CP_OK || cell_len != 16)
                return CP_E_CORRUPT;
            const uint8_t *row = cell;
            uint64_t key = get64(row);
            if (seen && key <= last_key)
                return CP_E_CORRUPT;
            if (!tree_put(out, key, get64(row + 8)))
                return CP_E_NOMEM;
            last_key = key;
            ++seen;
        }
    }
    if (seen != descriptor->rows)
        return CP_E_CORRUPT;

    out->next_tx = descriptor->version == 2 ? 0 : checkpoint_tx;
    out->wal_ring = descriptor->version == 3;
    out->snapshot_tx = checkpoint_tx;
    out->snapshot_gen = descriptor->generation;
    out->snapshot_meta_id = descriptor->meta_id;
    out->has_snapshot = 1;
    atomic_store(&out->ops, descriptor->operations);
    return CP_OK;
}

cp_status load_snapshot(cp_store *store, uint64_t size, uint64_t *minimum_ops) {
    snapshot_descriptor a, b;
    cp_status first = read_snapshot_descriptor(store->dev, size, 0, &a);
    if (first != CP_OK && first != CP_E_CORRUPT)
        return first;
    cp_status second =
        read_snapshot_descriptor(store->dev, size, CP_SNAPSHOT_META_B / CP_PAGE_SIZE, &b);
    if (second != CP_OK && second != CP_E_CORRUPT)
        return second;
    if (first != CP_OK && second != CP_OK)
        return CP_E_CORRUPT;

    const snapshot_descriptor *newest = first == CP_OK ? &a : &b;
    const snapshot_descriptor *older = NULL;
    if (first == CP_OK && second == CP_OK) {
        newest = a.generation > b.generation ? &a : &b;
        older = newest == &a ? &b : &a;
    }
    cp_status status = load_snapshot_tree(store, newest);
    if (status == CP_OK)
        return CP_OK;
    tree_free(store->root);
    store->root = NULL;
    if (status != CP_E_CORRUPT)
        return status;
    /* A readable descriptor records how much acknowledged work the older
       snapshot and WAL must be able to reproduce. */
    *minimum_ops = newest->operations;
    if (older) {
        status = load_snapshot_tree(store, older);
        if (status != CP_OK) {
            tree_free(store->root);
            store->root = NULL;
        }
    }
    return status;
}

static cp_status store_flush_wal(void *ctx, uint64_t lsn) {
    cp_store *s = ctx;
    if (!s || lsn > atomic_load(&s->ops))
        return CP_E_RANGE;
    return cp_dev_sync(s->dev);
}
cp_status checkpoint_locked(cp_store *s) {
    size_t pages = 0;
    uint64_t rows = 0;
    for (cp_node *n = leftmost_leaf(s->root); n; n = n->next) {
        pages++;
        rows += n->n;
    }
    if (pages > CP_SNAPSHOT_REGION_SIZE / CP_PAGE_SIZE || s->snapshot_gen == UINT64_MAX) {
        return CP_E_RANGE;
    }
    uint64_t generation = s->snapshot_gen + 1,
             base = (generation & 1) ? CP_SNAPSHOT_BASE_B : CP_SNAPSHOT_BASE_A;
    uint64_t meta_id = (generation & 1) ? CP_SNAPSHOT_META_B / CP_PAGE_SIZE : 0;
    uint64_t checkpoint_tx = atomic_load(&s->ops), first = pages ? base / CP_PAGE_SIZE : 0;
    cp_buffer_pool *pool = NULL;
    cp_status r = cp_buffer_pool_create(s->dev, s->cap, store_flush_wal, s, &pool);
    if (r != CP_OK) {
        return r;
    }
    size_t pi = 0;
    for (cp_node *n = leftmost_leaf(s->root); n && r == CP_OK; n = n->next, pi++) {
        cp_page *p = NULL;
        uint64_t id = first + pi;
        r = cp_buffer_pool_new(pool, id, CP_PAGE_BTREE_LEAF, &p);
        if (r != CP_OK)
            break;
        cp_page_header *h = cp_page_hdr(p);
        h->lsn = checkpoint_tx;
        h->aux = pi + 1 < pages ? id + 1 : 0;
        for (uint16_t j = 0; j < n->n; j++) {
            uint8_t cell[16];
            put64(cell, n->key[j]);
            put64(cell + 8, n->val[j]);
            r = cp_page_insert_cell(p, j, cell, sizeof cell);
            if (r != CP_OK)
                break;
        }
        if (r == CP_OK)
            r = cp_buffer_pool_unpin(pool, id);
    }
    if (r == CP_OK)
        r = cp_buffer_pool_flush(pool);
    if (r == CP_OK) {
        cp_status close_status = cp_buffer_pool_close(pool);
        pool = NULL;
        if (close_status != CP_OK)
            r = close_status;
    }
    if (pool)
        cp_buffer_pool_destroy(pool);
    int publishing_metadata = 0;
    if (r == CP_OK) {
        cp_page meta;
        cp_page_init(&meta, meta_id, CP_PAGE_META);
        cp_page_header *h = cp_page_hdr(&meta);
        h->lsn = checkpoint_tx;
        h->aux = first;
        uint8_t cell[56] = {0};
        put32(cell, CP_SNAPSHOT_MAGIC);
        put32(cell + 4, 3);
        put64(cell + 8, generation);
        put64(cell + 16, first);
        put32(cell + 24, (uint32_t)pages);
        put64(cell + 32, rows);
        put64(cell + 40, checkpoint_tx);
        put64(cell + 48, checkpoint_tx);
        r = cp_page_insert_cell(&meta, 0, cell, sizeof cell);
        if (r == CP_OK) {
            publishing_metadata = 1;
            r = cp_page_write(s->dev, meta_id, &meta);
        }
        if (r == CP_OK)
            r = cp_dev_sync(s->dev);
    }
    if (r == CP_OK) {
        s->snapshot_gen = generation;
        s->snapshot_tx = checkpoint_tx;
        s->snapshot_meta_id = meta_id;
        s->has_snapshot = 1;
        s->next_tx = checkpoint_tx;
        s->wal_ring = 1;
    } else if (publishing_metadata)
        s->needs_recovery = 1;
    return r;
}

cp_status cp_store_checkpoint(cp_store *store) {
    if (!store)
        return CP_E_RANGE;
    pthread_mutex_lock(&store->mu);
    cp_status status = store->needs_recovery ? CP_E_IO : checkpoint_locked(store);
    pthread_mutex_unlock(&store->mu);
    return status;
}
