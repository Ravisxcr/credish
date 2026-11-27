#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "py_string.h"
#include "py_helpers.h"
#include "db.h"
#include "object.h"
#include "sds.h"
#include "platform.h"
#include "persistence/aof.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

PyObject *py_get(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "with_encoding", NULL};
    PyObject *handle;
    PyObject *pyobj_key;
    int with_encoding = 0;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|p", kwlist,
                                     &handle, &pyobj_key, &with_encoding))
        return NULL;
    credish_store *store = credish_get_store(handle);
    if (!store)
        return NULL;

    char *key;
    int keylen;
    if (!decode_key(pyobj_key, &key, &keylen))
        return NULL;

    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return NULL;

    sds val_copy = NULL;
    int wrongtype = 0;
    int encoding = OBJ_ENCODING_RAW;
    int oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *candidate_obj = db_lookup(database, key, keylen);
    if (candidate_obj)
    {
        if (candidate_obj->type != OBJ_STRING)
        {
            wrongtype = 1;
        }
        else
        {
            int value_len;
            char *value_ptr = obj_string_ptr(candidate_obj, &value_len);
            encoding = candidate_obj->encoding;
            val_copy = sds_newlen(value_ptr, (size_t)value_len);
            if (!val_copy)
                oom = 1;
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE: not a string");
        return NULL;
    }
    if (oom)
        return PyErr_NoMemory();
    if (!val_copy)
        Py_RETURN_NONE;

    PyObject *bytes_obj = PyBytes_FromStringAndSize(val_copy, (Py_ssize_t)SDS_LEN(val_copy));
    sds_free(val_copy);
    if (!bytes_obj)
        return NULL;
    if (!with_encoding)
        return bytes_obj;

    PyObject *enc_obj = PyLong_FromLong(encoding);
    if (!enc_obj)
    {
        Py_DECREF(bytes_obj);
        return NULL;
    }
    PyObject *tuple = PyTuple_Pack(2, bytes_obj, enc_obj);
    Py_DECREF(bytes_obj);
    Py_DECREF(enc_obj);
    return tuple;
}

