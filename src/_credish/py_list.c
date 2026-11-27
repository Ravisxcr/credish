#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "py_list.h"
#include "py_helpers.h"
#include "db.h"
#include "object.h"
#include "sds.h"
#include "adlist.h"
#include "platform.h"
#include "persistence/aof.h"
#include <string.h>
#include <stdlib.h>

static PyObject *py_list_push(PyObject *args, int push_head) {
    PyObject *handle;
    PyObject *key_obj;
    PyObject *vals_list;

    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &vals_list)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key;
    int keylen;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;

    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    if (!PyList_Check(vals_list)) {
        PyErr_SetString(PyExc_TypeError, "expected list");
        return NULL;
    }

    Py_ssize_t n = PyList_GET_SIZE(vals_list);
    sds *items = n > 0 ? calloc((size_t)n, sizeof(sds)) : NULL;
    if (n > 0 && !items)
        return PyErr_NoMemory();

    for (Py_ssize_t i = 0; i < n; i++) {
        items[i] = pyobj_to_sds(PyList_GET_ITEM(vals_list, i));
        if (!items[i]) {
            for (Py_ssize_t j = 0; j < i; j++)
                sds_free(items[j]);
            free(items);
            return NULL;
        }
    }

    const char **aof_argv = (n > 0 && store->aof_file) ? malloc((size_t)(1 + n) * sizeof(char *)) : NULL;
    size_t *aof_lens = (n > 0 && store->aof_file) ? malloc((size_t)(1 + n) * sizeof(size_t)) : NULL;
    if (aof_argv && aof_lens) {
        aof_argv[0] = key;
        aof_lens[0] = (size_t)keylen;
        for (Py_ssize_t i = 0; i < n; i++) {
            aof_argv[1 + i] = items[i];
            aof_lens[1 + i] = SDS_LEN(items[i]);
        }
    }

    int wrongtype = 0;
    int oom = 0;
    size_t sz = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *o = db_lookup_write(db, key, keylen);
    if (!o) {
        o = obj_create_list();
        if (o)
            db_set(db, key, keylen, o, store);
        else
            oom = 1;
    } else if (o->type != OBJ_LIST) {
        wrongtype = 1;
    }

    if (!wrongtype && !oom) {
        adlist *l = (adlist *)o->ptr;
        for (Py_ssize_t i = 0; i < n; i++) {
            if (push_head)
                adlist_push_head(l, items[i]);
            else
                adlist_push_tail(l, items[i]);
        }
        sz = l->len;
        if (n > 0 && aof_argv && aof_lens)
            aof_log(store, db->id, push_head ? "LPUSH" : "RPUSH", (int)(1 + n), aof_argv, aof_lens);
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    free(aof_argv);
    free(aof_lens);

    if (wrongtype || oom) {
        for (Py_ssize_t i = 0; i < n; i++)
            sds_free(items[i]);
        free(items);
        if (wrongtype) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    free(items);
    return PyLong_FromSsize_t((Py_ssize_t)sz);
}

PyObject *py_lpush(PyObject *self, PyObject *args) {
    (void)self;
    return py_list_push(args, 1);
}

PyObject *py_rpush(PyObject *self, PyObject *args) {
    (void)self;
    return py_list_push(args, 0);
}

PyObject *py_lrange(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle;
    PyObject *key_obj; 
    int start;
    int stop;

    if (!PyArg_ParseTuple(args, "OOii", &handle, &key_obj, &start, &stop)) return NULL;

    credish_store *store = credish_get_store(handle); if (!store) return NULL;

    char *key; 
    int keylen;

    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store);
    if (!db) return NULL;

    int wrongtype = 0;
    int oom = 0;
    sds *elems = NULL;
    Py_ssize_t count = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_LIST) {
            wrongtype = 1;
        } else {
            adlist *l = (adlist *)o->ptr;
            long len = (long)l->len;

            if (start < 0) start = (int)(len + start);
            if (stop  < 0) stop  = (int)(len + stop);
            if (start < 0) start = 0;
            if (stop >= len) stop = (int)len - 1;
            if (start <= stop && len > 0) {
                Py_ssize_t cap = (Py_ssize_t)(stop - start + 1);
                elems = malloc((size_t)cap * sizeof(sds));
                if (!elems) {
                    oom = 1;
                } else {
                    adlist_node *n = adlist_index(l, start);
                    for (int i = start; n && i <= stop; i++, n = n->next) {
                        sds dup = sds_dup((sds)n->value);
                        if (!dup) { oom = 1; break; }
                        elems[count++] = dup;
                    }
                }
            }
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype || oom) {
        for (Py_ssize_t i = 0; i < count; i++) sds_free(elems[i]);
        free(elems);
        if (wrongtype) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    PyObject *result = PyList_New(count);
    if (!result) {
        for (Py_ssize_t i = 0; i < count; i++) sds_free(elems[i]);
        free(elems);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < count; i++) {
        PyObject *elem = PyBytes_FromStringAndSize(elems[i], (Py_ssize_t)SDS_LEN(elems[i]));
        sds_free(elems[i]);
        if (!elem) {
            for (Py_ssize_t j = i + 1; j < count; j++) sds_free(elems[j]);
            free(elems);
            Py_DECREF(result);
            return NULL;
        }
        PyList_SET_ITEM(result, i, elem);
    }
    free(elems);
    return result;
}

PyObject *py_llen(PyObject *self, PyObject *args) {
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

    size_t sz = 0;
    int wrongtype = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_LIST)
            wrongtype = 1;
        else
            sz = ((adlist *)o->ptr)->len;
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromSsize_t((Py_ssize_t)sz);
}

