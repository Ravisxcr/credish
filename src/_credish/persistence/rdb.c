/*
 * RDB persistence — binary snapshot format.
 *
 * File layout:
 *   CREDISH_RDB\n          — 10-byte magic
 *   uint8  version         — format version (currently 1)
 *   [ for each non-empty db:
 *       uint8  SECTION_DB
 *       uint32 db_id
 *       uint32 key_count
 *       [ for each key:
 *           uint8  type        (OBJ_STRING | OBJ_LIST | ...)
 *           uint32 key_len
 *           char[] key
 *           uint8  has_expire
 *           int64  expire_ms   (only if has_expire)
 *           <type-specific value encoding>
 *       ]
 *   ]
 *   uint8  SECTION_EOF
 *   uint32 crc32            — checksum of everything above
 */

#include "rdb.h"
#include "aof.h"
#include "../db.h"
#include "../sds.h"
#include "../object.h"
#include "../adlist.h"
#include "../skiplist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "platform.h"

#define RDB_MAGIC    "CREDISH_RDB\n"
#define RDB_VERSION  2
#define SECTION_DB   0xFE
#define SECTION_EOF  0xFF

static char rdb_path(char *buf, size_t len, const char *data_dir) {
    snprintf(buf, len, "%s/credish.rdb", data_dir);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Simple CRC32 (table-based)                                          */
/* ------------------------------------------------------------------ */

static uint32_t crc32_table[256];
static int       crc32_init_done = 0;

static void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        crc32_table[i] = c;
    }
    crc32_init_done = 1;
}

static uint32_t crc32_update(uint32_t crc, const void *buf, size_t len) {
    if (!crc32_init_done) crc32_init();
    const uint8_t *p = (const uint8_t *)buf;
    crc = ~crc;
    for (size_t i = 0; i < len; i++)
        crc = crc32_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ */
/* Write helpers                                                        */
/* ------------------------------------------------------------------ */

static int rdb_tmp_path(char *buf, size_t len, const char *data_dir) {
    char path[600];
    rdb_path(path, sizeof(path), data_dir);
    snprintf(buf, len, "%s.tmp", path);
    return 0;
}

static int w_raw(FILE *f, const void *data, size_t len) {
    return fwrite(data, 1, len, f) == len ? 0 : -1;
}

static int w_u8(FILE *f, uint32_t *crc, uint8_t v) {
    if (w_raw(f, &v, 1) != 0) return -1;
    *crc = crc32_update(*crc, &v, 1);
    return 0;
}

static int w_u32(FILE *f, uint32_t *crc, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 8),  (uint8_t)v };
    if (w_raw(f, b, 4) != 0) return -1;
    *crc = crc32_update(*crc, b, 4);
    return 0;
}

static int w_i64(FILE *f, uint32_t *crc, int64_t v) {
    uint64_t u = (uint64_t)v;
    uint8_t b[8];
    for (int i = 7; i >= 0; i--) { b[i] = u & 0xFF; u >>= 8; }
    if (w_raw(f, b, 8) != 0) return -1;
    *crc = crc32_update(*crc, b, 8);
    return 0;
}

static int w_blob(FILE *f, uint32_t *crc, const char *data, uint32_t len) {
    if (w_u32(f, crc, len) != 0) return -1;
    if (w_raw(f, data, len) != 0) return -1;
    *crc = crc32_update(*crc, data, len);
    return 0;
}

static int w_sds(FILE *f, uint32_t *crc, sds s) {
    return w_blob(f, crc, s, (uint32_t)SDS_LEN(s));
}

/* ------------------------------------------------------------------ */
/* Value serialisation                                                  */
/* ------------------------------------------------------------------ */

static int save_string(FILE *f, uint32_t *crc, credishObject *o) {
    sds s = (sds)o->ptr;
    return w_sds(f, crc, s);
}

static int save_list(FILE *f, uint32_t *crc, credishObject *o) {
    adlist *l = (adlist *)o->ptr;
    if (w_u32(f, crc, (uint32_t)l->len) != 0) return -1;
    adlist_node *n = l->head;
    while (n) {
        if (w_sds(f, crc, (sds)n->value) != 0) return -1;
        n = n->next;
    }
    return 0;
}

static int save_hash(FILE *f, uint32_t *crc, credishObject *o) {
    dict *d = (dict *)o->ptr;
    if (w_u32(f, crc, (uint32_t)dict_size(d)) != 0) return -1;
    dict_iterator *it = dict_iter_new(d);
    if (!it) return -1;
    dict_entry *e;
    while ((e = dict_iter_next(it))) {
        if (w_sds(f, crc, (sds)e->key) != 0 || w_sds(f, crc, (sds)e->v.val) != 0) {
            dict_iter_free(it);
            return -1;
        }
    }
    dict_iter_free(it);
    return 0;
}

