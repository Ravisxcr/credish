#include "db.h"
#include "sds.h"
#include "expire.h"
#include "persistence/rdb.h"
#include "persistence/aof.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>


// dict_type for key space: SDS keys, credishObject* values     


static void obj_val_free(void *value_ptr) {
    obj_free((credishObject *)value_ptr);
}

static dict_type keyspace_type = {
    .hash     = dict_hash_sds,
    .key_dup  = (void *(*)(void *))sds_dup,
    .val_dup  = NULL,
    .key_cmp  = dict_cmp_sds,
    .key_free = (void (*)(void *))sds_free,
    .val_free = obj_val_free,
};

/* dict_type for expires: SDS keys, int64_t* values */
static void expires_val_free(void *value_ptr) {
    free(value_ptr);
}

static void *expires_val_dup(void *value_ptr) {
    int64_t *copy = malloc(sizeof(int64_t));
    if (copy) *copy = *(int64_t *)value_ptr;
    return copy;
}

static dict_type expires_type = {
    .hash     = dict_hash_sds,
    .key_dup  = (void *(*)(void *))sds_dup,
    .val_dup  = expires_val_dup,
    .key_cmp  = dict_cmp_sds,
    .key_free = (void (*)(void *))sds_free,
    .val_free = expires_val_free,
};


// Store lifecycle


credish_store *store_open(const credish_config *config) {

    credish_store *store = calloc(1, sizeof(*store));
    if (!store) return NULL;
    store->config = *config;
    store->aof_last_db = -1;

    for (int db_index = 0; db_index < CREDISH_DB_COUNT; db_index++) {
        store->dbs[db_index].id = db_index;
        store->dbs[db_index].keys = dict_create(&keyspace_type);
        store->dbs[db_index].expires = dict_create(&expires_type);
    }

    credish_rwlock_init(&store->lock);
    credish_mutex_init(&store->aof_lock);
    credish_mutex_init(&store->sweep_lock);
    credish_mutex_init(&store->lifecycle_lock);

    /* Load persisted data: hybrid loads RDB base snapshot first, then AOF deltas */
    if (config->persist_mode == PERSIST_HYBRID) {
        rdb_load(store);
        aof_load(store);
    } else if (config->persist_mode == PERSIST_AOF) {
        aof_load(store);
    } else if (config->persist_mode == PERSIST_RDB) {
        rdb_load(store);
    }

    /* Open AOF for appending */
    if (config->persist_mode == PERSIST_AOF || config->persist_mode == PERSIST_HYBRID)
        aof_open(store);

    /* Start active expiry sweep */
    expire_sweep_start(store);

    store->last_save_time = (int64_t)time(NULL);

    return store;
}


void store_close(credish_store *store) {
    credish_mutex_lock(&store->lifecycle_lock);
    store->closing = 1;
    credish_mutex_unlock(&store->lifecycle_lock);

    expire_sweep_stop(store);

    /* Wait for any in-flight commands or detached bgsave to finish */
    while (1) {
        credish_mutex_lock(&store->lifecycle_lock);
        int busy = (store->active_ops > 0 || store->bgsave_active);
        credish_mutex_unlock(&store->lifecycle_lock);
        if (!busy)
            break;
        credish_sleep_ms(5);
    }

    /* Final RDB save */
    if (store->config.persist_mode == PERSIST_RDB || store->config.persist_mode == PERSIST_HYBRID)
        rdb_save(store);

    credish_mutex_lock(&store->aof_lock);
    if (store->aof_file) {
        fflush(store->aof_file);
        fclose(store->aof_file);
        store->aof_file = NULL;
    }
    free(store->aof_write_buf);
    store->aof_write_buf = NULL;
    credish_mutex_unlock(&store->aof_lock);

    for (int db_index = 0; db_index < CREDISH_DB_COUNT; db_index++) {
        dict_free(store->dbs[db_index].keys);
        dict_free(store->dbs[db_index].expires);
    }

    credish_rwlock_destroy(&store->lock);
    credish_mutex_destroy(&store->aof_lock);
    credish_mutex_destroy(&store->sweep_lock);
    credish_mutex_destroy(&store->lifecycle_lock);

    free(store);
}


