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


static void obj_val_free(void *v) { 
    obj_free((credishObject *)v); 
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
static void expires_val_free(void *v) { 
    free(v); 
}

static void *expires_val_dup(void *v) {
    int64_t *p = malloc(sizeof(int64_t));
    if (p) *p = *(int64_t *)v;
    return p;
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


credish_store *store_open(const credish_config *cfg) {

    credish_store *store = calloc(1, sizeof(*store));
    if (!store) return NULL;
    store->config = *cfg;
    store->aof_last_db = -1;

    for (int i = 0; i < CREDISH_DB_COUNT; i++) {
        store->dbs[i].id = i;
        store->dbs[i].keys = dict_create(&keyspace_type);
        store->dbs[i].expires = dict_create(&expires_type);
    }

    credish_rwlock_init(&store->lock);
    credish_mutex_init(&store->aof_lock);
    credish_mutex_init(&store->sweep_lock);

    /* Load persisted data: hybrid loads RDB base snapshot first, then AOF deltas */
    if (cfg->persist_mode == PERSIST_HYBRID) {
        rdb_load(store);
        aof_load(store);
    } else if (cfg->persist_mode == PERSIST_AOF) {
        aof_load(store);
    } else if (cfg->persist_mode == PERSIST_RDB) {
        rdb_load(store);
    }

    /* Open AOF for appending */
    if (cfg->persist_mode == PERSIST_AOF || cfg->persist_mode == PERSIST_HYBRID)
        aof_open(store);

    /* Start active expiry sweep */
    expire_sweep_start(store);

    store->last_save_time = (int64_t)time(NULL);

    return store;
}


void store_close(credish_store *store) {

    expire_sweep_stop(store);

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

    for (int i = 0; i < CREDISH_DB_COUNT; i++) {
        dict_free(store->dbs[i].keys);
        dict_free(store->dbs[i].expires);
    }

    credish_rwlock_destroy(&store->lock);
    credish_mutex_destroy(&store->aof_lock);
    credish_mutex_destroy(&store->sweep_lock);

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


int db_is_expired(credish_db *db, const char *key, int keylen) {
    if (dict_size(db->expires) == 0) return 0;
    sds tmp = sds_newlen(key, (size_t)keylen);
    if (!tmp) return 0;
    dict_entry *e = dict_find_ro(db->expires, tmp);
    sds_free(tmp);
    if (!e) return 0;
    int64_t deadline = *(int64_t *)e->v.val;
    return now_ms() >= deadline;
}

/* Lazy expiry: delete if past deadline; returns 1 if expired */
static int lazy_expire(credish_db *db, const char *key, int keylen) {
    if (!db_is_expired(db, key, keylen)) return 0;
    sds tmp = sds_newlen(key, (size_t)keylen);
    if (!tmp) return 1;
    dict_delete(db->keys, tmp);
    dict_delete(db->expires, tmp);
    sds_free(tmp);
    return 1;
}

credishObject *db_lookup(credish_db *db, const char *key, int keylen) {
    if (lazy_expire(db, key, keylen)) return NULL;
    sds tmp = sds_newlen(key, (size_t)keylen);
    if (!tmp) return NULL;
    credishObject *o = dict_fetch_value(db->keys, tmp);
    if (!o && dict_size(db->expires) > 0)
        dict_delete(db->expires, tmp);
    sds_free(tmp);
    return o;
}

/* Same as db_lookup but signals "for write" intent (no semantic diff now) */
credishObject *db_lookup_write(credish_db *db, const char *key, int keylen) {
    return db_lookup(db, key, keylen);
}

int db_set(credish_db *db, const char *key, int keylen,
           credishObject *val, credish_store *store) {
    (void)store;
    sds k = sds_newlen(key, (size_t)keylen);
    int rc = dict_replace(db->keys, k, val);
    sds_free(k);
    return rc;
}

int db_del(credish_db *db, const char *key, int keylen, credish_store *store) {
    (void)store;
    sds tmp = sds_newlen(key, (size_t)keylen);
    int rc  = dict_delete(db->keys, tmp);
    dict_delete(db->expires, tmp);
    sds_free(tmp);
    return rc == 0 ? 1 : 0;
}

void db_set_expire(credish_db *db, const char *key, int keylen, int64_t deadline_ms) {
    sds tmp = sds_newlen(key, (size_t)keylen);
    dict_replace(db->expires, tmp, &deadline_ms);
    sds_free(tmp);
}

int64_t db_get_expire(credish_db *db, const char *key, int keylen) {
    if (dict_size(db->expires) == 0) return -1;
    sds tmp = sds_newlen(key, (size_t)keylen);
    if (!tmp) return -1;
    dict_entry *e = dict_find_ro(db->expires, tmp);
    sds_free(tmp);
    return e ? *(int64_t *)e->v.val : -1;
}

void db_remove_expire(credish_db *db, const char *key, int keylen) {
    if (dict_size(db->expires) == 0) return;
    sds tmp = sds_newlen(key, (size_t)keylen);
    if (!tmp) return;
    dict_delete(db->expires, tmp);
    sds_free(tmp);
}

void db_flush(credish_db *db) {
    if (!db) return;
    dict_free(db->keys);
    dict_free(db->expires);
    db->keys = dict_create(&keyspace_type);
    db->expires = dict_create(&expires_type);
}

void db_purge_expired(credish_db *db) {
    if (!db || dict_size(db->expires) == 0) return;
    size_t cap = dict_size(db->expires);
    sds *to_del = malloc(cap * sizeof(sds));
    if (!to_del) return;

    int64_t now = now_ms();
    size_t count = 0;
    dict_iterator *it = dict_iter_new(db->expires);
    if (it) {
        dict_entry *e;
        while ((e = dict_iter_next(it)) != NULL) {
            int64_t dl = *(int64_t *)e->v.val;
            if (now >= dl) {
                sds dup = sds_dup((sds)e->key);
                if (dup) to_del[count++] = dup;
            }
        }
        dict_iter_free(it);
    }

    for (size_t i = 0; i < count; i++) {
        dict_delete(db->keys, to_del[i]);
        dict_delete(db->expires, to_del[i]);
        sds_free(to_del[i]);
    }
    free(to_del);
}

/* ------------------------------------------------------------------ */
/* AOF command append                                                  */
/* ------------------------------------------------------------------ */

static void aof_write_record(credish_store *store, const char *cmd, int argc,
                             const char **argv, const size_t *argv_lens) {
    /* RESP-like inline format: *N\r\n$len\r\ndata\r\n... */
    size_t cmdlen = strlen(cmd);
    size_t total = (size_t)snprintf(NULL, 0, "*%d\r\n", argc + 1);
    total += (size_t)snprintf(NULL, 0, "$%zu\r\n", cmdlen) + cmdlen + 2;
    for (int i = 0; i < argc; i++) {
        size_t len = argv_lens[i];
        total += (size_t)snprintf(NULL, 0, "$%zu\r\n", len) + len + 2;
    }

    char *record = malloc(total);
    if (!record) return;

    char *p = record;
    p += sprintf(p, "*%d\r\n", argc + 1);
    p += sprintf(p, "$%zu\r\n", cmdlen);
    memcpy(p, cmd, cmdlen); p += cmdlen;
    memcpy(p, "\r\n", 2); p += 2;

    for (int i = 0; i < argc; i++) {
        size_t len = argv_lens[i];
        p += sprintf(p, "$%zu\r\n", len);
        memcpy(p, argv[i], len); p += len;
        memcpy(p, "\r\n", 2); p += 2;
    }

    fwrite(record, 1, (size_t)(p - record), store->aof_file);
    free(record);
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

