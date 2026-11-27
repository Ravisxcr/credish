#include "py_helpers.h"
#include "platform.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_closed_sentinel;

credish_store *credish_get_store(PyObject *handle) {
    credish_store *store = PyCapsule_GetPointer(handle, CAPSULE_NAME);
    if (!store && PyTuple_Check(handle) && PyTuple_GET_SIZE(handle) == 2) {
        PyErr_Clear();
        store = PyCapsule_GetPointer(PyTuple_GET_ITEM(handle, 0), CAPSULE_NAME);
    }
    if (!store)
        return NULL;
    if (store == (credish_store *)&g_closed_sentinel) {
        PyErr_SetString(PyExc_ValueError, "I/O operation on closed CredishClient");
        return NULL;
    }
    return store;
}

credish_store *credish_acquire_store(PyObject *handle) {
    credish_store *store = credish_get_store(handle);
    if (!store)
        return NULL;
    credish_mutex_lock(&store->lifecycle_lock);
    if (store->closing) {
        credish_mutex_unlock(&store->lifecycle_lock);
        PyErr_SetString(PyExc_ValueError, "I/O operation on closed CredishClient");
        return NULL;
    }
    store->active_ops++;
    credish_mutex_unlock(&store->lifecycle_lock);
    return store;
}

void credish_release_store(credish_store *store) {
    if (!store)
        return;
    credish_mutex_lock(&store->lifecycle_lock);
    if (store->active_ops > 0)
        store->active_ops--;
    credish_mutex_unlock(&store->lifecycle_lock);
}

int get_db_id(PyObject *handle) {
    if (PyTuple_Check(handle) && PyTuple_GET_SIZE(handle) == 2) {
        long db_id = PyLong_AsLong(PyTuple_GET_ITEM(handle, 1));
        if (PyErr_Occurred()) return -1;
        return (int)db_id;
    }
    return 0;
}

credish_db *credish_get_db(PyObject *handle, credish_store *store) {
    if (!PyTuple_Check(handle)) 
        return &store->dbs[0];
    
    int db_id = get_db_id(handle);
    credish_db *database = store_select_db(store, db_id);
    
    if (!database) 
        PyErr_SetString(PyExc_ValueError, "db index out of range");
    return database;
}

/* Decode a Python str/bytes arg to (char*, int) */
int decode_key(PyObject *py_obj, char **key_out, int *key_len_out) {
    if (PyBytes_Check(py_obj)) {
        Py_ssize_t byte_len = PyBytes_GET_SIZE(py_obj);
        if (byte_len > INT_MAX) {
            PyErr_SetString(PyExc_ValueError, "key too large");
            return 0;
        }
        *key_out = PyBytes_AS_STRING(py_obj);
        *key_len_out = (int)byte_len;
        return 1;
    }
    if (PyUnicode_Check(py_obj)) {
        Py_ssize_t utf8_size;
        char *utf8_ptr = (char *)PyUnicode_AsUTF8AndSize(py_obj, &utf8_size);
        if (!utf8_ptr)
            return 0;
        if (utf8_size > INT_MAX) {
            PyErr_SetString(PyExc_ValueError, "key too large");
            return 0;
        }
        *key_out = utf8_ptr;
        *key_len_out = (int)utf8_size;
        return 1;
    }
    PyErr_SetString(PyExc_TypeError, "key must be str or bytes");
    return 0;
}

/* Coerce any Python value to an sds (for SET value, LPUSH members, etc.) */
sds pyobj_to_sds(PyObject *py_obj) {
    if (PyBytes_Check(py_obj))
        return sds_newlen(
            PyBytes_AS_STRING(py_obj),
            (size_t)PyBytes_GET_SIZE(py_obj)
        );
    if (PyUnicode_Check(py_obj)) {
        Py_ssize_t str_len;
        const char *utf8_str = PyUnicode_AsUTF8AndSize(py_obj, &str_len);
        return utf8_str ? sds_newlen(utf8_str, (size_t)str_len) : NULL;
    }
    if (PyLong_Check(py_obj)) {
        long long int_value = PyLong_AsLongLong(py_obj);
        char int_buf[24];
        int int_len = snprintf(int_buf, sizeof(int_buf), "%lld", int_value);
        return sds_newlen(int_buf, (size_t)int_len);
    }
    if (PyFloat_Check(py_obj)) {
        double float_value = PyFloat_AS_DOUBLE(py_obj);
        char float_buf[32];
        int float_len = snprintf(float_buf, sizeof(float_buf), "%.17g", float_value);
        return sds_newlen(float_buf, (size_t)float_len);
    }
    PyErr_SetString(PyExc_TypeError, "value must be str, bytes, int, or float");
    return NULL;
}

int parse_strict_llong(const char *str, size_t len, long long *out) {
    if (len == 0 || len >= 64)
        return 0;
    unsigned char first = (unsigned char)str[0];
    if (first != '-' && first != '+' && (first < '0' || first > '9'))
        return 0;
    char buf[64];
    memcpy(buf, str, len);
    buf[len] = '\0';
    errno = 0;
    char *parse_end = NULL;
    long long parsed = strtoll(buf, &parse_end, 10);
    if (*parse_end != '\0')
        return 0;
    if (errno == ERANGE)
        return -1;
    *out = parsed;
    return 1;
}

int64_t now_ms_mod(void) {
    return credish_now_ms();
}

