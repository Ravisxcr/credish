#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "py_key.h"
#include "py_helpers.h"
#include "db.h"
#include "object.h"
#include "platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int decode_key_list(PyObject *keys_list, const char ***keys_out,
                           size_t **lens_out, Py_ssize_t *count_out) {
    Py_ssize_t key_count = PyList_GET_SIZE(keys_list);
    *count_out = key_count;
    if (key_count == 0) {
        *keys_out = NULL;
        *lens_out = NULL;
        return 1;
    }
    const char **keys = malloc((size_t)key_count * sizeof(char *));
    size_t *lens = malloc((size_t)key_count * sizeof(size_t));
    if (!keys || !lens) {
        free(keys);
        free(lens);
        PyErr_NoMemory();
        return 0;
    }
    for (Py_ssize_t idx = 0; idx < key_count; idx++) {
        char *key_ptr;
        int key_len;
        if (!decode_key(PyList_GET_ITEM(keys_list, idx), &key_ptr, &key_len)) {
            free(keys);
            free(lens);
            return 0;
        }
        keys[idx] = key_ptr;
        lens[idx] = (size_t)key_len;
    }
    *keys_out = keys;
    *lens_out = lens;
    return 1;
}

PyObject *py_delete(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *keys_list;

    if (!PyArg_ParseTuple(args, "OO", &handle, &keys_list)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    if (!PyList_Check(keys_list)) {
        credish_release_store(store);
        PyErr_SetString(PyExc_TypeError,"expected list");
        return NULL;
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    const char **keys = NULL;
    size_t *lens = NULL;
    Py_ssize_t key_count = 0;
    if (!decode_key_list(keys_list, &keys, &lens, &key_count)) {
        credish_release_store(store);
        return NULL;
    }

    int aof_enabled = (store->config.persist_mode == PERSIST_AOF || store->config.persist_mode == PERSIST_HYBRID);
    const char **deleted_argv = (key_count > 0 && aof_enabled) ? malloc((size_t)key_count * sizeof(char *)) : NULL;
    size_t *deleted_lens = (key_count > 0 && aof_enabled) ? malloc((size_t)key_count * sizeof(size_t)) : NULL;
    int deleted_count = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    for (Py_ssize_t idx = 0; idx < key_count; idx++) {
        if (db_del(database, keys[idx], (int)lens[idx], store)) {
            if (deleted_argv && deleted_lens) {
                deleted_argv[deleted_count] = keys[idx];
                deleted_lens[deleted_count] = lens[idx];
            }
            deleted_count++;
        }
    }
    if (deleted_count > 0 && deleted_argv && deleted_lens)
        aof_log(store, database->id, "DEL", deleted_count, deleted_argv, deleted_lens);

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    free(deleted_argv);
    free(deleted_lens);
    free(keys);
    free(lens);
    return PyLong_FromLong(deleted_count);
}

PyObject *py_exists(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *keys_list;

    if (!PyArg_ParseTuple(args, "OO", &handle, &keys_list)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    if (!PyList_Check(keys_list)) {
        credish_release_store(store);
        PyErr_SetString(PyExc_TypeError,"expected list");
        return NULL;
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    const char **keys = NULL;
    size_t *lens = NULL;
    Py_ssize_t key_count = 0;
    if (!decode_key_list(keys_list, &keys, &lens, &key_count)) {
        credish_release_store(store);
        return NULL;
    }

    int existing_count = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int is_wrlock = 0;

    for (Py_ssize_t idx = 0; idx < key_count; idx++) {
        int is_expired = 0;
        credishObject *obj = is_wrlock
            ? db_lookup(database, keys[idx], (int)lens[idx])
            : db_lookup_ro(database, keys[idx], (int)lens[idx], &is_expired);
        if (is_expired) {
            credish_rwlock_rdunlock(&store->lock);
            credish_rwlock_wrlock(&store->lock);
            is_wrlock = 1;
            obj = db_lookup(database, keys[idx], (int)lens[idx]);
        }
        if (obj) existing_count++;
    }

    if (is_wrlock)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    free(keys);
    free(lens);
    return PyLong_FromLong(existing_count);
}

PyObject *py_expire(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;
    int seconds;

    if (!PyArg_ParseTuple(args, "OOi", &handle, &key_obj, &seconds)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    char *key;
    int key_len;

    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    int key_found = 0;
    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    key_found = db_lookup(database, key, key_len) != NULL;
    if (key_found) {
        if (seconds <= 0) {
            db_del(database, key, key_len, store);
            const char *aof_argv[] = {key};
            size_t aof_lens[] = {(size_t)key_len};
            aof_log(store, database->id, "DEL", 1, aof_argv, aof_lens);
        } else {
            int64_t deadline_ms = now_ms_mod() + (int64_t)seconds * 1000LL;
            db_set_expire(database, key, key_len, deadline_ms);
            char deadline_buf[32];
            int deadline_len = snprintf(deadline_buf, sizeof(deadline_buf), "%lld", (long long)deadline_ms);
            const char *aof_argv[] = {key, deadline_buf};
            size_t aof_lens[] = {(size_t)key_len, (size_t)deadline_len};
            aof_log(store, database->id, "PEXPIREAT", 2, aof_argv, aof_lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    return key_found ? Py_True : Py_False;
}

PyObject *py_pexpire(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;
    long long milliseconds;

    if (!PyArg_ParseTuple(args, "OOL", &handle, &key_obj, &milliseconds)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    char *key;
    int key_len;

    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    int key_found = 0;
    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    key_found = db_lookup(database, key, key_len) != NULL;
    if (key_found) {
        if (milliseconds <= 0) {
            db_del(database, key, key_len, store);
            const char *aof_argv[] = {key};
            size_t aof_lens[] = {(size_t)key_len};
            aof_log(store, database->id, "DEL", 1, aof_argv, aof_lens);
        } else {
            int64_t deadline_ms = now_ms_mod() + (int64_t)milliseconds;
            db_set_expire(database, key, key_len, deadline_ms);
            char deadline_buf[32];
            int deadline_len = snprintf(deadline_buf, sizeof(deadline_buf), "%lld", (long long)deadline_ms);
            const char *aof_argv[] = {key, deadline_buf};
            size_t aof_lens[] = {(size_t)key_len, (size_t)deadline_len};
            aof_log(store, database->id, "PEXPIREAT", 2, aof_argv, aof_lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    return key_found ? Py_True : Py_False;
}

PyObject *py_persist(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    char *key;
    int key_len;

    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    int64_t deadline_ms = -1;
    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    if (db_lookup(database, key, key_len) != NULL) {
        deadline_ms = db_get_expire(database, key, key_len);
        if (deadline_ms >= 0) {
            db_remove_expire(database, key, key_len);
            const char *aof_argv[] = {key};
            size_t aof_lens[] = {(size_t)key_len};
            aof_log(store, database->id, "PERSIST", 1, aof_argv, aof_lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    return deadline_ms >= 0 ? Py_True : Py_False;
}

PyObject *py_ttl(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    char *key;
    int key_len;
    int64_t ttl_result = -2;

    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int is_wrlock = 0;
    int is_expired = 0;
    credishObject *entry_obj = db_lookup_ro(database, key, key_len, &is_expired);
    if (is_expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        is_wrlock = 1;
        entry_obj = db_lookup(database, key, key_len);
    }

    if (!entry_obj) {
        ttl_result = -2;
    } else {
        int64_t deadline_ms = db_get_expire(database, key, key_len);
        if (deadline_ms < 0) {
            ttl_result = -1;
        } else {
            int64_t remaining_ms = deadline_ms - now_ms_mod();
            if (remaining_ms <= 0) {
                if (!is_wrlock) {
                    credish_rwlock_rdunlock(&store->lock);
                    credish_rwlock_wrlock(&store->lock);
                    is_wrlock = 1;
                }
                db_del(database, key, key_len, store);
                ttl_result = -2;
            } else {
                ttl_result = remaining_ms / 1000LL;
            }
        }
    }

    if (is_wrlock)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    return PyLong_FromLongLong((long long)ttl_result);
}

PyObject *py_pttl(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    char *key;
    int key_len;
    int64_t pttl_result = -2;

    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int is_wrlock = 0;
    int is_expired = 0;
    credishObject *entry_obj = db_lookup_ro(database, key, key_len, &is_expired);
    if (is_expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        is_wrlock = 1;
        entry_obj = db_lookup(database, key, key_len);
    }

    if (!entry_obj) {
        pttl_result = -2;
    } else {
        int64_t deadline_ms = db_get_expire(database, key, key_len);
        if (deadline_ms < 0) {
            pttl_result = -1;
        } else {
            int64_t remaining_ms = deadline_ms - now_ms_mod();
            if (remaining_ms <= 0) {
                if (!is_wrlock) {
                    credish_rwlock_rdunlock(&store->lock);
                    credish_rwlock_wrlock(&store->lock);
                    is_wrlock = 1;
                }
                db_del(database, key, key_len, store);
                pttl_result = -2;
            } else {
                pttl_result = remaining_ms;
            }
        }
    }

    if (is_wrlock)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    return PyLong_FromLongLong((long long)pttl_result);
}

PyObject *py_type(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;

    char *key;
    int key_len;
    const char *type_name = "none";

    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int is_wrlock = 0;
    int is_expired = 0;
    credishObject *entry_obj = db_lookup_ro(database, key, key_len, &is_expired);
    if (is_expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        is_wrlock = 1;
        entry_obj = db_lookup(database, key, key_len);
    }

    if (entry_obj) {
        switch (entry_obj->type) {
        case OBJ_STRING: type_name = "string"; break;
        case OBJ_LIST:   type_name = "list";   break;
        case OBJ_HASH:   type_name = "hash";   break;
        case OBJ_SET:    type_name = "set";    break;
        case OBJ_ZSET:   type_name = "zset";   break;
        }
    }

    if (is_wrlock)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    return PyUnicode_FromString(type_name);
}

