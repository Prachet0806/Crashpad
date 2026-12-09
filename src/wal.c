#define _POSIX_C_SOURCE 200809L
#include "store_internal.h"
#include "disk_codec.h"

static uint32_t crc(const void *p, size_t n) { return cp_crc32c(p, n, 0); }
static uint32_t wal_crc(const uint8_t *b) {
    uint32_t value = cp_crc32c(b, 32, 0);
    return cp_crc32c(b + 36, 12, value);
}
static uint64_t wal_offset(uint64_t tx) {
    return CP_PAGE_SIZE + (tx % CP_WAL_SLOTS) * 2 * CP_SECTOR_SIZE;
}

cp_status log_record(cp_store *s, uint32_t type, uint64_t tx, uint64_t key, uint64_t val) {
    if (!s->wal_ring && tx >= CP_WAL_SLOTS)
        return CP_E_RANGE;
    uint8_t b[CP_SECTOR_SIZE] = {0};
    put32(b, CP_WAL_MAGIC);
    put32(b + 4, type);
    put64(b + 8, tx);
    put64(b + 16, key);
    put64(b + 24, val);
    put32(b + 36, s->wal_ring ? 3u : 2u);
    put64(b + 40, s->snapshot_gen);
    put32(b + 32, wal_crc(b));
    uint64_t off = wal_offset(tx) + (type == CP_WAL_COMMIT ? CP_SECTOR_SIZE : 0);
    return cp_dev_write(s->dev, off, b, sizeof b);
}
static int wal_record_valid(const uint8_t *record, uint32_t type, uint64_t tx, uint64_t generation,
                            int ring) {
    if (get32(record) != CP_WAL_MAGIC || get32(record + 4) != type || get64(record + 8) != tx)
        return 0;
    uint32_t version = get32(record + 36);
    if (version == (ring ? 3u : 2u))
        return get64(record + 40) == generation && get32(record + 32) == wal_crc(record);
    return !ring && version == 0 && generation == 0 && get32(record + 32) == crc(record, 32);
}

/* A later generation can write here only after publishing its checkpoint.
 * Replaying from an older descriptor would silently treat this reused slot
 * as the end of the old WAL. */
static int newer_prepare(const uint8_t *record, uint64_t offset, uint64_t generation) {
    uint64_t record_tx = get64(record + 8);
    uint64_t record_gen = get64(record + 40);
    return get32(record + 36) == 3 && record_gen > generation && wal_offset(record_tx) == offset &&
           wal_record_valid(record, CP_WAL_PREP, record_tx, record_gen, 1);
}

cp_status replay(cp_store *store, uint64_t size) {
    for (size_t replayed = 0; replayed < CP_WAL_SLOTS; ++replayed) {
        uint64_t tx = store->next_tx;
        if ((!store->wal_ring && tx >= CP_WAL_SLOTS) || atomic_load(&store->ops) == UINT64_MAX)
            break;
        uint64_t off = wal_offset(tx);
        if (size < off + 2 * CP_SECTOR_SIZE)
            break;
        uint8_t prepare[CP_SECTOR_SIZE], commit[CP_SECTOR_SIZE];
        cp_status status = cp_dev_read(store->dev, off, prepare, sizeof prepare);
        if (status != CP_OK)
            return status;
        if (!wal_record_valid(prepare, CP_WAL_PREP, tx, store->snapshot_gen, store->wal_ring)) {
            if (newer_prepare(prepare, off, store->snapshot_gen))
                return CP_E_CORRUPT;
            break;
        }

        status = cp_dev_read(store->dev, off + CP_SECTOR_SIZE, commit, sizeof commit);
        if (status != CP_OK)
            return status;
        if (!wal_record_valid(commit, CP_WAL_COMMIT, tx, store->snapshot_gen, store->wal_ring) ||
            get64(commit + 16) != get64(prepare + 16) ||
            get64(commit + 24) != get64(prepare + 24) ||
            get32(commit + 36) != get32(prepare + 36) || get64(commit + 40) != get64(prepare + 40))
            break;

        if (!tree_put(store, get64(prepare + 16), get64(prepare + 24)))
            return CP_E_NOMEM;
        ++store->next_tx;
        ++store->ops;
    }
    return CP_OK;
}
