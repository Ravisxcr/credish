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

static int write_raw(FILE *file, const void *data, size_t len) {
    return fwrite(data, 1, len, file) == len ? 0 : -1;
}

static int write_u8(FILE *file, uint32_t *crc, uint8_t value) {
    if (write_raw(file, &value, 1) != 0) return -1;
    *crc = crc32_update(*crc, &value, 1);
    return 0;
}

static int write_u32(FILE *file, uint32_t *crc, uint32_t value) {
    uint8_t bytes[4] = { (uint8_t)(value >> 24), (uint8_t)(value >> 16),
                         (uint8_t)(value >> 8),  (uint8_t)value };
    if (write_raw(file, bytes, 4) != 0) return -1;
    *crc = crc32_update(*crc, bytes, 4);
    return 0;
}

static int write_i64(FILE *file, uint32_t *crc, int64_t value) {
    uint64_t raw_bits = (uint64_t)value;
    uint8_t bytes[8];
    for (int byte_idx = 7; byte_idx >= 0; byte_idx--) {
        bytes[byte_idx] = raw_bits & 0xFF;
        raw_bits >>= 8;
    }
    if (write_raw(file, bytes, 8) != 0) return -1;
    *crc = crc32_update(*crc, bytes, 8);
    return 0;
}

static int write_blob(FILE *file, uint32_t *crc, const char *data, uint32_t len) {
    if (write_u32(file, crc, len) != 0) return -1;
    if (write_raw(file, data, len) != 0) return -1;
    *crc = crc32_update(*crc, data, len);
    return 0;
}

static int write_sds(FILE *file, uint32_t *crc, sds str) {
    return write_blob(file, crc, str, (uint32_t)SDS_LEN(str));
}

/* ------------------------------------------------------------------ */
/* Value serialisation                                                  */
/* ------------------------------------------------------------------ */

static int save_string(FILE *file, uint32_t *crc, credishObject *obj) {
    sds str = (sds)obj->ptr;
    return write_sds(file, crc, str);
}

static int save_list(FILE *file, uint32_t *crc, credishObject *obj) {
    adlist *list_ptr = (adlist *)obj->ptr;
    if (write_u32(file, crc, (uint32_t)list_ptr->len) != 0) return -1;
    adlist_node *node = list_ptr->head;
    while (node) {
        if (write_sds(file, crc, (sds)node->value) != 0) return -1;
        node = node->next;
    }
    return 0;
}

static int save_hash(FILE *file, uint32_t *crc, credishObject *obj) {
    dict *hash_dict = (dict *)obj->ptr;
    if (write_u32(file, crc, (uint32_t)dict_size(hash_dict)) != 0) return -1;
    dict_iterator *dict_iter = dict_iter_new(hash_dict);
    if (!dict_iter) return -1;
    dict_entry *entry;
    while ((entry = dict_iter_next(dict_iter))) {
        if (write_sds(file, crc, (sds)entry->key) != 0 ||
            write_sds(file, crc, (sds)entry->v.val) != 0) {
            dict_iter_free(dict_iter);
            return -1;
        }
    }
    dict_iter_free(dict_iter);
    return 0;
}

static int save_set(FILE *file, uint32_t *crc, credishObject *obj) {
    dict *set_dict = (dict *)obj->ptr;
    if (write_u32(file, crc, (uint32_t)dict_size(set_dict)) != 0) return -1;
    dict_iterator *dict_iter = dict_iter_new(set_dict);
    if (!dict_iter) return -1;
    dict_entry *entry;
    while ((entry = dict_iter_next(dict_iter)))
        if (write_sds(file, crc, (sds)entry->key) != 0) {
            dict_iter_free(dict_iter);
            return -1;
        }
    dict_iter_free(dict_iter);
    return 0;
}