static int save_set(FILE *f, uint32_t *crc, credishObject *o) {
    dict *d = (dict *)o->ptr;
    if (w_u32(f, crc, (uint32_t)dict_size(d)) != 0) return -1;
    dict_iterator *it = dict_iter_new(d);
    if (!it) return -1;
    dict_entry *e;
    while ((e = dict_iter_next(it)))
        if (w_sds(f, crc, (sds)e->key) != 0) {
            dict_iter_free(it);
            return -1;
        }
    dict_iter_free(it);
    return 0;
}

static int save_zset(FILE *f, uint32_t *crc, credishObject *o) {
    zset *zs = (zset *)o->ptr;
    if (w_u32(f, crc, (uint32_t)dict_size(zs->dict)) != 0) return -1;
    dict_iterator *it = dict_iter_new(zs->dict);
    if (!it) return -1;
    dict_entry *e;
    while ((e = dict_iter_next(it))) {
        if (w_sds(f, crc, (sds)e->key) != 0) {
            dict_iter_free(it);
            return -1;
        }
        double score = *(double *)e->v.val;
        uint64_t raw;
        memcpy(&raw, &score, 8);
        uint8_t b[8];
        for (int i = 7; i >= 0; i--) { b[i] = raw & 0xFF; raw >>= 8; }
        if (w_raw(f, b, 8) != 0) {
            dict_iter_free(it);
            return -1;
        }
        *crc = crc32_update(*crc, b, 8);
    }
    dict_iter_free(it);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Save                                                                 */
/* ------------------------------------------------------------------ */

int rdb_save(credish_store *store) {
    char path[600];
    rdb_path(path, sizeof(path), store->config.data_dir);
    char tmp[608];
    rdb_tmp_path(tmp, sizeof(tmp), store->config.data_dir);
    remove(tmp);

    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;

    uint32_t crc = 0;
    /* Magic + version */
    size_t mlen = strlen(RDB_MAGIC);
    if (w_raw(f, RDB_MAGIC, mlen) != 0) goto fail;
    crc = crc32_update(crc, RDB_MAGIC, mlen);
    if (w_u8(f, &crc, RDB_VERSION) != 0) goto fail;

    for (int i = 0; i < CREDISH_DB_COUNT; i++) {
        credish_db *db = &store->dbs[i];
        if (dict_size(db->keys) == 0) continue;

        uint32_t live_count = 0;
        dict_iterator *count_it = dict_iter_new(db->keys);
        if (!count_it) goto fail;
        dict_entry *ce;
        while ((ce = dict_iter_next(count_it))) {
            sds key = (sds)ce->key;
            if (!db_is_expired(db, key, (int)SDS_LEN(key)))
                live_count++;
        }
        dict_iter_free(count_it);
        if (live_count == 0) continue;

        if (w_u8(f, &crc, SECTION_DB) != 0 ||
            w_u32(f, &crc, (uint32_t)i) != 0 ||
            w_u32(f, &crc, live_count) != 0)
            goto fail;

        dict_iterator *it = dict_iter_new(db->keys);
        if (!it) goto fail;
        dict_entry    *e;
        while ((e = dict_iter_next(it))) {
            sds key = (sds)e->key;
            if (db_is_expired(db, key, (int)SDS_LEN(key))) continue;

            credishObject *o = (credishObject *)e->v.val;
            if (w_u8(f, &crc, (uint8_t)o->type) != 0) { dict_iter_free(it); goto fail; }

            if (w_sds(f, &crc, key) != 0) { dict_iter_free(it); goto fail; }

            /* Expiry */
            int64_t dl = db_get_expire(db, key, (int)SDS_LEN(key));
            if (dl >= 0) {
                if (w_u8(f, &crc, 1) != 0 || w_i64(f, &crc, dl) != 0) { dict_iter_free(it); goto fail; }
            } else if (w_u8(f, &crc, 0) != 0) { dict_iter_free(it); goto fail; }

            if (w_u8(f, &crc, (uint8_t)o->encoding) != 0) { dict_iter_free(it); goto fail; }

            switch (o->type) {
            case OBJ_STRING: if (save_string(f, &crc, o) != 0) { dict_iter_free(it); goto fail; } break;
            case OBJ_LIST:   if (save_list(f, &crc, o) != 0)   { dict_iter_free(it); goto fail; } break;
            case OBJ_HASH:   if (save_hash(f, &crc, o) != 0)   { dict_iter_free(it); goto fail; } break;
            case OBJ_SET:    if (save_set(f, &crc, o) != 0)    { dict_iter_free(it); goto fail; } break;
            case OBJ_ZSET:   if (save_zset(f, &crc, o) != 0)   { dict_iter_free(it); goto fail; } break;
            default: dict_iter_free(it); goto fail;
            }
        }
        dict_iter_free(it);
    }

    if (w_u8(f, &crc, SECTION_EOF) != 0) goto fail;
    uint32_t final_crc = crc;
    uint8_t cb[4] = { (uint8_t)(final_crc >> 24), (uint8_t)(final_crc >> 16),
                      (uint8_t)(final_crc >> 8),  (uint8_t)final_crc };
    if (w_raw(f, cb, 4) != 0) goto fail;
    if (credish_fsync_file(f) != 0) goto fail;
    if (fclose(f) != 0) { remove(tmp); return -1; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    credish_fsync_parent_dir(path);
    store->last_save_time = (int64_t)time(NULL);
    if (store->config.persist_mode == PERSIST_HYBRID)
        aof_reset(store);
    return 0;

fail:
    fclose(f);
    remove(tmp);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Load                                                                 */
/* ------------------------------------------------------------------ */

static int r_bytes(FILE *f, void *buf, size_t len, uint32_t *crc, int *err) {
    if (*err) return -1;
    if (len > 0 && fread(buf, 1, len, f) != len) {
        *err = 1;
        return -1;
    }
    if (crc && len > 0)
        *crc = crc32_update(*crc, buf, len);
    return 0;
}

static uint8_t r_u8(FILE *f, uint32_t *crc, int *err) {
    uint8_t v = 0;
    r_bytes(f, &v, 1, crc, err);
    return v;
}

static uint32_t r_u32(FILE *f, uint32_t *crc, int *err) {
    uint8_t b[4] = {0};
    if (r_bytes(f, b, 4, crc, err) != 0) return 0;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
}

static int64_t r_i64(FILE *f, uint32_t *crc, int *err) {
    uint8_t b[8] = {0};
    if (r_bytes(f, b, 8, crc, err) != 0) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | b[i];
    return (int64_t)v;
}

static sds r_sds(FILE *f, uint32_t *crc, int *err) {
    uint32_t len = r_u32(f, crc, err);
    if (*err || len > SDS_MAX_ALLOC) {
        *err = 1;
        return NULL;
    }
    sds s = sds_newlen(NULL, (size_t)len);
    if (!s) {
        *err = 1;
        return NULL;
    }
    if (r_bytes(f, s, (size_t)len, crc, err) != 0) {
        sds_free(s);
        return NULL;
    }
    s[len] = '\0';
    return s;
}

int rdb_load(credish_store *store) {
    char path[600];
    rdb_path(path, sizeof(path), store->config.data_dir);
    char tmp[608];
    rdb_tmp_path(tmp, sizeof(tmp), store->config.data_dir);
    remove(tmp);

    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    uint32_t crc = 0;
    int err = 0;
    char magic[12] = {0};
    size_t mlen = strlen(RDB_MAGIC);
    if (r_bytes(f, magic, mlen, &crc, &err) != 0 || memcmp(magic, RDB_MAGIC, mlen) != 0) {
        fclose(f); return -1;
    }
    uint8_t ver = r_u8(f, &crc, &err);
    if (err || (ver != 1 && ver != RDB_VERSION)) { fclose(f); return -1; }

    while (1) {
        uint8_t section = r_u8(f, &crc, &err);
        if (err) goto corrupt;
        if (section == SECTION_EOF) break;
        if (section != SECTION_DB) goto corrupt;

        uint32_t db_id_u = r_u32(f, &crc, &err);
        if (err || db_id_u >= CREDISH_DB_COUNT) goto corrupt;
        credish_db *db = &store->dbs[db_id_u];
        uint32_t count = r_u32(f, &crc, &err);
        if (err) goto corrupt;

        for (uint32_t i = 0; i < count; i++) {
            int type = (int)r_u8(f, &crc, &err);
            sds key  = r_sds(f, &crc, &err);
            if (err || !key) { sds_free(key); goto corrupt; }

            uint8_t has_exp = r_u8(f, &crc, &err);
            int64_t dl = has_exp ? r_i64(f, &crc, &err) : -1;
            int encoding = ver >= 2 ? (int)r_u8(f, &crc, &err) : OBJ_ENCODING_RAW;
            if (err) { sds_free(key); goto corrupt; }

            credishObject *o = NULL;
            switch (type) {
            case OBJ_STRING: {
                sds val = r_sds(f, &crc, &err);
                if (err || !val) { sds_free(val); sds_free(key); goto corrupt; }
                o = obj_steal_string_encoded(val, encoding);
                if (!o) sds_free(val);
                break;
            }
            case OBJ_LIST: {
                o = obj_create_list();
                uint32_t n = r_u32(f, &crc, &err);
                if (!o || err) { obj_free(o); sds_free(key); goto corrupt; }
                for (uint32_t j = 0; j < n; j++) {
                    sds elem = r_sds(f, &crc, &err);
                    if (err || !elem) { sds_free(elem); obj_free(o); sds_free(key); goto corrupt; }
                    adlist_push_tail((adlist *)o->ptr, elem);
                }
                break;
            }
            case OBJ_HASH: {
                o = obj_create_hash();
                uint32_t n = r_u32(f, &crc, &err);
                if (!o || err) { obj_free(o); sds_free(key); goto corrupt; }
                dict *d = (dict *)o->ptr;
                for (uint32_t j = 0; j < n; j++) {
                    sds field = r_sds(f, &crc, &err);
                    sds val   = r_sds(f, &crc, &err);
                    if (err || !field || !val) {
                        sds_free(field); sds_free(val);
                        obj_free(o); sds_free(key); goto corrupt;
                    }
                    dict_replace(d, field, val);
                    sds_free(field); sds_free(val);
                }
                break;
            }
            case OBJ_SET: {
                o = obj_create_set();
                uint32_t n = r_u32(f, &crc, &err);
                if (!o || err) { obj_free(o); sds_free(key); goto corrupt; }
                dict *d = (dict *)o->ptr;
                for (uint32_t j = 0; j < n; j++) {
                    sds member = r_sds(f, &crc, &err);
                    if (err || !member) { sds_free(member); obj_free(o); sds_free(key); goto corrupt; }
                    dict_add(d, member, NULL);
                    sds_free(member);
                }
                break;
            }
            case OBJ_ZSET: {
                o = obj_create_zset();
                uint32_t n = r_u32(f, &crc, &err);
                if (!o || err) { obj_free(o); sds_free(key); goto corrupt; }
                zset *zs = (zset *)o->ptr;
                for (uint32_t j = 0; j < n; j++) {
                    sds member = r_sds(f, &crc, &err);
                    uint8_t b[8] = {0};
                    if (err || !member || r_bytes(f, b, 8, &crc, &err) != 0) {
                        sds_free(member); obj_free(o); sds_free(key); goto corrupt;
                    }
                    uint64_t raw = 0;
                    for (int k = 0; k < 8; k++) raw = (raw << 8) | b[k];
                    double score; memcpy(&score, &raw, 8);
                    dict_replace(zs->dict, member, &score);
                    zsl_insert(zs->zsl, score, sds_dup(member));
                    sds_free(member);
                }
                break;
            }
            default:
                sds_free(key); goto corrupt;
            }

            if (o) {
                if (dl >= 0 && credish_now_ms() >= dl) {
                    obj_free(o);
                } else {
                    dict_replace(db->keys, key, o);
                    if (dl >= 0) db_set_expire(db, key, (int)SDS_LEN(key), dl);
                }
            }
            sds_free(key);
        }
    }

    uint32_t stored_crc = r_u32(f, NULL, &err);
    fclose(f);
    if (err || stored_crc != crc) {
        for (int i = 0; i < CREDISH_DB_COUNT; i++)
            db_flush(&store->dbs[i]);
        return -1;
    }
    return 0;

corrupt:
    fclose(f);
    for (int i = 0; i < CREDISH_DB_COUNT; i++)
        db_flush(&store->dbs[i]);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Background save (fork-free: run in a thread)                        */
/* ------------------------------------------------------------------ */

static void *bgsave_fn(void *arg) {
    credish_store *store = (credish_store *)arg;
    credish_rwlock_wrlock(&store->lock);
    rdb_save(store);
    credish_rwlock_wrunlock(&store->lock);
    return NULL;
}

int rdb_bgsave(credish_store *store) {
    credish_thread_t t;
    if (credish_thread_create(&t, bgsave_fn, store) != 0)
        return -1;
    credish_thread_detach(t);
    return 0;
}