PyObject *py_get_encoding(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle;
    PyObject *pyobj_key;

    if (!PyArg_ParseTuple(args, "OO", &handle, &pyobj_key))
        return NULL;
    credish_store *store = credish_get_store(handle);
    if (!store)
        return NULL;

    char *key;
    int keylen;
    if (!decode_key(pyobj_key, &key, &keylen))
        return NULL;

    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return NULL;

    int found = 0;
    int wrongtype = 0;
    int encoding = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *candidate_obj = db_lookup(database, key, keylen);
    if (candidate_obj)
    {
        if (candidate_obj->type != OBJ_STRING)
            wrongtype = 1;
        else
        {
            found = 1;
            encoding = candidate_obj->encoding;
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE: not a string");
        return NULL;
    }
    if (!found)
        Py_RETURN_NONE;
    return PyLong_FromLong(encoding);
}

PyObject *py_set(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "value", "ex", "px", "nx", "xx", "value_encoding", NULL};
    PyObject *handle;
    PyObject *pyobj_key;
    PyObject *pyobj_value;
    char *key;
    int keylen;
    int did_set = 0;
    int value_encoding = OBJ_ENCODING_RAW;
    int ex = -1, px = -1, nx = 0, xx = 0;
    char encbuf[12];
    char pxatbuf[32];

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOO|iibbi", kwlist,
                                     &handle, &pyobj_key, &pyobj_value, &ex, &px, &nx, &xx, &value_encoding))
        return NULL;

    credish_store *store = credish_get_store(handle);
    if (!store)
        return NULL;

    if (!decode_key(pyobj_key, &key, &keylen))
        return NULL;
    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return NULL;

    sds value_sds = pyobj_to_sds(pyobj_value);
    if (!value_sds)
        return NULL;

    credishObject *value_obj = obj_steal_string_encoded(value_sds, value_encoding);
    if (!value_obj)
    {
        sds_free(value_sds);
        return PyErr_NoMemory();
    }

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    if (!(nx && db_lookup(database, key, keylen)) &&
        !(xx && !db_lookup(database, key, keylen)))
    {
        int has_expire = 0;
        int64_t deadline_ms = -1;
        db_set(database, key, keylen, value_obj, store);
        if (ex >= 0)
        {
            deadline_ms = now_ms_mod() + (int64_t)ex * 1000LL;
            db_set_expire(database, key, keylen, deadline_ms);
            has_expire = 1;
        }
        else if (px >= 0)
        {
            deadline_ms = now_ms_mod() + (int64_t)px;
            db_set_expire(database, key, keylen, deadline_ms);
            has_expire = 1;
        }
        else
        {
            db_remove_expire(database, key, keylen);
        }

        int enclen = snprintf(encbuf, sizeof(encbuf), "%d", value_encoding);
        if (has_expire)
        {
            int pxatlen = snprintf(pxatbuf, sizeof(pxatbuf), "%lld", (long long)deadline_ms);
            const char *argv_arr[] = {key, (char *)value_obj->ptr, "FMT", encbuf, "PXAT", pxatbuf};
            size_t argv_lens[] = {(size_t)keylen, (size_t)SDS_LEN((sds)value_obj->ptr), 3, (size_t)enclen, 4, (size_t)pxatlen};
            aof_log(store, database->id, "SET", 6, argv_arr, argv_lens);
        }
        else
        {
            const char *argv_arr[] = {key, (char *)value_obj->ptr, "FMT", encbuf};
            size_t argv_lens[] = {(size_t)keylen, (size_t)SDS_LEN((sds)value_obj->ptr), 3, (size_t)enclen};
            aof_log(store, database->id, "SET", 4, argv_arr, argv_lens);
        }
        did_set = 1;
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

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
    PyObject *pyobj_key;
    long long amount;

    if (!PyArg_ParseTuple(args, "OOL", &handle, &pyobj_key, &amount))
        return NULL;

    credish_store *store = credish_get_store(handle);
    if (!store)
        return NULL;

    char *key;
    int keylen;
    if (!decode_key(pyobj_key, &key, &keylen))
        return NULL;

    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return NULL;

    long long result_val = 0;
    int wrongtype = 0;
    int bad_int = 0;
    int oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);

    credishObject *existing_obj = db_lookup(database, key, keylen);
    if (existing_obj)
    {
        if (existing_obj->type != OBJ_STRING)
        {
            wrongtype = 1;
        }
        else
        {
            int val_str_len;
            char *val_str = obj_string_ptr(existing_obj, &val_str_len);
            char num_str_buf[64];
            char *end;

            memcpy(num_str_buf, val_str, val_str_len < 63 ? (size_t)val_str_len : 63);
            num_str_buf[val_str_len < 63 ? val_str_len : 63] = '\0';

            result_val = strtoll(num_str_buf, &end, 10);
            if (*end != '\0')
                bad_int = 1;
        }
    }

    if (!wrongtype && !bad_int)
    {
        result_val += amount;

        char result_str_buf[24];
        int result_str_len = snprintf(result_str_buf, sizeof(result_str_buf), "%lld", result_val);

        credishObject *new_obj = obj_create_string(result_str_buf, result_str_len);
        if (!new_obj)
        {
            oom = 1;
        }
        else
        {
            db_set(database, key, keylen, new_obj, store);
            char amount_buf[24];
            int amount_n = snprintf(amount_buf, sizeof(amount_buf), "%lld", amount);
            const char *incrby_argv[] = {key, amount_buf};
            size_t incrby_lens[] = {(size_t)keylen, (size_t)amount_n};
            aof_log(store, database->id, "INCRBY", 2, incrby_argv, incrby_lens);
        }
    }

    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (bad_int)
    {
        PyErr_SetString(PyExc_ValueError, "not an integer");
        return NULL;
    }
    if (oom)
        return PyErr_NoMemory();

    return PyLong_FromLongLong(result_val);
}