// DB accessors


credish_db *store_select_db(credish_store *store, int db_id) {
    if (db_id < 0 || db_id >= CREDISH_DB_COUNT) return NULL;
    return &store->dbs[db_id];
}

static int64_t now_ms(void) {
    return credish_now_ms();
}


int db_is_expired(credish_db *database, const char *key, int key_len) {
    if (dict_size(database->expires) == 0) return 0;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    if (!key_sds) return 0;
    dict_entry *expire_entry = dict_find_ro(database->expires, key_sds);
    sds_free(key_sds);
    if (!expire_entry) return 0;
    int64_t deadline_ms = *(int64_t *)expire_entry->v.val;
    return now_ms() >= deadline_ms;
}

/* Lazy expiry: delete if past deadline; returns 1 if expired */
static int lazy_expire(credish_db *database, const char *key, int key_len) {
    if (!db_is_expired(database, key, key_len)) return 0;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    if (!key_sds) return 1;
    dict_delete(database->keys, key_sds);
    dict_delete(database->expires, key_sds);
    sds_free(key_sds);
    return 1;
}

credishObject *db_lookup(credish_db *database, const char *key, int key_len) {
    if (lazy_expire(database, key, key_len)) return NULL;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    if (!key_sds) return NULL;
    credishObject *stored_obj = dict_fetch_value(database->keys, key_sds);
    if (!stored_obj && dict_size(database->expires) > 0)
        dict_delete(database->expires, key_sds);
    sds_free(key_sds);
    return stored_obj;
}

credishObject *db_lookup_ro(const credish_db *database, const char *key, int key_len, int *expired_out) {
    if (expired_out) *expired_out = 0;
    if (db_is_expired((credish_db *)database, key, key_len)) {
        if (expired_out) *expired_out = 1;
        return NULL;
    }
    sds key_sds = sds_newlen(key, (size_t)key_len);
    if (!key_sds) return NULL;
    dict_entry *entry = dict_find_ro(database->keys, key_sds);
    sds_free(key_sds);
    return entry ? (credishObject *)entry->v.val : NULL;
}

/* Same as db_lookup but signals "for write" intent (no semantic diff now) */
credishObject *db_lookup_write(credish_db *database, const char *key, int key_len) {
    return db_lookup(database, key, key_len);
}

int db_set(credish_db *database, const char *key, int key_len,
           credishObject *value, credish_store *store) {
    (void)store;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    int replace_status = dict_replace(database->keys, key_sds, value);
    sds_free(key_sds);
    return replace_status;
}

int db_del(credish_db *database, const char *key, int key_len, credish_store *store) {
    (void)store;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    int delete_status = dict_delete(database->keys, key_sds);
    dict_delete(database->expires, key_sds);
    sds_free(key_sds);
    return delete_status == 0 ? 1 : 0;
}

void db_set_expire(credish_db *database, const char *key, int key_len, int64_t deadline_ms) {
    sds key_sds = sds_newlen(key, (size_t)key_len);
    dict_replace(database->expires, key_sds, &deadline_ms);
    sds_free(key_sds);
}

int64_t db_get_expire(credish_db *database, const char *key, int key_len) {
    if (dict_size(database->expires) == 0) return -1;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    if (!key_sds) return -1;
    dict_entry *expire_entry = dict_find_ro(database->expires, key_sds);
    sds_free(key_sds);
    return expire_entry ? *(int64_t *)expire_entry->v.val : -1;
}

void db_remove_expire(credish_db *database, const char *key, int key_len) {
    if (dict_size(database->expires) == 0) return;
    sds key_sds = sds_newlen(key, (size_t)key_len);
    if (!key_sds) return;
    dict_delete(database->expires, key_sds);
    sds_free(key_sds);
}

void db_flush(credish_db *database) {
    if (!database) return;
    dict_free(database->keys);
    dict_free(database->expires);
    database->keys = dict_create(&keyspace_type);
    database->expires = dict_create(&expires_type);
}

