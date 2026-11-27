#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "py_hash.h"
#include "py_helpers.h"
#include "object.h"
#include "sds.h"
#include "dict.h"
#include "platform.h"
#include "persistence/aof.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

/*
 * Hash *values* (never fields/keys) carry a 1-byte type tag ahead of their
 * payload — OBJ_ENCODING_{RAW,STR,INT,FLOAT} — so hget/hmget/hgetall/hvals
 * can hand back the original Python type via native=True. The tag rides
 * inside the opaque sds content, so it persists through RDB/AOF for free.
 */
static sds pyobj_to_tagged_sds(PyObject *py_obj)
{
    int encoding_tag;
    const char *payload;
    size_t payload_len;
    char num_buf[32];

    if (PyBytes_Check(py_obj))
    {
        encoding_tag = OBJ_ENCODING_RAW;
        payload = PyBytes_AS_STRING(py_obj);
        payload_len = (size_t)PyBytes_GET_SIZE(py_obj);
    }
    else if (PyUnicode_Check(py_obj))
    {
        Py_ssize_t utf8_len;
        const char *utf8_str = PyUnicode_AsUTF8AndSize(py_obj, &utf8_len);
        if (!utf8_str)
            return NULL;
        encoding_tag = OBJ_ENCODING_STR;
        payload = utf8_str;
        payload_len = (size_t)utf8_len;
    }
    else if (PyLong_Check(py_obj))
    {
        long long int_val = PyLong_AsLongLong(py_obj);
        payload_len = (size_t)snprintf(num_buf, sizeof(num_buf), "%lld", int_val);
        encoding_tag = OBJ_ENCODING_INT;
        payload = num_buf;
    }
    else if (PyFloat_Check(py_obj))
    {
        double float_val = PyFloat_AS_DOUBLE(py_obj);
        payload_len = (size_t)snprintf(num_buf, sizeof(num_buf), "%.17g", float_val);
        encoding_tag = OBJ_ENCODING_FLOAT;
        payload = num_buf;
    }
    else
    {
        PyErr_SetString(PyExc_TypeError, "value must be str, bytes, int, or float");
        return NULL;
    }

    sds tagged_out = sds_newlen(NULL, payload_len + 1);
    if (!tagged_out)
        return NULL;
    tagged_out[0] = (char)encoding_tag;
    if (payload_len)
        memcpy(tagged_out + 1, payload, payload_len);
    return tagged_out;
}

/* Strip the leading tag byte and return the raw payload as bytes. */
static PyObject *tagged_value_to_bytes(sds tagged_val)
{
    size_t total_len = SDS_LEN(tagged_val);
    size_t payload_len = total_len > 0 ? total_len - 1 : 0;
    return PyBytes_FromStringAndSize(tagged_val + 1, (Py_ssize_t)payload_len);
}

/* Strip the leading tag byte and decode according to it. Values written by
 * this module always carry a recognised tag; anything else falls back to
 * bytes, matching the top-level GET(native=True) RAW behaviour. */
static PyObject *tagged_value_to_native(sds tagged_val)
{
    size_t total_len = SDS_LEN(tagged_val);
    int encoding_tag = (unsigned char)tagged_val[0];
    const char *payload = tagged_val + 1;
    Py_ssize_t payload_len = (Py_ssize_t)(total_len > 0 ? total_len - 1 : 0);

    switch (encoding_tag)
    {
    case OBJ_ENCODING_STR:
        return PyUnicode_FromStringAndSize(payload, payload_len);
    case OBJ_ENCODING_INT:
        return PyLong_FromString(payload, NULL, 10);
    case OBJ_ENCODING_FLOAT:
        return PyFloat_FromDouble(strtod(payload, NULL));
    default:
        return PyBytes_FromStringAndSize(payload, payload_len);
    }
}

/* Field names are never tagged (they're identifiers, not typed data), so
 * native=True just means "decode as UTF-8 text like a normal dict key" —
 * falling back to bytes for a field name that isn't valid UTF-8. */
static PyObject *field_key_to_py(const char *data, Py_ssize_t len, int native)
{
    if (!native)
        return PyBytes_FromStringAndSize(data, len);
    PyObject *utf8_str = PyUnicode_DecodeUTF8(data, len, NULL);
    if (utf8_str)
        return utf8_str;
    PyErr_Clear();
    return PyBytes_FromStringAndSize(data, len);
}

