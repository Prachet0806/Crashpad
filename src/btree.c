#define _POSIX_C_SOURCE 200809L
#include "store_internal.h"
#include <stdlib.h>
#include <string.h>

#include <assert.h>

#ifdef CP_TEST_HOOKS
void tree_test_fail_after(cp_store *store, size_t successes) {
    store->test_node_budget = successes == SIZE_MAX ? 0 : successes + 1;
}
#endif

static cp_node *allocate_node(cp_store *store) {
#ifdef CP_TEST_HOOKS
    if (store->test_node_budget == 1)
        return NULL;
    if (store->test_node_budget > 1)
        --store->test_node_budget;
#else
    (void)store;
#endif
    return calloc(1, sizeof(cp_node));
}

static cp_node *take_node(cp_node **reserved, int leaf) {
    cp_node *node = *reserved;
    assert(node);
    *reserved = node->next;
    node->next = NULL;
    node->leaf = leaf;
    return node;
}

void tree_release_reservation(cp_node *reserved) {
    while (reserved) {
        cp_node *next = reserved->next;
        free(reserved);
        reserved = next;
    }
}

/* A split propagates only through full ancestors of a splitting leaf. */
static size_t count_splits(const cp_node *node, uint64_t key, int *split) {
    uint16_t pos = 0;
    if (node->leaf) {
        while (pos < node->n && node->key[pos] < key)
            ++pos;
        *split = node->n == CP_NODE_KEYS && (pos == node->n || node->key[pos] != key);
        return (size_t)*split;
    }
    while (pos < node->n && key >= node->key[pos])
        ++pos;
    size_t below = count_splits(node->child[pos], key, split);
    *split = *split && node->n == CP_NODE_KEYS;
    return below + (size_t)*split;
}

int tree_reserve(cp_store *store, uint64_t key, cp_node **reserved) {
    const cp_node *root = store->root;
    int root_splits = 0;
    size_t count = root ? count_splits(root, key, &root_splits) : 1;
    count += (size_t)root_splits;
    *reserved = NULL;
    for (size_t i = 0; i < count; ++i) {
        cp_node *node = allocate_node(store);
        if (!node) {
            tree_release_reservation(*reserved);
            *reserved = NULL;
            return 0;
        }
        node->next = *reserved;
        *reserved = node;
    }
    return 1;
}

