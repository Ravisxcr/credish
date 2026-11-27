/*
 * AOF persistence — append-only command log.
 *
 * Format: RESP-like inline records written by aof_append_len() in db.c.
 * On load, each record is parsed and re-executed against the db layer.
 *
 * Crash recovery:
 *   If credish.pid exists at open time, the previous session was unclean.
 *   In that case we do a full AOF replay (the pid file is removed on clean close).
 */

#include "aof.h"
#include "../db.h"
#include "../object.h"
#include "../sds.h"
#include "../adlist.h"
#include "../dict.h"
#include "../skiplist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#define AOF_WRITE_BUFFER_SIZE (1024 * 1024)
#define AOF_REPLAY_BUFFER_SIZE (1024 * 1024)

static void aof_path(char *buf, size_t len, const char *data_dir) {
    snprintf(buf, len, "%s/credish.aof", data_dir);
}

int aof_open(credish_store *store) {
    char path[600];
    aof_path(path, sizeof(path), store->config.data_dir);
    store->aof_file = fopen(path, "ab");
    if (store->aof_file) {
        store->aof_write_buf = malloc(AOF_WRITE_BUFFER_SIZE);
        if (store->aof_write_buf)
            setvbuf(store->aof_file, store->aof_write_buf, _IOFBF, AOF_WRITE_BUFFER_SIZE);
    }
    return store->aof_file ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Parse helpers                                                        */
/* ------------------------------------------------------------------ */

/* Read one RESP bulk string $<len>\r\n<data>\r\n
 * Returns malloc'd buffer (caller frees) or NULL on error/EOF. */
static char *read_bulk(FILE *file, size_t *out_len) {
    char line[256];
    if (!fgets(line, sizeof(line), file)) return NULL;
    if (line[0] != '$') return NULL;
    long long bulk_len = atoll(line + 1);
    if (bulk_len < 0 || (size_t)bulk_len > SDS_MAX_ALLOC) return NULL;
    char *buf = malloc((size_t)bulk_len + 1);
    if (!buf) return NULL;
    if (bulk_len > 0 && fread(buf, 1, (size_t)bulk_len, file) != (size_t)bulk_len) {
        free(buf);
        return NULL;
    }
    buf[bulk_len] = '\0';
    /* consume \r\n */
    if (fgetc(file) != '\r' || fgetc(file) != '\n') {
        free(buf);
        return NULL;
    }
    *out_len = (size_t)bulk_len;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Command replay                                                       */
/* ------------------------------------------------------------------ */

/*
 * Re-execute a parsed command array against the store.
 * Only mutating commands are stored in the AOF, so we implement
 * a minimal replay-only dispatcher here.
 */
static void replay_cmd(credish_store *store, int db_id, int argc, char **argv, size_t *argv_lens) {
    if (argc < 1) return;
    credish_db *database = store_select_db(store, db_id);
    if (!database) return;
    char *cmd = argv[0];

#define ARGC_MIN(min_args) if (argc < (min_args)) return

    if (credish_strcasecmp(cmd, "SET") == 0) {
        ARGC_MIN(3);
        int encoding = OBJ_ENCODING_RAW;
        int has_expire = 0;
        int64_t deadline_ms = -1;
        for (int arg_idx = 3; arg_idx + 1 < argc; arg_idx++) {
            if (credish_strcasecmp(argv[arg_idx], "FMT") == 0) {
                encoding = atoi(argv[arg_idx + 1]);
                arg_idx++;
            } else if (credish_strcasecmp(argv[arg_idx], "EX") == 0) {
                int64_t expire_sec = atoll(argv[arg_idx + 1]);
                deadline_ms = credish_now_ms() + expire_sec * 1000LL;
                has_expire = 1;
                arg_idx++;
            } else if (credish_strcasecmp(argv[arg_idx], "PX") == 0) {
                int64_t expire_ms = atoll(argv[arg_idx + 1]);
                deadline_ms = credish_now_ms() + expire_ms;
                has_expire = 1;
                arg_idx++;
            } else if (credish_strcasecmp(argv[arg_idx], "PXAT") == 0) {
                deadline_ms = atoll(argv[arg_idx + 1]);
                has_expire = 1;
                arg_idx++;
            }
        }
        if (has_expire && credish_now_ms() >= deadline_ms) {
            db_del(database, argv[1], (int)argv_lens[1], store);
        } else {
            credishObject *obj = obj_create_string_encoded(argv[2], (int)argv_lens[2], encoding);
            if (obj) {
                db_set(database, argv[1], (int)argv_lens[1], obj, store);
                if (has_expire)
                    db_set_expire(database, argv[1], (int)argv_lens[1], deadline_ms);
                else
                    db_remove_expire(database, argv[1], (int)argv_lens[1]);
            }
        }
    } else if (credish_strcasecmp(cmd, "DEL") == 0) {
        for (int arg_idx = 1; arg_idx < argc; arg_idx++)
            db_del(database, argv[arg_idx], (int)argv_lens[arg_idx], store);
    } else if (credish_strcasecmp(cmd, "EXPIRE") == 0) {
        ARGC_MIN(3);
        int64_t expire_sec = atoll(argv[2]);
        if (expire_sec <= 0) {
            db_del(database, argv[1], (int)argv_lens[1], store);
        } else if (db_lookup(database, argv[1], (int)argv_lens[1])) {
            int64_t deadline_ms = credish_now_ms() + expire_sec * 1000LL;
            db_set_expire(database, argv[1], (int)argv_lens[1], deadline_ms);
        }
    } else if (credish_strcasecmp(cmd, "PEXPIRE") == 0) {
        ARGC_MIN(3);
        int64_t expire_ms = atoll(argv[2]);
        if (expire_ms <= 0) {
            db_del(database, argv[1], (int)argv_lens[1], store);
        } else if (db_lookup(database, argv[1], (int)argv_lens[1])) {
            int64_t deadline_ms = credish_now_ms() + expire_ms;
            db_set_expire(database, argv[1], (int)argv_lens[1], deadline_ms);
        }
    } else if (credish_strcasecmp(cmd, "PEXPIREAT") == 0) {
        ARGC_MIN(3);
        int64_t deadline_ms = atoll(argv[2]);
        if (credish_now_ms() >= deadline_ms) {
            db_del(database, argv[1], (int)argv_lens[1], store);
        } else if (db_lookup(database, argv[1], (int)argv_lens[1])) {
            db_set_expire(database, argv[1], (int)argv_lens[1], deadline_ms);
        }
    } else if (credish_strcasecmp(cmd, "PERSIST") == 0) {
        ARGC_MIN(2);
        db_remove_expire(database, argv[1], (int)argv_lens[1]);
    } else if (credish_strcasecmp(cmd, "SELECT") == 0) {
        /* no-op during replay: db index tracked in aof_load */
    } else if (credish_strcasecmp(cmd, "FLUSHDB") == 0) {
        db_flush(database);
    } else if (credish_strcasecmp(cmd, "INCRBY") == 0) {
        ARGC_MIN(3);
        long long int_val = 0;
        int out_encoding = OBJ_ENCODING_RAW;
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (obj && obj->type == OBJ_STRING) {
            if (obj->encoding == OBJ_ENCODING_INT)
                out_encoding = OBJ_ENCODING_INT;
            int value_len;
            char *value_ptr = obj_string_ptr(obj, &value_len);
            char num_buf[64];
            int copy_len = value_len < 63 ? value_len : 63;
            memcpy(num_buf, value_ptr, (size_t)copy_len);
            num_buf[copy_len] = '\0';
            int_val = strtoll(num_buf, NULL, 10);
        }
        int_val += strtoll(argv[2], NULL, 10);
        char result_buf[24];
        int result_len = snprintf(result_buf, sizeof(result_buf), "%lld", int_val);
        credishObject *new_obj = obj_create_string_encoded(result_buf, result_len, out_encoding);
        if (new_obj) db_set(database, argv[1], (int)argv_lens[1], new_obj, store);
    } else if (credish_strcasecmp(cmd, "RPUSH") == 0) {
        ARGC_MIN(3);
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (!obj) {
            obj = obj_create_list();
            if (obj) db_set(database, argv[1], (int)argv_lens[1], obj, store);
        }
        if (obj && obj->type == OBJ_LIST) {
            adlist *list_ptr = (adlist *)obj->ptr;
            for (int arg_idx = 2; arg_idx < argc; arg_idx++) {
                sds elem_sds = sds_newlen(argv[arg_idx], argv_lens[arg_idx]);
                if (elem_sds) adlist_push_tail(list_ptr, elem_sds);
            }
        }
    } else if (credish_strcasecmp(cmd, "LPUSH") == 0) {
        ARGC_MIN(3);
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (!obj) {
            obj = obj_create_list();
            if (obj) db_set(database, argv[1], (int)argv_lens[1], obj, store);
        }
        if (obj && obj->type == OBJ_LIST) {
            adlist *list_ptr = (adlist *)obj->ptr;
            for (int arg_idx = 2; arg_idx < argc; arg_idx++) {
                sds elem_sds = sds_newlen(argv[arg_idx], argv_lens[arg_idx]);
                if (elem_sds) adlist_push_head(list_ptr, elem_sds);
            }
        }
    } else if (credish_strcasecmp(cmd, "ZADD") == 0) {
        ARGC_MIN(4);
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (!obj) {
            obj = obj_create_zset();
            if (obj) db_set(database, argv[1], (int)argv_lens[1], obj, store);
        }
        if (obj && obj->type == OBJ_ZSET) {
            zset *zset_ptr = (zset *)obj->ptr;
            for (int arg_idx = 2; arg_idx + 1 < argc; arg_idx += 2) {
                double score = strtod(argv[arg_idx], NULL);
                sds member_sds = sds_newlen(argv[arg_idx + 1], argv_lens[arg_idx + 1]);
                if (!member_sds) continue;
                double *old_score_ptr = dict_fetch_value(zset_ptr->dict, member_sds);
                if (old_score_ptr) zsl_delete(zset_ptr->zsl, *old_score_ptr, member_sds);
                dict_replace(zset_ptr->dict, member_sds, &score);
                zsl_insert(zset_ptr->zsl, score, sds_dup(member_sds));
                sds_free(member_sds);
            }
        }
    } else if (credish_strcasecmp(cmd, "ZREM") == 0) {
        ARGC_MIN(3);
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (obj && obj->type == OBJ_ZSET) {
            zset *zset_ptr = (zset *)obj->ptr;
            for (int arg_idx = 2; arg_idx < argc; arg_idx++) {
                sds member_sds = sds_newlen(argv[arg_idx], argv_lens[arg_idx]);
                if (!member_sds) continue;
                double *score_ptr = dict_fetch_value(zset_ptr->dict, member_sds);
                if (score_ptr) {
                    double old_score = *score_ptr;
                    zsl_delete(zset_ptr->zsl, old_score, member_sds);
                    dict_delete(zset_ptr->dict, member_sds);
                }
                sds_free(member_sds);
            }
            if (zset_ptr->zsl->length == 0)
                db_del(database, argv[1], (int)argv_lens[1], store);
        }
    } else if (credish_strcasecmp(cmd, "HSET") == 0) {
        ARGC_MIN(4);
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (!obj) {
            obj = obj_create_hash();
            if (obj) db_set(database, argv[1], (int)argv_lens[1], obj, store);
        }
        if (obj && obj->type == OBJ_HASH) {
            dict *hash_dict = (dict *)obj->ptr;
            for (int arg_idx = 2; arg_idx + 1 < argc; arg_idx += 2) {
                sds field_sds = sds_newlen(argv[arg_idx], argv_lens[arg_idx]);
                sds val_sds = sds_newlen(argv[arg_idx + 1], argv_lens[arg_idx + 1]);
                if (field_sds && val_sds) dict_replace(hash_dict, field_sds, val_sds);
                sds_free(field_sds);
                sds_free(val_sds);
            }
        }
    } else if (credish_strcasecmp(cmd, "HDEL") == 0) {
        ARGC_MIN(3);
        credishObject *obj = db_lookup(database, argv[1], (int)argv_lens[1]);
        if (obj && obj->type == OBJ_HASH) {
            dict *hash_dict = (dict *)obj->ptr;
            for (int arg_idx = 2; arg_idx < argc; arg_idx++) {
                sds field_sds = sds_newlen(argv[arg_idx], argv_lens[arg_idx]);
                if (field_sds) dict_delete(hash_dict, field_sds);
                sds_free(field_sds);
            }
            if (dict_size(hash_dict) == 0)
                db_del(database, argv[1], (int)argv_lens[1], store);
        }
    }
#undef ARGC_MIN
}

/* ------------------------------------------------------------------ */
/* Load                                                                 */
/* ------------------------------------------------------------------ */

int aof_load(credish_store *store) {
    char aof_file_path[600];
    aof_path(aof_file_path, sizeof(aof_file_path), store->config.data_dir);
    FILE *file = fopen(aof_file_path, "rb");
    if (!file) return -1;
    char *replay_buf = malloc(AOF_REPLAY_BUFFER_SIZE);
    if (replay_buf)
        setvbuf(file, replay_buf, _IOFBF, AOF_REPLAY_BUFFER_SIZE);

    int db_id = 0;
    long last_good_offset = 0;
    int saw_corrupt_tail = 0;
    char line[1024];
    while (fgets(line, sizeof(line), file)) {
        if (line[0] != '*') {
            saw_corrupt_tail = 1;
            break;
        }
        int argc_parsed = atoi(line + 1);
        if (argc_parsed <= 0) {
            saw_corrupt_tail = 1;
            break;
        }

        char **argv = calloc((size_t)argc_parsed, sizeof(char *));
        size_t *argv_lens = calloc((size_t)argc_parsed, sizeof(size_t));
        if (!argv || !argv_lens) {
            free(argv);
            free(argv_lens);
            break;
        }

        int record_ok = 1;
        for (int arg_idx = 0; arg_idx < argc_parsed; arg_idx++) {
            argv[arg_idx] = read_bulk(file, &argv_lens[arg_idx]);
            if (!argv[arg_idx]) { record_ok = 0; break; }
        }
        if (record_ok) {
            /* The first "argv[0]" is the command; track SELECT for db_id */
            if (argc_parsed >= 2 && credish_strcasecmp(argv[0], "SELECT") == 0)
                db_id = atoi(argv[1]);
            replay_cmd(store, db_id, argc_parsed, argv, argv_lens);
            long pos = ftell(file);
            if (pos >= 0)
                last_good_offset = pos;
        } else {
            saw_corrupt_tail = 1;
        }
        for (int arg_idx = 0; arg_idx < argc_parsed; arg_idx++) free(argv[arg_idx]);
        free(argv_lens);
        free(argv);
        if (!record_ok) break;
    }
    fclose(file);
    free(replay_buf);
    if (saw_corrupt_tail && last_good_offset >= 0)
        credish_truncate_file(aof_file_path, last_good_offset);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Background fsync (everysec policy)                                  */
/* ------------------------------------------------------------------ */

void aof_fsync_bg(credish_store *store) {
    credish_mutex_lock(&store->aof_lock);
    if (store->aof_file && store->config.aof_fsync == AOF_FSYNC_EVERYSEC)
        credish_fsync_file(store->aof_file);
    credish_mutex_unlock(&store->aof_lock);
}

void aof_reset(credish_store *store) {
    char aof_file_path[600];
    aof_path(aof_file_path, sizeof(aof_file_path), store->config.data_dir);

    credish_mutex_lock(&store->aof_lock);
    int was_open = (store->aof_file != NULL);
    if (store->aof_file) {
        fflush(store->aof_file);
        fclose(store->aof_file);
        store->aof_file = NULL;
    }
    FILE *trunc_file = fopen(aof_file_path, "wb");
    if (trunc_file) {
        credish_fsync_file(trunc_file);
        fclose(trunc_file);
    }
    store->aof_last_db = -1;
    if (was_open) {
        store->aof_file = fopen(aof_file_path, "ab");
        if (store->aof_file && store->aof_write_buf)
            setvbuf(store->aof_file, store->aof_write_buf, _IOFBF, AOF_WRITE_BUFFER_SIZE);
    }
    credish_mutex_unlock(&store->aof_lock);
}