void db_purge_expired(credish_db *database) {
    if (!database || dict_size(database->expires) == 0) return;
    size_t expire_cap = dict_size(database->expires);
    sds *expired_keys = malloc(expire_cap * sizeof(sds));
    if (!expired_keys) return;

    int64_t current_ms = now_ms();
    size_t expired_count = 0;
    dict_iterator *expire_iter = dict_iter_new(database->expires);
    if (expire_iter) {
        dict_entry *expire_entry;
        while ((expire_entry = dict_iter_next(expire_iter)) != NULL) {
            int64_t deadline_ms = *(int64_t *)expire_entry->v.val;
            if (current_ms >= deadline_ms) {
                sds key_dup = sds_dup((sds)expire_entry->key);
                if (key_dup) expired_keys[expired_count++] = key_dup;
            }
        }
        dict_iter_free(expire_iter);
    }

    for (size_t idx = 0; idx < expired_count; idx++) {
        dict_delete(database->keys, expired_keys[idx]);
        dict_delete(database->expires, expired_keys[idx]);
        sds_free(expired_keys[idx]);
    }
    free(expired_keys);
}

/* ------------------------------------------------------------------ */
/* AOF command append                                                  */
/* ------------------------------------------------------------------ */

static void aof_write_record(credish_store *store, const char *cmd, int argc,
                             const char **argv, const size_t *argv_lens) {
    /* RESP-like inline format: *N\r\n$len\r\ndata\r\n... */
    size_t cmd_len = strlen(cmd);
    size_t total_bytes = (size_t)snprintf(NULL, 0, "*%d\r\n", argc + 1);
    total_bytes += (size_t)snprintf(NULL, 0, "$%zu\r\n", cmd_len) + cmd_len + 2;
    for (int arg_idx = 0; arg_idx < argc; arg_idx++) {
        size_t arg_len = argv_lens[arg_idx];
        total_bytes += (size_t)snprintf(NULL, 0, "$%zu\r\n", arg_len) + arg_len + 2;
    }

    char *record_buf = malloc(total_bytes);
    if (!record_buf) return;

    char *cursor = record_buf;
    cursor += sprintf(cursor, "*%d\r\n", argc + 1);
    cursor += sprintf(cursor, "$%zu\r\n", cmd_len);
    memcpy(cursor, cmd, cmd_len); cursor += cmd_len;
    memcpy(cursor, "\r\n", 2); cursor += 2;

    for (int arg_idx = 0; arg_idx < argc; arg_idx++) {
        size_t arg_len = argv_lens[arg_idx];
        cursor += sprintf(cursor, "$%zu\r\n", arg_len);
        memcpy(cursor, argv[arg_idx], arg_len); cursor += arg_len;
        memcpy(cursor, "\r\n", 2); cursor += 2;
    }

    fwrite(record_buf, 1, (size_t)(cursor - record_buf), store->aof_file);
    free(record_buf);
}

void aof_log(credish_store *store, int db_id, const char *cmd, int argc,
             const char **argv, const size_t *argv_lens) {
    credish_mutex_lock(&store->aof_lock);
    if (!store->aof_file) {
        credish_mutex_unlock(&store->aof_lock);
        return;
    }

    if (db_id >= 0 && db_id != store->aof_last_db) {
        char db_buf[16];
        int db_len = snprintf(db_buf, sizeof(db_buf), "%d", db_id);
        const char *sel_argv[] = {db_buf};
        size_t sel_lens[] = {(size_t)db_len};
        aof_write_record(store, "SELECT", 1, sel_argv, sel_lens);
        store->aof_last_db = db_id;
    }

    aof_write_record(store, cmd, argc, argv, argv_lens);

    if (store->config.aof_fsync == AOF_FSYNC_ALWAYS)
        fflush(store->aof_file);
    credish_mutex_unlock(&store->aof_lock);
}

void aof_append_len(credish_store *store, const char *cmd, int argc,
                    const char **argv, const size_t *argv_lens) {
    aof_log(store, -1, cmd, argc, argv, argv_lens);
}

