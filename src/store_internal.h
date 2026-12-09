#ifndef CRASHPAD_STORE_INTERNAL_H
#define CRASHPAD_STORE_INTERNAL_H

#include "crashpad/store.h"
#include "disk_layout.h"
#include <pthread.h>
#include <stdatomic.h>

#define CP_NODE_KEYS 31u
typedef struct cp_node {
    int leaf;
    uint16_t n;
    uint64_t key[CP_NODE_KEYS + 1], val[CP_NODE_KEYS + 1];
    struct cp_node *child[CP_NODE_KEYS + 2], *next;
} cp_node;
struct cp_store {
    cp_blockdev *dev;
    size_t cap, used, hand;
    cp_node *root;
    pthread_mutex_t mu;
    uint64_t next_tx, snapshot_tx, snapshot_gen, snapshot_meta_id;
    atomic_uint_fast64_t ops;
    int owns_dev, needs_recovery, has_snapshot, wal_ring;
#ifdef CP_TEST_HOOKS
    size_t test_node_budget;
#endif
};
void tree_free(cp_node *);
int tree_put(cp_store *, uint64_t key, uint64_t value);
int tree_reserve(cp_store *, uint64_t key, cp_node **reserved);
void tree_apply(cp_store *, uint64_t key, uint64_t value, cp_node **reserved);
void tree_release_reservation(cp_node *);
#ifdef CP_TEST_HOOKS
void tree_test_fail_after(cp_store *, size_t successes);
#endif
cp_node *find_leaf(cp_node *, uint64_t key);
cp_node *leftmost_leaf(cp_node *);
int scan_node(cp_node *, uint64_t first, uint64_t last, cp_scan_fn, void *);

#define CP_WAL_MAGIC 0x4c575043u
#define CP_WAL_PREP 1u
#define CP_WAL_COMMIT 2u

cp_status log_record(cp_store *, uint32_t type, uint64_t tx, uint64_t key, uint64_t value);
cp_status replay(cp_store *, uint64_t device_size);

cp_status load_snapshot(cp_store *, uint64_t device_size, uint64_t *minimum_ops);
cp_status checkpoint_locked(cp_store *);

#endif
