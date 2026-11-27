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

    if (!PyList_Check(vals_list)) {
        credish_release_store(store);
        PyErr_SetString(PyExc_TypeError, "expected list");
        return NULL;
    }

    Py_ssize_t item_count = PyList_GET_SIZE(vals_list);
    sds *items = item_count > 0 ? calloc((size_t)item_count, sizeof(sds)) : NULL;
    if (item_count > 0 && !items) {
        credish_release_store(store);
        return PyErr_NoMemory();
    }

    for (Py_ssize_t idx = 0; idx < item_count; idx++) {
        items[idx] = pyobj_to_sds(PyList_GET_ITEM(vals_list, idx));
        if (!items[idx]) {
            for (Py_ssize_t prev_idx = 0; prev_idx < idx; prev_idx++)
                sds_free(items[prev_idx]);
            free(items);
            credish_release_store(store);
            return NULL;
        }
    }

    int aof_enabled = (store->config.persist_mode == PERSIST_AOF || store->config.persist_mode == PERSIST_HYBRID);
    const char **aof_argv = (item_count > 0 && aof_enabled) ? malloc((size_t)(1 + item_count) * sizeof(char *)) : NULL;
    size_t *aof_lens = (item_count > 0 && aof_enabled) ? malloc((size_t)(1 + item_count) * sizeof(size_t)) : NULL;
    if (aof_argv && aof_lens) {
        aof_argv[0] = key;
        aof_lens[0] = (size_t)key_len;
        for (Py_ssize_t idx = 0; idx < item_count; idx++) {
            aof_argv[1 + idx] = items[idx];
            aof_lens[1 + idx] = SDS_LEN(items[idx]);
        }
    }

    int is_wrong_type = 0;
    int is_oom = 0;
    size_t list_len = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *list_obj = db_lookup_write(database, key, key_len);
    if (!list_obj) {
        list_obj = obj_create_list();
        if (list_obj)
            db_set(database, key, key_len, list_obj, store);
        else
            is_oom = 1;
    } else if (list_obj->type != OBJ_LIST) {
        is_wrong_type = 1;
    }

    if (!is_wrong_type && !is_oom) {
        adlist *list_ptr = (adlist *)list_obj->ptr;
        for (Py_ssize_t idx = 0; idx < item_count; idx++) {
            if (push_head)
                adlist_push_head(list_ptr, items[idx]);
            else
                adlist_push_tail(list_ptr, items[idx]);
        }
        list_len = list_ptr->len;
        if (item_count > 0 && aof_argv && aof_lens)
            aof_log(store, database->id, push_head ? "LPUSH" : "RPUSH", (int)(1 + item_count), aof_argv, aof_lens);
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    free(aof_argv);
    free(aof_lens);

    if (is_wrong_type || is_oom) {
        for (Py_ssize_t idx = 0; idx < item_count; idx++)
            sds_free(items[idx]);
        free(items);
        if (is_wrong_type) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    free(items);
    return PyLong_FromSsize_t((Py_ssize_t)list_len);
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
    int start_idx;
    int stop_idx;

    if (!PyArg_ParseTuple(args, "OOii", &handle, &key_obj, &start_idx, &stop_idx)) return NULL;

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

    int is_wrong_type = 0;
    int is_oom = 0;
    sds *elems = NULL;
    Py_ssize_t elem_count = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *list_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        list_obj = db_lookup(database, key, key_len);
    }
    if (list_obj) {
        if (list_obj->type != OBJ_LIST) {
            is_wrong_type = 1;
        } else {
            adlist *list_ptr = (adlist *)list_obj->ptr;
            long total_len = (long)list_ptr->len;

            if (start_idx < 0) start_idx = (int)(total_len + start_idx);
            if (stop_idx  < 0) stop_idx  = (int)(total_len + stop_idx);
            if (start_idx < 0) start_idx = 0;
            if (stop_idx >= total_len) stop_idx = (int)total_len - 1;
            if (start_idx <= stop_idx && total_len > 0) {
                Py_ssize_t slice_cap = (Py_ssize_t)(stop_idx - start_idx + 1);
                elems = malloc((size_t)slice_cap * sizeof(sds));
                if (!elems) {
                    is_oom = 1;
                } else {
                    adlist_node *node = adlist_index(list_ptr, start_idx);
                    for (int idx = start_idx; node && idx <= stop_idx; idx++, node = node->next) {
                        sds elem_dup = sds_dup((sds)node->value);
                        if (!elem_dup) { is_oom = 1; break; }
                        elems[elem_count++] = elem_dup;
                    }
                }
            }
        }
    }

    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);

    if (is_wrong_type || is_oom) {
        for (Py_ssize_t idx = 0; idx < elem_count; idx++) sds_free(elems[idx]);
        free(elems);
        if (is_wrong_type) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    PyObject *result_list = PyList_New(elem_count);
    if (!result_list) {
        for (Py_ssize_t idx = 0; idx < elem_count; idx++) sds_free(elems[idx]);
        free(elems);
        return NULL;
    }
    for (Py_ssize_t idx = 0; idx < elem_count; idx++) {
        PyObject *elem_bytes = PyBytes_FromStringAndSize(elems[idx], (Py_ssize_t)SDS_LEN(elems[idx]));
        sds_free(elems[idx]);
        if (!elem_bytes) {
            for (Py_ssize_t rem_idx = idx + 1; rem_idx < elem_count; rem_idx++) sds_free(elems[rem_idx]);
            free(elems);
            Py_DECREF(result_list);
            return NULL;
        }
        PyList_SET_ITEM(result_list, idx, elem_bytes);
    }
    free(elems);
    return result_list;
}

PyObject *py_llen(PyObject *self, PyObject *args) {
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

    size_t list_len = 0;
    int is_wrong_type = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *list_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        list_obj = db_lookup(database, key, key_len);
    }
    if (list_obj) {
        if (list_obj->type != OBJ_LIST)
            is_wrong_type = 1;
        else
            list_len = ((adlist *)list_obj->ptr)->len;
    }

    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);

    if (is_wrong_type) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromSsize_t((Py_ssize_t)list_len);
}