static int save_zset(FILE *file, uint32_t *crc, credishObject *obj) {
    zset *zset_ptr = (zset *)obj->ptr;
    if (write_u32(file, crc, (uint32_t)dict_size(zset_ptr->dict)) != 0) return -1;
    dict_iterator *dict_iter = dict_iter_new(zset_ptr->dict);
    if (!dict_iter) return -1;
    dict_entry *entry;
    while ((entry = dict_iter_next(dict_iter))) {
        if (write_sds(file, crc, (sds)entry->key) != 0) {
            dict_iter_free(dict_iter);
            return -1;
        }
        double score = *(double *)entry->v.val;
        uint64_t raw_bits;
        memcpy(&raw_bits, &score, 8);
        uint8_t bytes[8];
        for (int byte_idx = 7; byte_idx >= 0; byte_idx--) {
            bytes[byte_idx] = raw_bits & 0xFF;
            raw_bits >>= 8;
        }
        if (write_raw(file, bytes, 8) != 0) {
            dict_iter_free(dict_iter);
            return -1;
        }
        *crc = crc32_update(*crc, bytes, 8);
    }
    dict_iter_free(dict_iter);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Save                                                                 */
/* ------------------------------------------------------------------ */

int rdb_save(credish_store *store) {
    char rdb_file_path[600];
    rdb_path(rdb_file_path, sizeof(rdb_file_path), store->config.data_dir);
    char tmp_path[608];
    rdb_tmp_path(tmp_path, sizeof(tmp_path), store->config.data_dir);
    remove(tmp_path);

    FILE *file = fopen(tmp_path, "wb");
    if (!file) return -1;

    uint32_t crc = 0;
    /* Magic + version */
    size_t magic_len = strlen(RDB_MAGIC);
    if (write_raw(file, RDB_MAGIC, magic_len) != 0) goto fail;
    crc = crc32_update(crc, RDB_MAGIC, magic_len);
    if (write_u8(file, &crc, RDB_VERSION) != 0) goto fail;

    for (int db_index = 0; db_index < CREDISH_DB_COUNT; db_index++) {
        credish_db *database = &store->dbs[db_index];
        if (dict_size(database->keys) == 0) continue;

        uint32_t live_count = 0;
        dict_iterator *count_iter = dict_iter_new(database->keys);
        if (!count_iter) goto fail;
        dict_entry *count_entry;
        while ((count_entry = dict_iter_next(count_iter))) {
            sds key_sds = (sds)count_entry->key;
            if (!db_is_expired(database, key_sds, (int)SDS_LEN(key_sds)))
                live_count++;
        }
        dict_iter_free(count_iter);
        if (live_count == 0) continue;

        if (write_u8(file, &crc, SECTION_DB) != 0 ||
            write_u32(file, &crc, (uint32_t)db_index) != 0 ||
            write_u32(file, &crc, live_count) != 0)
            goto fail;

        dict_iterator *dict_iter = dict_iter_new(database->keys);
        if (!dict_iter) goto fail;
        dict_entry *entry;
        while ((entry = dict_iter_next(dict_iter))) {
            sds key_sds = (sds)entry->key;
            if (db_is_expired(database, key_sds, (int)SDS_LEN(key_sds))) continue;

            credishObject *obj = (credishObject *)entry->v.val;
            if (write_u8(file, &crc, (uint8_t)obj->type) != 0) { dict_iter_free(dict_iter); goto fail; }

            if (write_sds(file, &crc, key_sds) != 0) { dict_iter_free(dict_iter); goto fail; }

            /* Expiry */
            int64_t deadline_ms = db_get_expire(database, key_sds, (int)SDS_LEN(key_sds));
            if (deadline_ms >= 0) {
                if (write_u8(file, &crc, 1) != 0 || write_i64(file, &crc, deadline_ms) != 0) {
                    dict_iter_free(dict_iter);
                    goto fail;
                }
            } else if (write_u8(file, &crc, 0) != 0) {
                dict_iter_free(dict_iter);
                goto fail;
            }

            if (write_u8(file, &crc, (uint8_t)obj->encoding) != 0) { dict_iter_free(dict_iter); goto fail; }

            switch (obj->type) {
            case OBJ_STRING: if (save_string(file, &crc, obj) != 0) { dict_iter_free(dict_iter); goto fail; } break;
            case OBJ_LIST:   if (save_list(file, &crc, obj) != 0)   { dict_iter_free(dict_iter); goto fail; } break;
            case OBJ_HASH:   if (save_hash(file, &crc, obj) != 0)   { dict_iter_free(dict_iter); goto fail; } break;
            case OBJ_SET:    if (save_set(file, &crc, obj) != 0)    { dict_iter_free(dict_iter); goto fail; } break;
            case OBJ_ZSET:   if (save_zset(file, &crc, obj) != 0)   { dict_iter_free(dict_iter); goto fail; } break;
            default: dict_iter_free(dict_iter); goto fail;
            }
        }
        dict_iter_free(dict_iter);
    }

    if (write_u8(file, &crc, SECTION_EOF) != 0) goto fail;
    uint32_t final_crc = crc;
    uint8_t crc_bytes[4] = { (uint8_t)(final_crc >> 24), (uint8_t)(final_crc >> 16),
                             (uint8_t)(final_crc >> 8),  (uint8_t)final_crc };
    if (write_raw(file, crc_bytes, 4) != 0) goto fail;
    if (credish_fsync_file(file) != 0) goto fail;
    if (fclose(file) != 0) { remove(tmp_path); return -1; }
    if (rename(tmp_path, rdb_file_path) != 0) { remove(tmp_path); return -1; }
    credish_fsync_parent_dir(rdb_file_path);
    store->last_save_time = (int64_t)time(NULL);
    if (store->config.persist_mode == PERSIST_HYBRID)
        aof_reset(store);
    return 0;

fail:
    fclose(file);
    remove(tmp_path);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Load                                                                 */
/* ------------------------------------------------------------------ */

static int read_bytes(FILE *file, void *buf, size_t len, uint32_t *crc, int *read_err) {
    if (*read_err) return -1;
    if (len > 0 && fread(buf, 1, len, file) != len) {
        *read_err = 1;
        return -1;
    }
    if (crc && len > 0)
        *crc = crc32_update(*crc, buf, len);
    return 0;
}

static uint8_t read_u8(FILE *file, uint32_t *crc, int *read_err) {
    uint8_t value = 0;
    read_bytes(file, &value, 1, crc, read_err);
    return value;
}

static uint32_t read_u32(FILE *file, uint32_t *crc, int *read_err) {
    uint8_t bytes[4] = {0};
    if (read_bytes(file, bytes, 4, crc, read_err) != 0) return 0;
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8)  |  (uint32_t)bytes[3];
}

static int64_t read_i64(FILE *file, uint32_t *crc, int *read_err) {
    uint8_t bytes[8] = {0};
    if (read_bytes(file, bytes, 8, crc, read_err) != 0) return 0;
    uint64_t raw_bits = 0;
    for (int byte_idx = 0; byte_idx < 8; byte_idx++)
        raw_bits = (raw_bits << 8) | bytes[byte_idx];
    return (int64_t)raw_bits;
}

static sds read_sds(FILE *file, uint32_t *crc, int *read_err) {
    uint32_t len = read_u32(file, crc, read_err);
    if (*read_err || len > SDS_MAX_ALLOC) {
        *read_err = 1;
        return NULL;
    }
    sds str = sds_newlen(NULL, (size_t)len);
    if (!str) {
        *read_err = 1;
        return NULL;
    }
    if (read_bytes(file, str, (size_t)len, crc, read_err) != 0) {
        sds_free(str);
        return NULL;
    }
    str[len] = '\0';
    return str;
}

int rdb_load(credish_store *store) {
    char rdb_file_path[600];
    rdb_path(rdb_file_path, sizeof(rdb_file_path), store->config.data_dir);
    char tmp_path[608];
    rdb_tmp_path(tmp_path, sizeof(tmp_path), store->config.data_dir);
    remove(tmp_path);

    FILE *file = fopen(rdb_file_path, "rb");
    if (!file) return -1;

    uint32_t crc = 0;
    int read_err = 0;
    char magic[12] = {0};
    size_t magic_len = strlen(RDB_MAGIC);
    if (read_bytes(file, magic, magic_len, &crc, &read_err) != 0 ||
        memcmp(magic, RDB_MAGIC, magic_len) != 0) {
        fclose(file);
        return -1;
    }
    uint8_t version = read_u8(file, &crc, &read_err);
    if (read_err || (version != 1 && version != RDB_VERSION)) {
        fclose(file);
        return -1;
    }

    while (1) {
        uint8_t section = read_u8(file, &crc, &read_err);
        if (read_err) goto corrupt;
        if (section == SECTION_EOF) break;
        if (section != SECTION_DB) goto corrupt;

        uint32_t db_id = read_u32(file, &crc, &read_err);
        if (read_err || db_id >= CREDISH_DB_COUNT) goto corrupt;
        credish_db *database = &store->dbs[db_id];
        uint32_t key_count = read_u32(file, &crc, &read_err);
        if (read_err) goto corrupt;

        for (uint32_t key_idx = 0; key_idx < key_count; key_idx++) {
            int obj_type = (int)read_u8(file, &crc, &read_err);
            sds key_sds = read_sds(file, &crc, &read_err);
            if (read_err || !key_sds) { sds_free(key_sds); goto corrupt; }

            uint8_t has_expire = read_u8(file, &crc, &read_err);
            int64_t deadline_ms = has_expire ? read_i64(file, &crc, &read_err) : -1;
            int encoding = version >= 2 ? (int)read_u8(file, &crc, &read_err) : OBJ_ENCODING_RAW;
            if (read_err) { sds_free(key_sds); goto corrupt; }

            credishObject *obj = NULL;
            switch (obj_type) {
            case OBJ_STRING: {
                sds value_sds = read_sds(file, &crc, &read_err);
                if (read_err || !value_sds) { sds_free(value_sds); sds_free(key_sds); goto corrupt; }
                obj = obj_steal_string_encoded(value_sds, encoding);
                if (!obj) sds_free(value_sds);
                break;
            }
            case OBJ_LIST: {
                obj = obj_create_list();
                uint32_t elem_count = read_u32(file, &crc, &read_err);
                if (!obj || read_err) { obj_free(obj); sds_free(key_sds); goto corrupt; }
                for (uint32_t elem_idx = 0; elem_idx < elem_count; elem_idx++) {
                    sds elem_sds = read_sds(file, &crc, &read_err);
                    if (read_err || !elem_sds) { sds_free(elem_sds); obj_free(obj); sds_free(key_sds); goto corrupt; }
                    adlist_push_tail((adlist *)obj->ptr, elem_sds);
                }
                break;
            }
            case OBJ_HASH: {
                obj = obj_create_hash();
                uint32_t field_count = read_u32(file, &crc, &read_err);
                if (!obj || read_err) { obj_free(obj); sds_free(key_sds); goto corrupt; }
                dict *hash_dict = (dict *)obj->ptr;
                for (uint32_t field_idx = 0; field_idx < field_count; field_idx++) {
                    sds field_sds = read_sds(file, &crc, &read_err);
                    sds val_sds   = read_sds(file, &crc, &read_err);
                    if (read_err || !field_sds || !val_sds) {
                        sds_free(field_sds); sds_free(val_sds);
                        obj_free(obj); sds_free(key_sds); goto corrupt;
                    }
                    dict_replace(hash_dict, field_sds, val_sds);
                    sds_free(field_sds); sds_free(val_sds);
                }
                break;
            }
            case OBJ_SET: {
                obj = obj_create_set();
                uint32_t member_count = read_u32(file, &crc, &read_err);
                if (!obj || read_err) { obj_free(obj); sds_free(key_sds); goto corrupt; }
                dict *set_dict = (dict *)obj->ptr;
                for (uint32_t member_idx = 0; member_idx < member_count; member_idx++) {
                    sds member_sds = read_sds(file, &crc, &read_err);
                    if (read_err || !member_sds) { sds_free(member_sds); obj_free(obj); sds_free(key_sds); goto corrupt; }
                    dict_add(set_dict, member_sds, NULL);
                    sds_free(member_sds);
                }
                break;
            }
            case OBJ_ZSET: {
                obj = obj_create_zset();
                uint32_t member_count = read_u32(file, &crc, &read_err);
                if (!obj || read_err) { obj_free(obj); sds_free(key_sds); goto corrupt; }
                zset *zset_ptr = (zset *)obj->ptr;
                for (uint32_t member_idx = 0; member_idx < member_count; member_idx++) {
                    sds member_sds = read_sds(file, &crc, &read_err);
                    uint8_t bytes[8] = {0};
                    if (read_err || !member_sds || read_bytes(file, bytes, 8, &crc, &read_err) != 0) {
                        sds_free(member_sds); obj_free(obj); sds_free(key_sds); goto corrupt;
                    }
                    uint64_t raw_bits = 0;
                    for (int byte_idx = 0; byte_idx < 8; byte_idx++)
                        raw_bits = (raw_bits << 8) | bytes[byte_idx];
                    double score;
                    memcpy(&score, &raw_bits, 8);
                    dict_replace(zset_ptr->dict, member_sds, &score);
                    zsl_insert(zset_ptr->zsl, score, sds_dup(member_sds));
                    sds_free(member_sds);
                }
                break;
            }
            default:
                sds_free(key_sds); goto corrupt;
            }

            if (obj) {
                if (deadline_ms >= 0 && credish_now_ms() >= deadline_ms) {
                    obj_free(obj);
                } else {
                    dict_replace(database->keys, key_sds, obj);
                    if (deadline_ms >= 0) db_set_expire(database, key_sds, (int)SDS_LEN(key_sds), deadline_ms);
                }
            }
            sds_free(key_sds);
        }
    }

    uint32_t stored_crc = read_u32(file, NULL, &read_err);
    fclose(file);
    if (read_err || stored_crc != crc) {
        for (int db_index = 0; db_index < CREDISH_DB_COUNT; db_index++)
            db_flush(&store->dbs[db_index]);
        return -1;
    }
    return 0;

corrupt:
    fclose(file);
    for (int db_index = 0; db_index < CREDISH_DB_COUNT; db_index++)
        db_flush(&store->dbs[db_index]);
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

    credish_mutex_lock(&store->lifecycle_lock);
    store->bgsave_active = 0;
    credish_mutex_unlock(&store->lifecycle_lock);
    return NULL;
}

int rdb_bgsave(credish_store *store) {
    credish_mutex_lock(&store->lifecycle_lock);
    if (store->closing || store->bgsave_active) {
        credish_mutex_unlock(&store->lifecycle_lock);
        return -1;
    }
    store->bgsave_active = 1;
    credish_mutex_unlock(&store->lifecycle_lock);

    credish_thread_t bg_thread;
    if (credish_thread_create(&bg_thread, bgsave_fn, store) != 0) {
        credish_mutex_lock(&store->lifecycle_lock);
        store->bgsave_active = 0;
        credish_mutex_unlock(&store->lifecycle_lock);
        return -1;
    }
    credish_thread_detach(bg_thread);
    return 0;
}
