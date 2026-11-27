#include "expire.h"
#include "db.h"
#include "sds.h"
#include "platform.h"
#include "persistence/aof.h"
#include "persistence/rdb.h"
#include <time.h>
#include <stdlib.h>
#include <stdint.h>

#define SWEEP_TICK_MS      10    /* wake granularity for fast shutdown */
#define SWEEP_TICKS_PER_CYCLE 10 /* 10 * 10 ms = 100 ms per sweep      */
#define FSYNC_TICKS_PER_SEC  100 /* 100 * 10 ms = 1 s per everysec     */
#define SWEEP_SAMPLE_SIZE  20    /* keys to sample per db per cycle    */
#define SWEEP_STOP_NUM     1     /* stop if < 25% of samples expired   */
#define SWEEP_STOP_DEN     4
#define SWEEP_MAX_LOOPS    16    /* bound work per db per cycle        */

static int64_t sweep_now_ms(void) {
    return credish_now_ms();
}

static int sweep_db_sample(credish_db *db, unsigned int *seed) {
    size_t total = dict_size(db->expires);
    if (total == 0) return 0;

    size_t offset = (total > SWEEP_SAMPLE_SIZE)
        ? (size_t)(credish_rand_r(seed) % (unsigned int)(total - SWEEP_SAMPLE_SIZE + 1))
        : 0;
    dict_iterator *it = dict_iter_new(db->expires);
    if (!it) return 0;
    dict_entry    *e;

    sds to_del[SWEEP_SAMPLE_SIZE];
    int sampled = 0;
    int expired = 0;

    while (offset-- > 0 && dict_iter_next(it) != NULL) {
        /* Skip to a different point each cycle so cold expired keys do not
           depend on dictionary iteration order for cleanup. */
    }

    int64_t now = sweep_now_ms();
    while ((e = dict_iter_next(it)) != NULL && sampled < SWEEP_SAMPLE_SIZE) {
        sampled++;
        int64_t dl = *(int64_t *)e->v.val;
        if (now >= dl) {
            sds dup = sds_dup((sds)e->key);
            if (dup)
                to_del[expired++] = dup;
        }
    }
    dict_iter_free(it);

    for (int i = 0; i < expired; i++) {
        dict_delete(db->keys, to_del[i]);
        dict_delete(db->expires, to_del[i]);
        sds_free(to_del[i]);
    }

    return sampled > 0 &&
           expired * SWEEP_STOP_DEN >= sampled * SWEEP_STOP_NUM;
}

static void sweep_db(credish_db *db, unsigned int *seed) {
    int loops = 0;
    while (loops++ < SWEEP_MAX_LOOPS && sweep_db_sample(db, seed)) {
        if (dict_size(db->expires) == 0) return;
    }
}

static int is_sweep_running(credish_store *store) {
    credish_mutex_lock(&store->sweep_lock);
    int running = store->sweep_running;
    credish_mutex_unlock(&store->sweep_lock);
    return running;
}

static void *sweep_thread_fn(void *arg) {
    credish_store *store = (credish_store *)arg;
    unsigned int seed = (unsigned int)(uintptr_t)store ^ (unsigned int)time(NULL);
    unsigned int ticks = 0;

    while (is_sweep_running(store)) {
        credish_sleep_ms(SWEEP_TICK_MS);
        if (!is_sweep_running(store))
            break;

        ticks++;
        if (ticks % SWEEP_TICKS_PER_CYCLE == 0) {
            credish_rwlock_wrlock(&store->lock);
            for (int i = 0; i < CREDISH_DB_COUNT; i++)
                sweep_db(&store->dbs[i], &seed);

            if (store->config.save_interval > 0 &&
                (store->config.persist_mode == PERSIST_RDB ||
                 store->config.persist_mode == PERSIST_HYBRID)) {
                int64_t now_sec = (int64_t)time(NULL);
                if (now_sec - store->last_save_time >= store->config.save_interval)
                    rdb_save(store);
            }
            credish_rwlock_wrunlock(&store->lock);
        }

        if (ticks % FSYNC_TICKS_PER_SEC == 0 &&
            store->config.aof_fsync == AOF_FSYNC_EVERYSEC) {
            aof_fsync_bg(store);
        }
    }
    return NULL;
}

void expire_sweep_start(credish_store *store) {
    credish_mutex_lock(&store->sweep_lock);
    store->sweep_running = 1;
    credish_mutex_unlock(&store->sweep_lock);

    store->sweep_thread_started =
        credish_thread_create(&store->sweep_thread, sweep_thread_fn, store) == 0;
    if (!store->sweep_thread_started) {
        credish_mutex_lock(&store->sweep_lock);
        store->sweep_running = 0;
        credish_mutex_unlock(&store->sweep_lock);
    }
}

void expire_sweep_stop(credish_store *store) {
    credish_mutex_lock(&store->sweep_lock);
    store->sweep_running = 0;
    credish_mutex_unlock(&store->sweep_lock);

    if (store->sweep_thread_started) {
        credish_thread_join(store->sweep_thread);
        store->sweep_thread_started = 0;
    }
}
