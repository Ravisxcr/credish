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
                           size_t **lens_out, Py_ssize_t *n_out) {
    Py_ssize_t n = PyList_GET_SIZE(keys_list);
    *n_out = n;
    if (n == 0) {
        *keys_out = NULL;
        *lens_out = NULL;
        return 1;
    }
    const char **keys = malloc((size_t)n * sizeof(char *));
    size_t *lens = malloc((size_t)n * sizeof(size_t));
    if (!keys || !lens) {
        free(keys);
        free(lens);
        PyErr_NoMemory();
        return 0;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        char *k;
        int klen;
        if (!decode_key(PyList_GET_ITEM(keys_list, i), &k, &klen)) {
            free(keys);
            free(lens);
            return 0;
        }
        keys[i] = k;
        lens[i] = (size_t)klen;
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

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    if (!PyList_Check(keys_list)) {
        PyErr_SetString(PyExc_TypeError,"expected list");
        return NULL;
    }

    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    const char **keys = NULL;
    size_t *lens = NULL;
    Py_ssize_t n = 0;
    if (!decode_key_list(keys_list, &keys, &lens, &n)) return NULL;

    const char **del_argv = (n > 0 && store->aof_file) ? malloc((size_t)n * sizeof(char *)) : NULL;
    size_t *del_lens = (n > 0 && store->aof_file) ? malloc((size_t)n * sizeof(size_t)) : NULL;
    int deleted = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    for (Py_ssize_t i = 0; i < n; i++) {
        if (db_del(db, keys[i], (int)lens[i], store)) {
            if (del_argv && del_lens) {
                del_argv[deleted] = keys[i];
                del_lens[deleted] = lens[i];
            }
            deleted++;
        }
    }
    if (deleted > 0 && del_argv && del_lens)
        aof_log(store, db->id, "DEL", deleted, del_argv, del_lens);

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    free(del_argv);
    free(del_lens);
    free(keys);
    free(lens);
    return PyLong_FromLong(deleted);
}

PyObject *py_exists(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *keys_list;

    if (!PyArg_ParseTuple(args, "OO", &handle, &keys_list)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    if (!PyList_Check(keys_list)) {
        PyErr_SetString(PyExc_TypeError,"expected list");
        return NULL;
    }

    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    const char **keys = NULL;
    size_t *lens = NULL;
    Py_ssize_t n = 0;
    if (!decode_key_list(keys_list, &keys, &lens, &n)) return NULL;

    int count = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    for (Py_ssize_t i = 0; i < n; i++) {
        if (db_lookup(db, keys[i], (int)lens[i])) count++;
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    free(keys);
    free(lens);
    return PyLong_FromLong(count);
}

PyObject *py_expire(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj; 
    int seconds;

    if (!PyArg_ParseTuple(args, "OOi", &handle, &key_obj, &seconds)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key; 
    int keylen;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    int found = 0;
    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    found = db_lookup(db, key, keylen) != NULL;
    if (found) {
        if (seconds <= 0) {
            db_del(db, key, keylen, store);
            const char *argv[] = {key};
            size_t lens[] = {(size_t)keylen};
            aof_log(store, db->id, "DEL", 1, argv, lens);
        } else {
            int64_t dl = now_ms_mod() + (int64_t)seconds * 1000LL;
            db_set_expire(db, key, keylen, dl);
            char dlbuf[32];
            int dllen = snprintf(dlbuf, sizeof(dlbuf), "%lld", (long long)dl);
            const char *argv[] = {key, dlbuf};
            size_t lens[] = {(size_t)keylen, (size_t)dllen};
            aof_log(store, db->id, "PEXPIREAT", 2, argv, lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    return found ? Py_True : Py_False;
}

PyObject *py_pexpire(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;
    long long ms;

    if (!PyArg_ParseTuple(args, "OOL", &handle, &key_obj, &ms)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key; 
    int keylen;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    int found = 0;
    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    found = db_lookup(db, key, keylen) != NULL;
    if (found) {
        if (ms <= 0) {
            db_del(db, key, keylen, store);
            const char *argv[] = {key};
            size_t lens[] = {(size_t)keylen};
            aof_log(store, db->id, "DEL", 1, argv, lens);
        } else {
            int64_t dl = now_ms_mod() + (int64_t)ms;
            db_set_expire(db, key, keylen, dl);
            char dlbuf[32];
            int dllen = snprintf(dlbuf, sizeof(dlbuf), "%lld", (long long)dl);
            const char *argv[] = {key, dlbuf};
            size_t lens[] = {(size_t)keylen, (size_t)dllen};
            aof_log(store, db->id, "PEXPIREAT", 2, argv, lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    return found ? Py_True : Py_False;
}

PyObject *py_persist(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key;
    int keylen;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    int64_t dl = -1;
    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    if (db_lookup(db, key, keylen) != NULL) {
        dl = db_get_expire(db, key, keylen);
        if (dl >= 0) {
            db_remove_expire(db, key, keylen);
            const char *argv[] = {key};
            size_t lens[] = {(size_t)keylen};
            aof_log(store, db->id, "PERSIST", 1, argv, lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    return dl >= 0 ? Py_True : Py_False;
}

PyObject *py_ttl(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key;
    int keylen;
    int64_t result = -2;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *o = db_lookup(db, key, keylen);
    if (!o) {
        result = -2; 
    } else {
        int64_t dl = db_get_expire(db, key, keylen);
        if (dl < 0) {
            result = -1;
        } else {
            int64_t rem = dl - now_ms_mod();
            if (rem <= 0) {
                db_del(db, key, keylen, store);
                result = -2;
            } else {
                result = rem / 1000LL;
            }
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    return PyLong_FromLongLong((long long)result);
}

PyObject *py_pttl(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key;
    int keylen;
    int64_t result = -2;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *o = db_lookup(db, key, keylen);
    if (!o) { 
        result = -2; 
    } else {
        int64_t dl = db_get_expire(db, key, keylen);
        if (dl < 0) {
            result = -1;
        } else {
            int64_t rem = dl - now_ms_mod();
            if (rem <= 0) {
                db_del(db, key, keylen, store);
                result = -2;
            } else {
                result = rem;
            }
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    return PyLong_FromLongLong((long long)result);
}

PyObject *py_type(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key;
    int keylen;
    const char *tname = "none";

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        switch (o->type) {
        case OBJ_STRING: tname = "string"; break;
        case OBJ_LIST:   tname = "list";   break;
        case OBJ_HASH:   tname = "hash";   break;
        case OBJ_SET:    tname = "set";    break;
        case OBJ_ZSET:   tname = "zset";   break;
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    return PyUnicode_FromString(tname);
}

