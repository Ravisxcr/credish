#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "py_zset.h"
#include "py_helpers.h"
#include "object.h"
#include "sds.h"
#include "dict.h"
#include "skiplist.h"
#include <math.h>
#include "platform.h"
#include "persistence/aof.h"
#include <stdlib.h>
#include <stdio.h>

static PyObject *zset_py_member_score(sds member, double score, int with_scores) {
    PyObject *member_bytes = PyBytes_FromStringAndSize(member, (Py_ssize_t)SDS_LEN(member));

    if (!member_bytes) return NULL;
    if (!with_scores) return member_bytes;

    PyObject *score_float = PyFloat_FromDouble(score);

    if (!score_float) { Py_DECREF(member_bytes); return NULL; }

    PyObject *pair_tuple = PyTuple_Pack(2, member_bytes, score_float);

    Py_DECREF(member_bytes);
    Py_DECREF(score_float);

    return pair_tuple;
}

static int zset_score_from_py(PyObject *score_obj, double *score_out) {
    double score = PyFloat_AsDouble(score_obj);

    if (PyErr_Occurred()) return 0;
    if (isnan(score)) {
        PyErr_SetString(PyExc_ValueError, "score is not a valid float");
        return 0;
    }
    *score_out = score;

    return 1;
}

static int zset_add(zset *zset_ptr, sds member, double score, int only_new, int only_existing,
                    int only_greater, int only_less, int *added_out, int *changed_out) {
    double *old_score_ptr = dict_fetch_value(zset_ptr->dict, member);
    *added_out = 0;
    *changed_out = 0;

    if (old_score_ptr) {
        double old_score = *old_score_ptr;
        if (only_new) return 0;
        if ((only_greater && score <= old_score) || (only_less && score >= old_score)) return 0;
        if (score != old_score) {
            zsl_delete(zset_ptr->zsl, old_score, member);
            zsl_insert(zset_ptr->zsl, score, sds_dup(member));
            dict_replace(zset_ptr->dict, member, &score);
            *changed_out = 1;
        }
        return 1;
    }

    if (only_existing) return 0;
    dict_replace(zset_ptr->dict, member, &score);
    zsl_insert(zset_ptr->zsl, score, sds_dup(member));
    *added_out = 1;

    return 1;
}

static int zset_delete_member(zset *zset_ptr, sds member) {
    double *score_ptr = dict_fetch_value(zset_ptr->dict, member);
    if (!score_ptr) return 0;
    double old_score = *score_ptr;
    if (!zsl_delete(zset_ptr->zsl, old_score, member)) return 0;
    dict_delete(zset_ptr->dict, member);
    return 1;
}