static void free_sds_array(sds *items, Py_ssize_t item_count)
{
    if (!items)
        return;
    for (Py_ssize_t idx = 0; idx < item_count; idx++)
        sds_free(items[idx]);
}

/* Build parallel field/value sds arrays from a Python dict {field: value}. */
static int mapping_to_sds_pairs(PyObject *mapping, sds **fields_out, sds **values_out, Py_ssize_t *count_out)
{
    Py_ssize_t mapping_size = PyDict_Size(mapping);
    *count_out = mapping_size;
    if (mapping_size == 0)
    {
        *fields_out = NULL;
        *values_out = NULL;
        return 0;
    }

    sds *fields = calloc((size_t)mapping_size, sizeof(sds));
    sds *values = calloc((size_t)mapping_size, sizeof(sds));
    if (!fields || !values)
    {
        free(fields);
        free(values);
        PyErr_NoMemory();
        return -1;
    }

    PyObject *map_key, *map_val;
    Py_ssize_t dict_pos = 0, pair_count = 0;
    while (PyDict_Next(mapping, &dict_pos, &map_key, &map_val))
    {
        sds field_sds = pyobj_to_sds(map_key);
        sds value_sds = field_sds ? pyobj_to_tagged_sds(map_val) : NULL;
        if (!field_sds || !value_sds)
        {
            if (field_sds)
                sds_free(field_sds);
            if (value_sds)
                sds_free(value_sds);
            free_sds_array(fields, pair_count);
            free_sds_array(values, pair_count);
            free(fields);
            free(values);
            return -1;
        }
        fields[pair_count] = field_sds;
        values[pair_count] = value_sds;
        pair_count++;
    }

    *fields_out = fields;
    *values_out = values;
    return 0;
}

/* Store field/value pairs into the hash at key (creating it if needed),
 * emit a single HSET AOF record, and report how many fields were new. */
static int hash_apply_fields(credish_store *store, PyObject *handle, char *key, int key_len,
                             sds *fields, sds *values, Py_ssize_t field_count, int *added_out)
{
    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return -1;

    int aof_enabled = (store->config.persist_mode == PERSIST_AOF || store->config.persist_mode == PERSIST_HYBRID);
    const char **aof_argv = aof_enabled ? malloc((size_t)(1 + 2 * field_count) * sizeof(char *)) : NULL;
    size_t *aof_lens = aof_enabled ? malloc((size_t)(1 + 2 * field_count) * sizeof(size_t)) : NULL;
    if (aof_argv && aof_lens)
    {
        aof_argv[0] = key;
        aof_lens[0] = (size_t)key_len;
        for (Py_ssize_t idx = 0; idx < field_count; idx++)
        {
            aof_argv[1 + 2 * idx] = fields[idx];
            aof_lens[1 + 2 * idx] = SDS_LEN(fields[idx]);
            aof_argv[2 + 2 * idx] = values[idx];
            aof_lens[2 + 2 * idx] = SDS_LEN(values[idx]);
        }
    }

    int is_wrong_type = 0;
    int is_oom = 0;
    int added_count = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *hash_obj = db_lookup_write(database, key, key_len);

    if (!hash_obj)
    {
        hash_obj = obj_create_hash();
        if (hash_obj)
            db_set(database, key, key_len, hash_obj, store);
        else
            is_oom = 1;
    }
    else if (hash_obj->type != OBJ_HASH)
    {
        is_wrong_type = 1;
    }

    if (!is_wrong_type && !is_oom)
    {
        dict *hash_dict = (dict *)hash_obj->ptr;
        for (Py_ssize_t idx = 0; idx < field_count; idx++)
        {
            int is_new = dict_find(hash_dict, fields[idx]) == NULL;
            dict_replace(hash_dict, fields[idx], values[idx]);
            added_count += is_new;
        }
        if (aof_argv && aof_lens)
            aof_log(store, database->id, "HSET", (int)(1 + 2 * field_count), aof_argv, aof_lens);
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    free(aof_argv);
    free(aof_lens);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return -1;
    }
    if (is_oom)
    {
        PyErr_NoMemory();
        return -1;
    }

    if (added_out)
        *added_out = added_count;
    return 0;
}

