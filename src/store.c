#define _POSIX_C_SOURCE 200809L
#include "store_internal.h"
#include <stdlib.h>

static cp_status rebuild_store(cp_store *store) {
    uint64_t size;
    cp_status status = cp_dev_size(store->dev, &size);
    if (status != CP_OK)
        return status;
    uint64_t minimum_ops = 0;
    status = load_snapshot(store, size, &minimum_ops);
    if (status != CP_OK && status != CP_E_CORRUPT)
        return status;
    status = replay(store, size);
    if (status == CP_OK && atomic_load(&store->ops) < minimum_ops)
        return CP_E_CORRUPT;
    return status;
}
cp_status cp_store_open(cp_blockdev *d, size_t buffers, cp_store **out) {
    if (!d || !out)
        return CP_E_RANGE;
    cp_store *s = calloc(1, sizeof(*s));
    if (!s)
        return CP_E_NOMEM;
    s->dev = d;
    s->cap = buffers ? buffers : 64;
    s->next_tx = 0;
    atomic_init(&s->ops, 0);
    if (pthread_mutex_init(&s->mu, NULL)) {
        free(s);
        return CP_E_IO;
    }
    cp_status r = rebuild_store(s);
    if (r == CP_OK && s->has_snapshot)
        r = cp_dev_sync(d);
    if (r != CP_OK) {
        cp_store_close(s);
        return r;
    }
    *out = s;
    return CP_OK;
}
void cp_store_close(cp_store *s) {
    if (!s)
        return;
    tree_free(s->root);
    pthread_mutex_destroy(&s->mu);
    if (s->owns_dev)
        cp_dev_close(s->dev);
    free(s);
}
cp_status cp_store_put(cp_store *s, uint64_t k, uint64_t v) {
    if (!s)
        return CP_E_RANGE;
    pthread_mutex_lock(&s->mu);
    if (s->needs_recovery) {
        pthread_mutex_unlock(&s->mu);
        return CP_E_IO;
    }
    if (atomic_load(&s->ops) == UINT64_MAX) {
        pthread_mutex_unlock(&s->mu);
        return CP_E_RANGE;
    }
    cp_node *reserved;
    if (!tree_reserve(s, k, &reserved)) {
        pthread_mutex_unlock(&s->mu);
        return CP_E_NOMEM;
    }
    uint64_t oldest = s->wal_ring ? s->snapshot_tx : 0;
    if (s->next_tx - oldest == CP_WAL_SLOTS) {
        cp_status checkpoint = checkpoint_locked(s);
        if (checkpoint != CP_OK) {
            tree_release_reservation(reserved);
            pthread_mutex_unlock(&s->mu);
            return checkpoint;
        }
    }
    uint64_t tx = s->next_tx;
    cp_status r = log_record(s, CP_WAL_PREP, tx, k, v);
    if (r == CP_OK)
        r = log_record(s, CP_WAL_COMMIT, tx, k, v);
    if (r == CP_OK)
        r = cp_dev_sync(s->dev);
    if (r == CP_OK) {
        tree_apply(s, k, v, &reserved);
        s->next_tx++;
        s->ops++;
    } else if (r == CP_E_IO || r == CP_E_CRASHED)
        s->needs_recovery = 1;
    tree_release_reservation(reserved);
    pthread_mutex_unlock(&s->mu);
    return r;
}
cp_status cp_store_get(cp_store *s, uint64_t k, uint64_t *out) {
    if (!s || !out)
        return CP_E_RANGE;
    pthread_mutex_lock(&s->mu);
    cp_node *n = find_leaf(s->root, k);
    cp_status r = CP_E_RANGE;
    if (n)
        for (uint16_t i = 0; i < n->n; i++)
            if (n->key[i] == k) {
                *out = n->val[i];
                r = CP_OK;
                break;
            }
    pthread_mutex_unlock(&s->mu);
    return r;
}
cp_status cp_store_scan(cp_store *s, uint64_t a, uint64_t b, cp_scan_fn cb, void *c) {
    if (!s || !cb)
        return CP_E_RANGE;
    if (a > b)
        return CP_OK;
    pthread_mutex_lock(&s->mu);
    int ok = scan_node(s->root, a, b, cb, c);
    pthread_mutex_unlock(&s->mu);
    return ok ? CP_OK : CP_E_IO;
}
cp_status cp_store_recover(cp_store *store) {
    if (!store)
        return CP_E_RANGE;
    pthread_mutex_lock(&store->mu);
    cp_store rebuilt = {0};
    rebuilt.dev = store->dev;
    atomic_init(&rebuilt.ops, 0);
    cp_status status = rebuild_store(&rebuilt);
    if (status == CP_OK && atomic_load(&rebuilt.ops) < atomic_load(&store->ops))
        status = CP_E_CORRUPT;
    if (status == CP_E_CORRUPT)
        store->needs_recovery = 1;
    /* A failed publication may be readable through the device cache. Make it
       durable before allowing another put to overwrite the previous WAL. */
    if (status == CP_OK && store->needs_recovery)
        status = cp_dev_sync(store->dev);
    if (status == CP_OK) {
        cp_node *old = store->root;
        store->root = rebuilt.root;
        rebuilt.root = old;
        atomic_store(&store->ops, atomic_load(&rebuilt.ops));
        store->next_tx = rebuilt.next_tx;
        store->snapshot_tx = rebuilt.snapshot_tx;
        store->snapshot_gen = rebuilt.snapshot_gen;
        store->snapshot_meta_id = rebuilt.snapshot_meta_id;
        store->has_snapshot = rebuilt.has_snapshot;
        store->wal_ring = rebuilt.wal_ring;
        store->needs_recovery = 0;
    }
    tree_free(rebuilt.root);
    pthread_mutex_unlock(&store->mu);
    return status;
}
uint64_t cp_store_operation_count(const cp_store *s) { return s ? atomic_load(&s->ops) : 0; }
cp_blockdev *cp_store_device(cp_store *s) { return s ? s->dev : NULL; }