PyObject *py_zadd(PyObject *self, PyObject *args, PyObject *kwargs) {
    (void)self;
    static char *kwlist[] = {"handle","key","mapping","nx","xx","gt","lt","ch",NULL};
    PyObject *handle, *key_obj, *mapping;
    int only_new = 0, only_existing = 0, only_greater = 0, only_less = 0, count_changed = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOO|bbbbb", kwlist,
            &handle, &key_obj, &mapping, &only_new, &only_existing, &only_greater, &only_less, &count_changed))
        return NULL;
    if (!PyDict_Check(mapping)) {
        PyErr_SetString(PyExc_TypeError, "mapping must be a dict");
        return NULL;
    }
    if ((only_new && only_existing) || (only_greater && only_less) ||
        (only_new && (only_greater || only_less))) {
        PyErr_SetString(PyExc_ValueError, "invalid ZADD options");
        return NULL;
    }

    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    Py_ssize_t member_count = PyDict_Size(mapping);
    if (member_count == 0) {
        credish_release_store(store);
        return PyLong_FromLong(0);
    }
    sds *members = calloc((size_t)member_count, sizeof(sds));
    double *scores = calloc((size_t)member_count, sizeof(double));
    if (!members || !scores) {
        free(members); free(scores);
        credish_release_store(store);
        return PyErr_NoMemory();
    }

    PyObject *map_key, *map_val;
    Py_ssize_t dict_pos = 0, parsed_count = 0;
    while (PyDict_Next(mapping, &dict_pos, &map_key, &map_val)) {
        sds member_sds = pyobj_to_sds(map_key);
        double score;
        if (!member_sds || !zset_score_from_py(map_val, &score)) {
            if (member_sds) sds_free(member_sds);
            for (Py_ssize_t idx = 0; idx < parsed_count; idx++) sds_free(members[idx]);
            free(members); free(scores);
            credish_release_store(store);
            return NULL;
        }
        members[parsed_count] = member_sds;
        scores[parsed_count] = score;
        parsed_count++;
    }

    int result_count = 0;
    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *zset_obj = db_lookup_write(database, key, key_len);
    if (!zset_obj) {
        zset_obj = obj_create_zset();
        if (zset_obj) db_set(database, key, key_len, zset_obj, store);
        else is_oom = 1;
    } else if (zset_obj->type != OBJ_ZSET) {
        is_wrong_type = 1;
    }
    if (!is_wrong_type && !is_oom) {
        zset *zset_ptr = (zset *)zset_obj->ptr;
        for (Py_ssize_t idx = 0; idx < parsed_count; idx++) {
            int added = 0, changed = 0;
            if (zset_add(zset_ptr, members[idx], scores[idx], only_new, only_existing,
                         only_greater, only_less, &added, &changed)) {
                if (added || changed) {
                    char score_buf[64];
                    int score_len = snprintf(score_buf, sizeof(score_buf), "%.17g", scores[idx]);
                    const char *aof_argv[] = { key, score_buf, members[idx] };
                    size_t aof_lens[] = { (size_t)key_len, (size_t)score_len, SDS_LEN(members[idx]) };
                    aof_log(store, database->id, "ZADD", 3, aof_argv, aof_lens);
                }
                result_count += count_changed ? (added || changed) : added;
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    for (Py_ssize_t idx = 0; idx < parsed_count; idx++) sds_free(members[idx]);
    free(members); free(scores);

    if (is_wrong_type) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (is_oom) return PyErr_NoMemory();
    return PyLong_FromLong(result_count);
}

static PyObject *zset_build_py_list(sds *members, double *scores, Py_ssize_t member_count, int with_scores) {
    PyObject *result_list = PyList_New(member_count);
    if (!result_list) {
        for (Py_ssize_t idx = 0; idx < member_count; idx++) sds_free(members[idx]);
        free(members); free(scores);
        return NULL;
    }
    for (Py_ssize_t idx = 0; idx < member_count; idx++) {
        PyObject *item = zset_py_member_score(members[idx], scores[idx], with_scores);
        sds_free(members[idx]);
        if (!item) {
            for (Py_ssize_t rem_idx = idx + 1; rem_idx < member_count; rem_idx++) sds_free(members[rem_idx]);
            free(members); free(scores);
            Py_DECREF(result_list);
            return NULL;
        }
        PyList_SET_ITEM(result_list, idx, item);
    }
    free(members); free(scores);
    return result_list;
}

static PyObject *py_zrange_common(PyObject *self, PyObject *args, PyObject *kwargs, int reverse) {
    (void)self;
    static char *kwlist[] = {"handle","key","start","stop","withscores",NULL};
    PyObject *handle, *key_obj;
    int start_idx, stop_idx, with_scores = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOii|b", kwlist,
            &handle, &key_obj, &start_idx, &stop_idx, &with_scores))
        return NULL;
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    sds *out_members = NULL;
    double *out_scores = NULL;
    Py_ssize_t member_count = 0;
    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *zset_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        zset_obj = db_lookup(database, key, key_len);
    }
    if (zset_obj) {
        if (zset_obj->type != OBJ_ZSET) {
            is_wrong_type = 1;
        } else {
            zset *zset_ptr = (zset *)zset_obj->ptr;
            long total_len = (long)zset_ptr->zsl->length;
            if (start_idx < 0) start_idx = (int)(total_len + start_idx);
            if (stop_idx < 0) stop_idx = (int)(total_len + stop_idx);
            if (start_idx < 0) start_idx = 0;
            if (stop_idx >= total_len) stop_idx = (int)total_len - 1;
            if (start_idx <= stop_idx && total_len > 0) {
                Py_ssize_t slice_cap = (Py_ssize_t)(stop_idx - start_idx + 1);
                out_members = calloc((size_t)slice_cap, sizeof(sds));
                out_scores = calloc((size_t)slice_cap, sizeof(double));
                if (!out_members || !out_scores) {
                    is_oom = 1;
                } else if (!reverse) {
                    zskiplist_node *node = zsl_get_element_by_rank(zset_ptr->zsl, (unsigned long)start_idx + 1);
                    for (int idx = start_idx; node && idx <= stop_idx; idx++, node = node->level[0].forward) {
                        sds member_dup = sds_dup(node->member);
                        if (!member_dup) { is_oom = 1; break; }
                        out_members[member_count] = member_dup;
                        out_scores[member_count] = node->score;
                        member_count++;
                    }
                } else {
                    zskiplist_node *node = zsl_get_element_by_rank(zset_ptr->zsl, (unsigned long)(total_len - start_idx));
                    for (int idx = start_idx; node && idx <= stop_idx; idx++, node = node->backward) {
                        sds member_dup = sds_dup(node->member);
                        if (!member_dup) { is_oom = 1; break; }
                        out_members[member_count] = member_dup;
                        out_scores[member_count] = node->score;
                        member_count++;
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
        for (Py_ssize_t idx = 0; idx < member_count; idx++) sds_free(out_members[idx]);
        free(out_members); free(out_scores);
        if (is_wrong_type) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }
    return zset_build_py_list(out_members, out_scores, member_count, with_scores);
}

PyObject *py_zrange(PyObject *self, PyObject *args, PyObject *kwargs) {
    return py_zrange_common(self, args, kwargs, 0);
}

PyObject *py_zrevrange(PyObject *self, PyObject *args, PyObject *kwargs) {
    return py_zrange_common(self, args, kwargs, 1);
}

static PyObject *py_zrank_common(PyObject *self, PyObject *args, int reverse) {
    (void)self;
    PyObject *handle, *key_obj, *member_obj;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &member_obj)) return NULL;
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }
    sds member_sds = pyobj_to_sds(member_obj);
    if (!member_sds) {
        credish_release_store(store);
        return NULL;
    }

    int member_found = 0;
    int is_wrong_type = 0;
    unsigned long rank_val = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *zset_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        zset_obj = db_lookup(database, key, key_len);
    }
    if (zset_obj) {
        if (zset_obj->type != OBJ_ZSET) {
            is_wrong_type = 1;
        } else {
            zset *zset_ptr = (zset *)zset_obj->ptr;
            double *score_ptr = dict_fetch_value_ro(zset_ptr->dict, member_sds);
            if (score_ptr) {
                unsigned long one_based_rank = zsl_get_rank(zset_ptr->zsl, *score_ptr, member_sds);
                rank_val = reverse ? (zset_ptr->zsl->length - one_based_rank) : (one_based_rank - 1);
                member_found = 1;
            }
        }
    }
    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    sds_free(member_sds);
    if (is_wrong_type) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (!member_found) Py_RETURN_NONE;
    return PyLong_FromUnsignedLong(rank_val);
}