PyObject *py_hset(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "field", "value", "mapping", NULL};
    PyObject *handle, *key_obj;
    PyObject *field_obj = NULL, *value_obj = NULL, *mapping = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|OOO", kwlist,
                                     &handle, &key_obj, &field_obj, &value_obj, &mapping))
        return NULL;

    int has_mapping = mapping && mapping != Py_None;
    if (has_mapping && !PyDict_Check(mapping))
    {
        PyErr_SetString(PyExc_TypeError, "mapping must be a dict");
        return NULL;
    }
    if (!has_mapping && (!field_obj || field_obj == Py_None || !value_obj))
    {
        PyErr_SetString(PyExc_ValueError, "HSET requires either field/value or mapping");
        return NULL;
    }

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

    sds *fields, *values;
    Py_ssize_t field_count;

    if (has_mapping)
    {
        if (mapping_to_sds_pairs(mapping, &fields, &values, &field_count) != 0)
        {
            credish_release_store(store);
            return NULL;
        }
        if (field_count == 0)
        {
            credish_release_store(store);
            return PyLong_FromLong(0);
        }
    }
    else
    {
        fields = calloc(1, sizeof(sds));
        values = calloc(1, sizeof(sds));
        if (!fields || !values)
        {
            free(fields);
            free(values);
            credish_release_store(store);
            return PyErr_NoMemory();
        }
        sds field_sds = pyobj_to_sds(field_obj);
        sds value_sds = field_sds ? pyobj_to_tagged_sds(value_obj) : NULL;
        if (!field_sds || !value_sds)
        {
            if (field_sds)
                sds_free(field_sds);
            if (value_sds)
                sds_free(value_sds);
            free(fields);
            free(values);
            credish_release_store(store);
            return NULL;
        }
        fields[0] = field_sds;
        values[0] = value_sds;
        field_count = 1;
    }

    int added_count = 0;
    int apply_status = hash_apply_fields(store, handle, key, key_len, fields, values, field_count, &added_count);
    credish_release_store(store);

    free_sds_array(fields, field_count);
    free_sds_array(values, field_count);
    free(fields);
    free(values);

    if (apply_status != 0)
        return NULL;
    return PyLong_FromLong(added_count);
}

PyObject *py_hget(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "field", "native", NULL};
    PyObject *handle, *key_obj, *field_obj;
    PyObject *native_obj = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOO|O", kwlist,
                                     &handle, &key_obj, &field_obj, &native_obj))
        return NULL;
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;
    int native;
    if (native_obj == NULL || native_obj == Py_None)
        native = store->config.decode_responses;
    else
        native = PyObject_IsTrue(native_obj);
    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }
    sds field_sds = pyobj_to_sds(field_obj);
    if (!field_sds)
    {
        credish_release_store(store);
        return NULL;
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        sds_free(field_sds);
        credish_release_store(store);
        return NULL;
    }

    sds value_copy = NULL;
    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *hash_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        hash_obj = db_lookup(database, key, key_len);
    }
    if (hash_obj)
    {
        if (hash_obj->type != OBJ_HASH)
            is_wrong_type = 1;
        else
        {
            sds value_sds = dict_fetch_value_ro((dict *)hash_obj->ptr, field_sds);
            if (value_sds)
            {
                value_copy = sds_dup(value_sds);
                if (!value_copy)
                    is_oom = 1;
            }
        }
    }
    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    sds_free(field_sds);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (is_oom)
        return PyErr_NoMemory();
    if (!value_copy)
        Py_RETURN_NONE;

    PyObject *result = native ? tagged_value_to_native(value_copy) : tagged_value_to_bytes(value_copy);
    sds_free(value_copy);
    return result;
}

PyObject *py_hmset(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle, *key_obj, *mapping;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &mapping))
        return NULL;
    if (!PyDict_Check(mapping))
    {
        PyErr_SetString(PyExc_TypeError, "mapping must be a dict");
        return NULL;
    }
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

    sds *fields, *values;
    Py_ssize_t field_count;
    if (mapping_to_sds_pairs(mapping, &fields, &values, &field_count) != 0)
    {
        credish_release_store(store);
        return NULL;
    }
    if (field_count == 0)
    {
        credish_release_store(store);
        Py_RETURN_TRUE;
    }

    int apply_status = hash_apply_fields(store, handle, key, key_len, fields, values, field_count, NULL);
    credish_release_store(store);

    free_sds_array(fields, field_count);
    free_sds_array(values, field_count);
    free(fields);
    free(values);

    if (apply_status != 0)
        return NULL;
    Py_RETURN_TRUE;
}

