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

static int sweep_db_sample(credish_db *database, unsigned int *seed) {
    size_t total_expires = dict_size(database->expires);
    if (total_expires == 0) return 0;

    size_t skip_offset = (total_expires > SWEEP_SAMPLE_SIZE)
        ? (size_t)(credish_rand_r(seed) % (unsigned int)(total_expires - SWEEP_SAMPLE_SIZE + 1))
        : 0;
    dict_iterator *expire_iter = dict_iter_new(database->expires);
    if (!expire_iter) return 0;
    dict_entry *expire_entry;

    sds expired_keys[SWEEP_SAMPLE_SIZE];
    int sampled_count = 0;
    int expired_count = 0;

    while (skip_offset-- > 0 && dict_iter_next(expire_iter) != NULL) {
        /* Skip to a different point each cycle so cold expired keys do not
           depend on dictionary iteration order for cleanup. */
    }

    int64_t current_ms = sweep_now_ms();
    while ((expire_entry = dict_iter_next(expire_iter)) != NULL && sampled_count < SWEEP_SAMPLE_SIZE) {
        sampled_count++;
        int64_t deadline_ms = *(int64_t *)expire_entry->v.val;
        if (current_ms >= deadline_ms) {
            sds key_dup = sds_dup((sds)expire_entry->key);
            if (key_dup)
                expired_keys[expired_count++] = key_dup;
        }
    }
    dict_iter_free(expire_iter);

    for (int idx = 0; idx < expired_count; idx++) {
        dict_delete(database->keys, expired_keys[idx]);
        dict_delete(database->expires, expired_keys[idx]);
        sds_free(expired_keys[idx]);
    }

    return sampled_count > 0 &&
           expired_count * SWEEP_STOP_DEN >= sampled_count * SWEEP_STOP_NUM;
}

static void sweep_db(credish_db *database, unsigned int *seed) {
    int loop_count = 0;
    while (loop_count++ < SWEEP_MAX_LOOPS && sweep_db_sample(database, seed)) {
        if (dict_size(database->expires) == 0) return;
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
