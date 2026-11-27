#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "py_string.h"
#include "py_helpers.h"
#include "db.h"
#include "object.h"
#include "sds.h"
#include "platform.h"
#include "persistence/aof.h"
#include <limits.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

PyObject *py_get(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "with_encoding", NULL};
    PyObject *handle;
    PyObject *key_obj;
    int with_encoding = 0;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|p", kwlist,
                                     &handle, &key_obj, &with_encoding))
        return NULL;
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;

    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        credish_release_store(store);
        return NULL;
    }

    sds value_copy = NULL;
    int is_wrong_type = 0;
    int encoding = OBJ_ENCODING_RAW;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int is_wrlock = 0;
    int is_expired = 0;
    credishObject *stored_obj = db_lookup_ro(database, key, key_len, &is_expired);
    if (is_expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        is_wrlock = 1;
        stored_obj = db_lookup(database, key, key_len);
    }

    if (stored_obj)
    {
        if (stored_obj->type != OBJ_STRING)
        {
            is_wrong_type = 1;
        }
        else
        {
            int value_len;
            char *value_ptr = obj_string_ptr(stored_obj, &value_len);
            encoding = stored_obj->encoding;
            value_copy = sds_newlen(value_ptr, (size_t)value_len);
            if (!value_copy)
                is_oom = 1;
        }
    }

    if (is_wrlock)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE: not a string");
        return NULL;
    }
    if (is_oom)
        return PyErr_NoMemory();
    if (!value_copy)
        Py_RETURN_NONE;

    PyObject *bytes_obj = PyBytes_FromStringAndSize(value_copy, (Py_ssize_t)SDS_LEN(value_copy));
    sds_free(value_copy);
    if (!bytes_obj)
        return NULL;
    if (!with_encoding)
        return bytes_obj;

    PyObject *encoding_obj = PyLong_FromLong(encoding);
    if (!encoding_obj)
    {
        Py_DECREF(bytes_obj);
        return NULL;
    }
    PyObject *result_tuple = PyTuple_Pack(2, bytes_obj, encoding_obj);
    Py_DECREF(bytes_obj);
    Py_DECREF(encoding_obj);
    return result_tuple;
}

PyObject *py_get_encoding(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle;
    PyObject *key_obj;

    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj))
        return NULL;
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;

    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        credish_release_store(store);
        return NULL;
    }

    int key_found = 0;
    int is_wrong_type = 0;
    int encoding = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int is_wrlock = 0;
    int is_expired = 0;
    credishObject *stored_obj = db_lookup_ro(database, key, key_len, &is_expired);
    if (is_expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        is_wrlock = 1;
        stored_obj = db_lookup(database, key, key_len);
    }

    if (stored_obj)
    {
        if (stored_obj->type != OBJ_STRING)
            is_wrong_type = 1;
        else
        {
            key_found = 1;
            encoding = stored_obj->encoding;
        }
    }

    if (is_wrlock)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE: not a string");
        return NULL;
    }
    if (!key_found)
        Py_RETURN_NONE;
    return PyLong_FromLong(encoding);
}