PyObject *py_zrank(PyObject *self, PyObject *args) {
    return py_zrank_common(self, args, 0);
}

PyObject *py_zrevrank(PyObject *self, PyObject *args) {
    return py_zrank_common(self, args, 1);
}

PyObject *py_zscore(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj, *member_obj;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &member_obj)) return NULL;
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }
    sds member_sds = pyobj_to_sds(member_obj);
    if (!member_sds) {
        credish_release_store(store);
        return NULL;
    }

    int member_found = 0;
    int is_wrong_type = 0;
    double score_val = 0.0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *zset_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        zset_obj = db_lookup(database, key, key_len);
    }
    if (zset_obj) {
        if (zset_obj->type != OBJ_ZSET) {
            is_wrong_type = 1;
        } else {
            double *score_ptr = dict_fetch_value_ro(((zset *)zset_obj->ptr)->dict, member_sds);
            if (score_ptr) {
                score_val = *score_ptr;
                member_found = 1;
            }
        }
    }
    if (holding_wr)
        credish_rwlock_wrunlock(&store->lock);
    else
        credish_rwlock_rdunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    sds_free(member_sds);
    if (is_wrong_type) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (!member_found) Py_RETURN_NONE;
    return PyFloat_FromDouble(score_val);
}

PyObject *py_zrem(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj, *members_list;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &members_list)) return NULL;
    if (!PyList_Check(members_list)) { PyErr_SetString(PyExc_TypeError, "expected list"); return NULL; }
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    Py_ssize_t member_count = PyList_GET_SIZE(members_list);
    sds *members = member_count > 0 ? calloc((size_t)member_count, sizeof(sds)) : NULL;
    if (member_count > 0 && !members) {
        credish_release_store(store);
        return PyErr_NoMemory();
    }
    for (Py_ssize_t idx = 0; idx < member_count; idx++) {
        members[idx] = pyobj_to_sds(PyList_GET_ITEM(members_list, idx));
        if (!members[idx]) {
            for (Py_ssize_t prev_idx = 0; prev_idx < idx; prev_idx++) sds_free(members[prev_idx]);
            free(members);
            credish_release_store(store);
            return NULL;
        }
    }

    int removed_count = 0;
    int is_wrong_type = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *zset_obj = db_lookup_write(database, key, key_len);
    if (zset_obj) {
        if (zset_obj->type != OBJ_ZSET) {
            is_wrong_type = 1;
        } else {
            zset *zset_ptr = (zset *)zset_obj->ptr;
            for (Py_ssize_t idx = 0; idx < member_count; idx++) {
                if (zset_delete_member(zset_ptr, members[idx])) {
                    removed_count++;
                    const char *aof_argv[] = { key, members[idx] };
                    size_t aof_lens[] = { (size_t)key_len, SDS_LEN(members[idx]) };
                    aof_log(store, database->id, "ZREM", 2, aof_argv, aof_lens);
                }
            }
            if (removed_count > 0 && zset_ptr->zsl->length == 0)
                db_del(database, key, key_len, store);
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    for (Py_ssize_t idx = 0; idx < member_count; idx++) sds_free(members[idx]);
    free(members);

    if (is_wrong_type) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromLong(removed_count);
}

PyObject *py_zcard(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj;
    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    size_t zset_size = 0;
    int is_wrong_type = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *zset_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        zset_obj = db_lookup(database, key, key_len);
    }
    if (zset_obj) {
        if (zset_obj->type != OBJ_ZSET)
            is_wrong_type = 1;
        else
            zset_size = ((zset *)zset_obj->ptr)->zsl->length;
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
    return PyLong_FromSsize_t((Py_ssize_t)zset_size);
}

PyObject *py_zrangebyscore(PyObject *self, PyObject *args, PyObject *kwargs) {
    (void)self;
    static char *kwlist[] = {"handle","key","min","max","withscores",NULL};
    PyObject *handle, *key_obj, *min_obj, *max_obj;
    int with_scores = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOOO|b", kwlist,
            &handle, &key_obj, &min_obj, &max_obj, &with_scores))
        return NULL;
    double min_score, max_score;
    if (!zset_score_from_py(min_obj, &min_score) || !zset_score_from_py(max_obj, &max_score))
        return NULL;
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }

    sds *out_members = NULL;
    double *out_scores = NULL;
    Py_ssize_t member_count = 0;
    int is_wrong_type = 0;
    int is_oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_rdlock(&store->lock);
    int holding_wr = 0;
    int expired = 0;
    credishObject *zset_obj = db_lookup_ro(database, key, key_len, &expired);
    if (expired) {
        credish_rwlock_rdunlock(&store->lock);
        credish_rwlock_wrlock(&store->lock);
        holding_wr = 1;
        zset_obj = db_lookup(database, key, key_len);
    }
    if (zset_obj) {
        if (zset_obj->type != OBJ_ZSET) {
            is_wrong_type = 1;
        } else if (min_score <= max_score) {
            zskiplist *skiplist = ((zset *)zset_obj->ptr)->zsl;
            Py_ssize_t cap = (Py_ssize_t)skiplist->length;
            if (cap > 0) {
                out_members = calloc((size_t)cap, sizeof(sds));
                out_scores = calloc((size_t)cap, sizeof(double));
                if (!out_members || !out_scores) {
                    is_oom = 1;
                } else {
                    zskiplist_node *node = skiplist->header->level[0].forward;
                    while (node && node->score < min_score) node = node->level[0].forward;
                    while (node && node->score <= max_score) {
                        sds member_dup = sds_dup(node->member);
                        if (!member_dup) { is_oom = 1; break; }
                        out_members[member_count] = member_dup;
                        out_scores[member_count] = node->score;
                        member_count++;
                        node = node->level[0].forward;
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
        for (Py_ssize_t idx = 0; idx < member_count; idx++) sds_free(out_members[idx]);
        free(out_members); free(out_scores);
        if (is_wrong_type) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }
    return zset_build_py_list(out_members, out_scores, member_count, with_scores);
}

PyObject *py_zincrby(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj, *amount_obj, *member_obj;
    if (!PyArg_ParseTuple(args, "OOOO", &handle, &key_obj, &amount_obj, &member_obj)) return NULL;
    double amount;
    if (!zset_score_from_py(amount_obj, &amount)) return NULL;
    credish_store *store = credish_acquire_store(handle); if (!store) return NULL;
    char *key; int key_len;
    if (!decode_key(key_obj, &key, &key_len)) {
        credish_release_store(store);
        return NULL;
    }
    credish_db *database = credish_get_db(handle, store);
    if (!database) {
        credish_release_store(store);
        return NULL;
    }
    sds member_sds = pyobj_to_sds(member_obj);
    if (!member_sds) {
        credish_release_store(store);
        return NULL;
    }

    double new_score = 0.0;
    int is_wrong_type = 0;
    int is_oom = 0;
    int is_bad_float = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *zset_obj = db_lookup_write(database, key, key_len);
    if (!zset_obj) {
        zset_obj = obj_create_zset();
        if (zset_obj) db_set(database, key, key_len, zset_obj, store);
        else is_oom = 1;
    } else if (zset_obj->type != OBJ_ZSET) {
        is_wrong_type = 1;
    }
    if (!is_wrong_type && !is_oom) {
        zset *zset_ptr = (zset *)zset_obj->ptr;
        double *old_score_ptr = dict_fetch_value(zset_ptr->dict, member_sds);
        new_score = (old_score_ptr ? *old_score_ptr : 0.0) + amount;
        if (isnan(new_score)) {
            is_bad_float = 1;
        } else {
            int added = 0, changed = 0;
            zset_add(zset_ptr, member_sds, new_score, 0, 0, 0, 0, &added, &changed);
            char score_buf[64];
            int score_len = snprintf(score_buf, sizeof(score_buf), "%.17g", new_score);
            const char *aof_argv[] = { key, score_buf, member_sds };
            size_t aof_lens[] = { (size_t)key_len, (size_t)score_len, SDS_LEN(member_sds) };
            aof_log(store, database->id, "ZADD", 3, aof_argv, aof_lens);
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS
    credish_release_store(store);

    sds_free(member_sds);
    if (is_wrong_type) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (is_oom) return PyErr_NoMemory();
    if (is_bad_float) {
        PyErr_SetString(PyExc_ValueError, "score is not a valid float");
        return NULL;
    }
    return PyFloat_FromDouble(new_score);
}

