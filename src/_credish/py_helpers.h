#ifndef CREDISH_PY_HELPERS_H
#define CREDISH_PY_HELPERS_H

#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <stdint.h>
#include "db.h"
#include "sds.h"
#include "object.h"

#define CAPSULE_NAME "credish._credish.store"

extern int g_closed_sentinel;

credish_store *credish_get_store(PyObject *handle);
credish_store *credish_acquire_store(PyObject *handle);
void credish_release_store(credish_store *store);
int get_db_id(PyObject *handle);
credish_db *credish_get_db(PyObject *handle, credish_store *store);
int decode_key(PyObject *py_obj, char **key_out, int *key_len_out);
sds pyobj_to_sds(PyObject *py_obj);
int parse_strict_llong(const char *str, size_t len, long long *out);
int64_t now_ms_mod(void);

#endif /* CREDISH_PY_HELPERS_H */