void tree_free(cp_node *n) {
    if (!n)
        return;
    if (!n->leaf)
        for (uint16_t i = 0; i <= n->n; i++)
            tree_free(n->child[i]);
    free(n);
}
static void insert_rec(cp_node *n, uint64_t k, uint64_t v, uint64_t *up, cp_node **right,
                       cp_node **reserved) {
    *right = NULL;
    if (n->leaf) {
        uint16_t i = 0;
        while (i < n->n && n->key[i] < k)
            i++;
        if (i < n->n && n->key[i] == k) {
            n->val[i] = v;
            return;
        }
        if (n->n < CP_NODE_KEYS) {
            memmove(&n->key[i + 1], &n->key[i], (size_t)(n->n - i) * sizeof(uint64_t));
            memmove(&n->val[i + 1], &n->val[i], (size_t)(n->n - i) * sizeof(uint64_t));
            n->key[i] = k;
            n->val[i] = v;
            n->n++;
            return;
        }
        uint64_t keys[CP_NODE_KEYS + 1], vals[CP_NODE_KEYS + 1];
        memcpy(keys, n->key, i * sizeof(uint64_t));
        memcpy(vals, n->val, i * sizeof(uint64_t));
        keys[i] = k;
        vals[i] = v;
        memcpy(keys + i + 1, n->key + i, (CP_NODE_KEYS - i) * sizeof(uint64_t));
        memcpy(vals + i + 1, n->val + i, (CP_NODE_KEYS - i) * sizeof(uint64_t));
        cp_node *r = take_node(reserved, 1);
        n->n = 16;
        r->n = 16;
        memcpy(n->key, keys, 16 * sizeof(uint64_t));
        memcpy(n->val, vals, 16 * sizeof(uint64_t));
        memcpy(r->key, keys + 16, 16 * sizeof(uint64_t));
        memcpy(r->val, vals + 16, 16 * sizeof(uint64_t));
        r->next = n->next;
        n->next = r;
        *up = r->key[0];
        *right = r;
        return;
    }
    uint16_t i = 0;
    while (i < n->n && k >= n->key[i])
        i++;
    uint64_t sep = 0;
    cp_node *r = NULL;
    insert_rec(n->child[i], k, v, &sep, &r, reserved);
    if (!r)
        return;
    if (n->n < CP_NODE_KEYS) {
        memmove(&n->key[i + 1], &n->key[i], (size_t)(n->n - i) * sizeof(uint64_t));
        memmove(&n->child[i + 2], &n->child[i + 1], (size_t)(n->n - i) * sizeof(cp_node *));
        n->key[i] = sep;
        n->child[i + 1] = r;
        n->n++;
        return;
    }
    uint64_t keys[CP_NODE_KEYS + 1];
    cp_node *children[CP_NODE_KEYS + 3];
    memcpy(keys, n->key, i * sizeof(uint64_t));
    keys[i] = sep;
    memcpy(keys + i + 1, n->key + i, (CP_NODE_KEYS - i) * sizeof(uint64_t));
    memcpy(children, n->child, (i + 1) * sizeof(cp_node *));
    children[i + 1] = r;
    memcpy(children + i + 2, n->child + i + 1, (CP_NODE_KEYS - i) * sizeof(cp_node *));
    cp_node *nr = take_node(reserved, 0);
    *up = keys[16];
    n->n = 16;
    nr->n = 15;
    memcpy(n->key, keys, 16 * sizeof(uint64_t));
    memcpy(n->child, children, 17 * sizeof(cp_node *));
    memcpy(nr->key, keys + 17, 15 * sizeof(uint64_t));
    memcpy(nr->child, children + 17, 16 * sizeof(cp_node *));
    *right = nr;
}
void tree_apply(cp_store *store, uint64_t key, uint64_t value, cp_node **reserved) {
    if (!store->root) {
        store->root = take_node(reserved, 1);
        store->root->key[0] = key;
        store->root->val[0] = value;
        store->root->n = 1;
        return;
    }
    uint64_t separator = 0;
    cp_node *right = NULL;
    insert_rec(store->root, key, value, &separator, &right, reserved);
    if (right) {
        cp_node *root = take_node(reserved, 0);
        root->key[0] = separator;
        root->child[0] = store->root;
        root->child[1] = right;
        root->n = 1;
        store->root = root;
    }
}

int tree_put(cp_store *store, uint64_t key, uint64_t value) {
    cp_node *reserved;
    if (!tree_reserve(store, key, &reserved))
        return 0;
    tree_apply(store, key, value, &reserved);
    assert(!reserved);
    return 1;
}

cp_node *find_leaf(cp_node *n, uint64_t k) {
    while (n && !n->leaf) {
        uint16_t i = 0;
        while (i < n->n && k >= n->key[i])
            i++;
        n = n->child[i];
    }
    return n;
}
int scan_node(cp_node *n, uint64_t a, uint64_t b, cp_scan_fn cb, void *c) {
    if (!n)
        return 1;
    if (n->leaf) {
        for (uint16_t i = 0; i < n->n; i++)
            if (n->key[i] >= a && n->key[i] <= b && !cb(n->key[i], n->val[i], c))
                return 0;
        return 1;
    }
    for (uint16_t i = 0; i <= n->n; i++)
        if (!scan_node(n->child[i], a, b, cb, c))
            return 0;
    return 1;
}
cp_node *leftmost_leaf(cp_node *n) {
    while (n && !n->leaf)
        n = n->child[0];
    return n;
}