PyObject *py_hmget(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "fields", "native", NULL};
    PyObject *handle, *key_obj, *fields_list;
    PyObject *native_obj = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOO|O", kwlist,
                                     &handle, &key_obj, &fields_list, &native_obj))
        return NULL;
    if (!PyList_Check(fields_list))
    {
        PyErr_SetString(PyExc_TypeError, "expected list");
        return NULL;
    }
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;
    int native;
    if (native_obj == NULL || native_obj == Py_None)
        native = store->config.decode_responses;
    else
        native = PyObject_IsTrue(native_obj);
    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }

    Py_ssize_t field_count = PyList_GET_SIZE(fields_list);
    sds *fields = field_count ? calloc((size_t)field_count, sizeof(sds)) : NULL;
    if (field_count && !fields)
    {
        credish_release_store(store);
        return PyErr_NoMemory();
    }
    for (Py_ssize_t idx = 0; idx < field_count; idx++)
    {
        fields[idx] = pyobj_to_sds(PyList_GET_ITEM(fields_list, idx));
        if (!fields[idx])
        {
            free_sds_array(fields, idx);
            free(fields);
            credish_release_store(store);
            return NULL;
        }
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        free_sds_array(fields, field_count);
        free(fields);
        credish_release_store(store);
        return NULL;
    }

    sds *value_copies = field_count ? calloc((size_t)field_count, sizeof(sds)) : NULL;
    if (field_count && !value_copies)
    {
        free_sds_array(fields, field_count);
        free(fields);
        credish_release_store(store);
        return PyErr_NoMemory();
    }

    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *hash_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        hash_obj = db_lookup(database, key, key_len);
    }
    if (hash_obj && hash_obj->type != OBJ_HASH)
    {
        is_wrong_type = 1;
    }
    else if (hash_obj)
    {
        dict *hash_dict = (dict *)hash_obj->ptr;
        for (Py_ssize_t idx = 0; idx < field_count; idx++)
        {
            sds value_sds = dict_fetch_value_ro(hash_dict, fields[idx]);
            if (value_sds)
            {
                value_copies[idx] = sds_dup(value_sds);
                if (!value_copies[idx])
                {
                    is_oom = 1;
                    break;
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

    free_sds_array(fields, field_count);
    free(fields);

    if (is_wrong_type || is_oom)
    {
        free_sds_array(value_copies, field_count);
        free(value_copies);
        if (is_wrong_type)
        {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    PyObject *result_list = PyList_New(field_count);
    if (!result_list)
    {
        free_sds_array(value_copies, field_count);
        free(value_copies);
        return NULL;
    }
    for (Py_ssize_t idx = 0; idx < field_count; idx++)
    {
        PyObject *item;
        if (value_copies[idx])
        {
            item = native ? tagged_value_to_native(value_copies[idx]) : tagged_value_to_bytes(value_copies[idx]);
            sds_free(value_copies[idx]);
            if (!item)
            {
                for (Py_ssize_t rem_idx = idx + 1; rem_idx < field_count; rem_idx++)
                    if (value_copies[rem_idx]) sds_free(value_copies[rem_idx]);
                free(value_copies);
                Py_DECREF(result_list);
                return NULL;
            }
        }
        else
        {
            item = Py_None;
            Py_INCREF(item);
        }
        PyList_SET_ITEM(result_list, idx, item);
    }
    free(value_copies);
    return result_list;
}

PyObject *py_hdel(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle, *key_obj, *fields_list;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &fields_list))
        return NULL;
    if (!PyList_Check(fields_list))
    {
        PyErr_SetString(PyExc_TypeError, "expected list");
        return NULL;
    }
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

    Py_ssize_t field_count = PyList_GET_SIZE(fields_list);
    sds *fields = field_count ? calloc((size_t)field_count, sizeof(sds)) : NULL;
    if (field_count && !fields)
    {
        credish_release_store(store);
        return PyErr_NoMemory();
    }
    for (Py_ssize_t idx = 0; idx < field_count; idx++)
    {
        fields[idx] = pyobj_to_sds(PyList_GET_ITEM(fields_list, idx));
        if (!fields[idx])
        {
            free_sds_array(fields, idx);
            free(fields);
            credish_release_store(store);
            return NULL;
        }
    }

    credish_db *database = credish_get_db(handle, store);
    if (!database)
    {
        free_sds_array(fields, field_count);
        free(fields);
        credish_release_store(store);
        return NULL;
    }

    int aof_enabled = (store->config.persist_mode == PERSIST_AOF || store->config.persist_mode == PERSIST_HYBRID);
    const char **aof_argv = (field_count > 0 && aof_enabled) ? malloc((size_t)(1 + field_count) * sizeof(char *)) : NULL;
    size_t *aof_lens = (field_count > 0 && aof_enabled) ? malloc((size_t)(1 + field_count) * sizeof(size_t)) : NULL;
    Py_ssize_t removed_count = 0;
    int removed_total = 0;
    int is_wrong_type = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *hash_obj = db_lookup_write(database, key, key_len);
    if (hash_obj)
    {
        if (hash_obj->type != OBJ_HASH)
        {
            is_wrong_type = 1;
        }
        else
        {
            dict *hash_dict = (dict *)hash_obj->ptr;
            if (aof_argv && aof_lens)
            {
                aof_argv[0] = key;
                aof_lens[0] = (size_t)key_len;
            }
            for (Py_ssize_t idx = 0; idx < field_count; idx++)
            {
                if (dict_delete(hash_dict, fields[idx]) == 0)
                {
                    removed_total++;
                    if (aof_argv && aof_lens)
                    {
                        aof_argv[1 + removed_count] = fields[idx];
                        aof_lens[1 + removed_count] = SDS_LEN(fields[idx]);
                    }
                    removed_count++;
                }
            }
            if (removed_count > 0 && aof_argv && aof_lens)
                aof_log(store, database->id, "HDEL", (int)(1 + removed_count), aof_argv, aof_lens);
            if (removed_count > 0 && dict_size(hash_dict) == 0)
                db_del(database, key, key_len, store);
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    free(aof_argv);
    free(aof_lens);
    free_sds_array(fields, field_count);
    free(fields);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromLong(removed_total);
}

PyObject *py_hexists(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle, *key_obj, *field_obj;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &field_obj))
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
    sds field_sds = pyobj_to_sds(field_obj);
    if (!field_sds)
    {
        credish_release_store(store);
        return NULL;
    }

    int field_exists = 0;
    int is_wrong_type = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *hash_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        hash_obj = db_lookup(database, key, key_len);
    }
    if (hash_obj)
    {
        if (hash_obj->type != OBJ_HASH)
            is_wrong_type = 1;
        else
            field_exists = dict_find_ro((dict *)hash_obj->ptr, field_sds) != NULL;
    }
    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    sds_free(field_sds);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (field_exists)
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

PyObject *py_hgetall(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "native", NULL};
    PyObject *handle, *key_obj;
    PyObject *native_obj = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|O", kwlist, &handle, &key_obj, &native_obj))
        return NULL;
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;
    int native;
    if (native_obj == NULL || native_obj == Py_None)
        native = store->config.decode_responses;
    else
        native = PyObject_IsTrue(native_obj);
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

    sds *out_keys = NULL;
    sds *out_vals = NULL;
    size_t entry_count = 0;
    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *hash_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        hash_obj = db_lookup(database, key, key_len);
    }
    if (hash_obj)
    {
        if (hash_obj->type != OBJ_HASH)
        {
            is_wrong_type = 1;
        }
        else
        {
            dict *hash_dict = (dict *)hash_obj->ptr;
            size_t hash_cap = dict_size(hash_dict);
            if (hash_cap > 0)
            {
                out_keys = calloc(hash_cap, sizeof(sds));
                out_vals = calloc(hash_cap, sizeof(sds));
                if (!out_keys || !out_vals)
                {
                    is_oom = 1;
                }
                else
                {
                    dict_iterator dict_iter;
                    dict_iter_init_ro(&dict_iter, hash_dict);
                    dict_entry *entry;
                    while ((entry = dict_iter_next(&dict_iter)))
                    {
                        sds key_dup = sds_dup((sds)entry->key);
                        sds val_dup = sds_dup((sds)entry->v.val);
                        if (!key_dup || !val_dup)
                        {
                            sds_free(key_dup);
                            sds_free(val_dup);
                            is_oom = 1;
                            break;
                        }
                        out_keys[entry_count] = key_dup;
                        out_vals[entry_count] = val_dup;
                        entry_count++;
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

    if (is_wrong_type || is_oom)
    {
        free_sds_array(out_keys, (Py_ssize_t)entry_count);
        free_sds_array(out_vals, (Py_ssize_t)entry_count);
        free(out_keys);
        free(out_vals);
        if (is_wrong_type)
        {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    PyObject *result_dict = PyDict_New();
    if (!result_dict)
    {
        free_sds_array(out_keys, (Py_ssize_t)entry_count);
        free_sds_array(out_vals, (Py_ssize_t)entry_count);
        free(out_keys);
        free(out_vals);
        return NULL;
    }
    for (size_t idx = 0; idx < entry_count; idx++)
    {
        PyObject *py_field = field_key_to_py(out_keys[idx], (Py_ssize_t)SDS_LEN(out_keys[idx]), native);
        PyObject *py_value = py_field ? (native ? tagged_value_to_native(out_vals[idx]) : tagged_value_to_bytes(out_vals[idx])) : NULL;
        if (py_field && py_value)
            PyDict_SetItem(result_dict, py_field, py_value);
        Py_XDECREF(py_field);
        Py_XDECREF(py_value);
        sds_free(out_keys[idx]);
        sds_free(out_vals[idx]);
    }
    free(out_keys);
    free(out_vals);
    return result_dict;
}

/* Shared body for HKEYS/HVALS: collect either the dict's keys or values.
 * `native` only ever applies to values — field names are never tagged. */
static PyObject *hash_collect(credish_store *store, PyObject *handle, char *key, int key_len,
                              int want_values, int native)
{
    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return NULL;

    sds *items = NULL;
    size_t item_count = 0;
    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *hash_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        hash_obj = db_lookup(database, key, key_len);
    }
    if (hash_obj)
    {
        if (hash_obj->type != OBJ_HASH)
        {
            is_wrong_type = 1;
        }
        else
        {
            dict *hash_dict = (dict *)hash_obj->ptr;
            size_t hash_cap = dict_size(hash_dict);
            if (hash_cap > 0)
            {
                items = calloc(hash_cap, sizeof(sds));
                if (!items)
                {
                    is_oom = 1;
                }
                else
                {
                    dict_iterator dict_iter;
                    dict_iter_init_ro(&dict_iter, hash_dict);
                    dict_entry *entry;
                    while ((entry = dict_iter_next(&dict_iter)))
                    {
                        sds src_sds = want_values ? (sds)entry->v.val : (sds)entry->key;
                        sds dup_sds = sds_dup(src_sds);
                        if (!dup_sds)
                        {
                            is_oom = 1;
                            break;
                        }
                        items[item_count++] = dup_sds;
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

    if (is_wrong_type || is_oom)
    {
        free_sds_array(items, (Py_ssize_t)item_count);
        free(items);
        if (is_wrong_type)
        {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }

    PyObject *result_list = PyList_New((Py_ssize_t)item_count);
    if (!result_list)
    {
        free_sds_array(items, (Py_ssize_t)item_count);
        free(items);
        return NULL;
    }
    for (size_t idx = 0; idx < item_count; idx++)
    {
        PyObject *item = want_values
            ? (native ? tagged_value_to_native(items[idx]) : tagged_value_to_bytes(items[idx]))
            : field_key_to_py(items[idx], (Py_ssize_t)SDS_LEN(items[idx]), native);
        sds_free(items[idx]);
        if (!item)
        {
            for (size_t rem_idx = idx + 1; rem_idx < item_count; rem_idx++)
                sds_free(items[rem_idx]);
            free(items);
            Py_DECREF(result_list);
            return NULL;
        }
        PyList_SET_ITEM(result_list, (Py_ssize_t)idx, item);
    }
    free(items);
    return result_list;
}

PyObject *py_hkeys(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "native", NULL};
    PyObject *handle, *key_obj;
    PyObject *native_obj = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|O", kwlist, &handle, &key_obj, &native_obj))
        return NULL;
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;
    int native;
    if (native_obj == NULL || native_obj == Py_None)
        native = store->config.decode_responses;
    else
        native = PyObject_IsTrue(native_obj);
    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }
    PyObject *result = hash_collect(store, handle, key, key_len, 0, native);
    credish_release_store(store);
    return result;
}

PyObject *py_hvals(PyObject *self, PyObject *args, PyObject *kwargs)
{
    (void)self;
    static char *kwlist[] = {"handle", "key", "native", NULL};
    PyObject *handle, *key_obj;
    PyObject *native_obj = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|O", kwlist, &handle, &key_obj, &native_obj))
        return NULL;
    credish_store *store = credish_acquire_store(handle);
    if (!store)
        return NULL;
    int native;
    if (native_obj == NULL || native_obj == Py_None)
        native = store->config.decode_responses;
    else
        native = PyObject_IsTrue(native_obj);
    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
    {
        credish_release_store(store);
        return NULL;
    }
    PyObject *result = hash_collect(store, handle, key, key_len, 1, native);
    credish_release_store(store);
    return result;
}

PyObject *py_hlen(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle, *key_obj;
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

    size_t hash_len = 0;
    int is_wrong_type = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *hash_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired)
    {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        hash_obj = db_lookup(database, key, key_len);
    }
    if (hash_obj)
    {
        if (hash_obj->type != OBJ_HASH)
            is_wrong_type = 1;
        else
            hash_len = dict_size((dict *)hash_obj->ptr);
    }
    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromSsize_t((Py_ssize_t)hash_len);
}

PyObject *py_hincrby(PyObject *self, PyObject *args)
{
    (void)self;
    PyObject *handle, *key_obj, *field_obj;
    long long amount;
    if (!PyArg_ParseTuple(args, "OOOL", &handle, &key_obj, &field_obj, &amount))
        return NULL;
    credish_store *store = credish_get_store(handle);
    if (!store)
        return NULL;
    char *key;
    int key_len;
    if (!decode_key(key_obj, &key, &key_len))
        return NULL;
    credish_db *database = credish_get_db(handle, store);
    if (!database)
        return NULL;
    sds field_sds = pyobj_to_sds(field_obj);
    if (!field_sds)
        return NULL;

    long long int_val = 0;
    int is_wrong_type = 0;
    int is_bad_int = 0;
    int is_overflow = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *hash_obj = db_lookup_write(database, key, key_len);
    if (!hash_obj)
    {
        hash_obj = obj_create_hash();
        if (hash_obj)
            db_set(database, key, key_len, hash_obj, store);
        else
            is_oom = 1;
    }
    else if (hash_obj->type != OBJ_HASH)
    {
        is_wrong_type = 1;
    }

    if (!is_wrong_type && !is_oom)
    {
        dict *hash_dict = (dict *)hash_obj->ptr;
        sds existing_sds = dict_fetch_value(hash_dict, field_sds);
        if (existing_sds)
        {
            /* Skip the 1-byte encoding tag ahead of the payload. */
            size_t value_len = SDS_LEN(existing_sds);
            size_t payload_len = value_len > 0 ? value_len - 1 : 0;
            const char *payload = value_len > 0 ? existing_sds + 1 : "";
            int parse_rc = parse_strict_llong(payload, payload_len, &int_val);
            if (parse_rc == 0)
                is_bad_int = 1;
            else if (parse_rc < 0)
                is_overflow = 1;
        }
        if (!is_bad_int && !is_overflow)
        {
            if ((amount > 0 && int_val > LLONG_MAX - amount) ||
                (amount < 0 && int_val < LLONG_MIN - amount))
            {
                is_overflow = 1;
            }
            else
            {
                int_val += amount;
                char result_buf[24];
                int result_len = snprintf(result_buf, sizeof(result_buf), "%lld", int_val);
                sds new_tagged_val = sds_newlen(NULL, (size_t)result_len + 1);
                if (!new_tagged_val)
                {
                    is_oom = 1;
                }
                else
                {
                    new_tagged_val[0] = (char)OBJ_ENCODING_INT;
                    memcpy(new_tagged_val + 1, result_buf, (size_t)result_len);
                    dict_replace(hash_dict, field_sds, new_tagged_val);
                    const char *aof_argv[] = {key, field_sds, new_tagged_val};
                    size_t aof_lens[] = {(size_t)key_len, SDS_LEN(field_sds), SDS_LEN(new_tagged_val)};
                    aof_log(store, database->id, "HSET", 3, aof_argv, aof_lens);
                    sds_free(new_tagged_val);
                }
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    credish_release_store(store);
    sds_free(field_sds);

    if (is_wrong_type)
    {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (is_bad_int)
    {
        PyErr_SetString(PyExc_ValueError, "hash value is not an integer");
        return NULL;
    }
    if (is_overflow)
    {
        PyErr_SetString(PyExc_OverflowError, "increment or decrement would overflow");
        return NULL;
    }
    if (is_oom)
        return PyErr_NoMemory();

    return PyLong_FromLongLong(int_val);
}