PyObject *py_set(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "value", "ex", "px", "nx", "xx", "value_encoding", NULL};
    PyObject *handle;
    PyObject *key_obj;
    PyObject *value_pyobj;
    char *key;
    int key_len;
    int did_set = 0;
    int value_encoding = OBJ_ENCODING_RAW;
    int expire_seconds = -1, expire_ms = -1, only_if_absent = 0, only_if_exists = 0;
    char encoding_buf[12];
    char pxat_buf[32];

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOO|iibbi", kwlist,
                                     &handle, &key_obj, &value_pyobj,
                                     &expire_seconds, &expire_ms, &only_if_absent, &only_if_exists, &value_encoding))
        return NULL;

    if (expire_seconds != -1 && expire_ms != -1)
    {
        PyErr_SetString(PyExc_ValueError, "ex and px are mutually exclusive");
        return NULL;
    }
    if (expire_seconds == 0 || expire_seconds < -1 || expire_ms == 0 || expire_ms < -1)
    {
        PyErr_SetString(PyExc_ValueError, "invalid expire time");
        return NULL;
    }

    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;

    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        credish_release_store(store);
        return NULL;
    }

    sds value_sds = pyobj_to_sds(value_pyobj);
    if (!value_sds)
    {
        credish_release_store(store);
        return NULL;
    }

    credishObject *value_obj = obj_steal_string_encoded(value_sds, value_encoding);
    if (!value_obj)
    {
        sds_free(value_sds);
        credish_release_store(store);
        return PyErr_NoMemory();
    }

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    if (!(only_if_absent && db_lookup(database, key, key_len)) &&
        !(only_if_exists && !db_lookup(database, key, key_len)))
    {
        int has_expire = 0;
        int64_t deadline_ms = -1;
        db_set(database, key, key_len, value_obj, store);
        if (expire_seconds > 0)
        {
            deadline_ms = now_ms_mod() + (int64_t)expire_seconds * 1000LL;
            db_set_expire(database, key, key_len, deadline_ms);
            has_expire = 1;
        }
        else if (expire_ms > 0)
        {
            deadline_ms = now_ms_mod() + (int64_t)expire_ms;
            db_set_expire(database, key, key_len, deadline_ms);
            has_expire = 1;
        }
        else
        {
            db_remove_expire(database, key, key_len);
        }

        int encoding_len = snprintf(encoding_buf, sizeof(encoding_buf), "%d", value_encoding);
        if (has_expire)
        {
            int pxat_len = snprintf(pxat_buf, sizeof(pxat_buf), "%lld", (long long)deadline_ms);
            const char *aof_argv[] = {key, (char *)value_obj->ptr, "FMT", encoding_buf, "PXAT", pxat_buf};
            size_t aof_lens[] = {(size_t)key_len, (size_t)SDS_LEN((sds)value_obj->ptr), 3, (size_t)encoding_len, 4, (size_t)pxat_len};
            aof_log(store, database->id, "SET", 6, aof_argv, aof_lens);
        }
        else
        {
            const char *aof_argv[] = {key, (char *)value_obj->ptr, "FMT", encoding_buf};
            size_t aof_lens[] = {(size_t)key_len, (size_t)SDS_LEN((sds)value_obj->ptr), 3, (size_t)encoding_len};
            aof_log(store, database->id, "SET", 4, aof_argv, aof_lens);
        }
        did_set = 1;
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);

    if (!did_set)
    {
        obj_free(value_obj);
        Py_RETURN_NONE;
    }

    Py_RETURN_TRUE;
}

PyObject *py_incrby(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle;
    PyObject *key_obj;
    long long amount;

    if (!PyArg_ParseTuple(args, "OOL", &handle, &key_obj, &amount))
        return NULL;

    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;

    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        credish_release_store(store);
        return NULL;
    }

    long long result_val = 0;
    int is_wrong_type = 0;
    int is_bad_int = 0;
    int is_overflow = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *existing_obj = db_lookup(database, key, key_len);
    int out_encoding = OBJ_ENCODING_RAW;
    if (existing_obj)
    {
        if (existing_obj->type != OBJ_STRING)
        {
            is_wrong_type = 1;
        }
        else
        {
            if (existing_obj->encoding == OBJ_ENCODING_INT)
                out_encoding = OBJ_ENCODING_INT;
            int value_str_len;
            char *value_str = obj_string_ptr(existing_obj, &value_str_len);
            int parse_rc = parse_strict_llong(value_str, (size_t)value_str_len, &result_val);
            if (parse_rc == 0)
                is_bad_int = 1;
            else if (parse_rc < 0)
                is_overflow = 1;
        }
    }

    if (!is_wrong_type && !is_bad_int && !is_overflow)
    {
        if ((amount > 0 && result_val > LLONG_MAX - amount) ||
            (amount < 0 && result_val < LLONG_MIN - amount))
        {
            is_overflow = 1;
        }
        else
        {
            result_val += amount;

            char result_str_buf[24];
            int result_str_len = snprintf(result_str_buf, sizeof(result_str_buf), "%lld", result_val);

            credishObject *new_obj = obj_create_string_encoded(result_str_buf, result_str_len, out_encoding);
            if (!new_obj)
            {
                is_oom = 1;
            }
            else
            {
                db_set(database, key, key_len, new_obj, store);
                char amount_buf[24];
                int amount_len = snprintf(amount_buf, sizeof(amount_buf), "%lld", amount);
                const char *incrby_argv[] = {key, amount_buf};
                size_t incrby_lens[] = {(size_t)key_len, (size_t)amount_len};
                aof_log(store, database->id, "INCRBY", 2, incrby_argv, incrby_lens);
            }
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (is_bad_int)
    {
        PyErr_SetString(PyExc_ValueError, "not an integer");
        return NULL;
    }
    if (is_overflow)
    {
        PyErr_SetString(PyExc_OverflowError, "increment or decrement would overflow");
        return NULL;
    }
    if (is_oom)
        return PyErr_NoMemory();

    return PyLong_FromLongLong(result_val);
}
