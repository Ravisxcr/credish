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

static PyObject *zset_py_member_score(sds member, double score, int withscores) {
    PyObject *m = PyBytes_FromStringAndSize(member, (Py_ssize_t)SDS_LEN(member));

    if (!m) return NULL;
    if (!withscores) return m;

    PyObject *s = PyFloat_FromDouble(score);

    if (!s) { Py_DECREF(m); return NULL; }

    PyObject *t = PyTuple_Pack(2, m, s);

    Py_DECREF(m);
    Py_DECREF(s);

    return t;
}

static int zset_score_from_py(PyObject *obj, double *out) {
    double score = PyFloat_AsDouble(obj);

    if (PyErr_Occurred()) return 0;
    if (isnan(score)) {
        PyErr_SetString(PyExc_ValueError, "score is not a valid float");
        return 0;
    }
    *out = score;

    return 1;
}

static int zset_add(zset *zs, sds member, double score, int nx, int xx,
                    int gt, int lt, int *added, int *changed) {
    double *oldp = dict_fetch_value(zs->dict, member);
    *added = 0;
    *changed = 0;

    if (oldp) {
        double old = *oldp;
        if (nx) return 0;
        if ((gt && score <= old) || (lt && score >= old)) return 0;
        if (score != old) {
            zsl_delete(zs->zsl, old, member);
            zsl_insert(zs->zsl, score, sds_dup(member));
            dict_replace(zs->dict, member, &score);
            *changed = 1;
        }
        return 1;
    }

    if (xx) return 0;
    dict_replace(zs->dict, member, &score);
    zsl_insert(zs->zsl, score, sds_dup(member));
    *added = 1;

    return 1;
}

static int zset_delete_member(zset *zs, sds member) {
    double *score = dict_fetch_value(zs->dict, member);
    if (!score) return 0;
    double old = *score;
    if (!zsl_delete(zs->zsl, old, member)) return 0;
    dict_delete(zs->dict, member);
    return 1;
}

PyObject *py_zadd(PyObject *self, PyObject *args, PyObject *kw) {
    (void)self;
    static char *kwlist[] = {"handle","key","mapping","nx","xx","gt","lt","ch",NULL};
    PyObject *handle, *key_obj, *mapping;
    int nx = 0, xx = 0, gt = 0, lt = 0, ch = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "OOO|bbbbb", kwlist,
            &handle, &key_obj, &mapping, &nx, &xx, &gt, &lt, &ch))
        return NULL;
    if (!PyDict_Check(mapping)) {
        PyErr_SetString(PyExc_TypeError, "mapping must be a dict");
        return NULL;
    }
    if ((nx && xx) || (gt && lt) || (nx && (gt || lt))) {
        PyErr_SetString(PyExc_ValueError, "invalid ZADD options");
        return NULL;
    }

    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;

    Py_ssize_t n = PyDict_Size(mapping);
    if (n == 0) return PyLong_FromLong(0);
    sds *members = calloc((size_t)n, sizeof(sds));
    double *scores = calloc((size_t)n, sizeof(double));
    if (!members || !scores) {
        free(members); free(scores);
        return PyErr_NoMemory();
    }

    PyObject *mk, *mv;
    Py_ssize_t pos = 0, count = 0;
    while (PyDict_Next(mapping, &pos, &mk, &mv)) {
        sds member = pyobj_to_sds(mk);
        double score;
        if (!member || !zset_score_from_py(mv, &score)) {
            if (member) sds_free(member);
            for (Py_ssize_t i = 0; i < count; i++) sds_free(members[i]);
            free(members); free(scores);
            return NULL;
        }
        members[count] = member;
        scores[count] = score;
        count++;
    }

    int result = 0;
    int wrongtype = 0;
    int oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup_write(db, key, keylen);
    if (!o) {
        o = obj_create_zset();
        if (o) db_set(db, key, keylen, o, store);
        else oom = 1;
    } else if (o->type != OBJ_ZSET) {
        wrongtype = 1;
    }
    if (!wrongtype && !oom) {
        zset *zs = (zset *)o->ptr;
        for (Py_ssize_t i = 0; i < count; i++) {
            int added = 0, changed = 0;
            if (zset_add(zs, members[i], scores[i], nx, xx, gt, lt, &added, &changed)) {
                if (added || changed) {
                    char scorebuf[64];
                    int scorelen = snprintf(scorebuf, sizeof(scorebuf), "%.17g", scores[i]);
                    const char *aof_argv[] = { key, scorebuf, members[i] };
                    size_t aof_lens[] = { (size_t)keylen, (size_t)scorelen, SDS_LEN(members[i]) };
                    aof_log(store, db->id, "ZADD", 3, aof_argv, aof_lens);
                }
                result += ch ? (added || changed) : added;
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    for (Py_ssize_t i = 0; i < count; i++) sds_free(members[i]);
    free(members); free(scores);

    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (oom) return PyErr_NoMemory();
    return PyLong_FromLong(result);
}

static PyObject *zset_build_py_list(sds *members, double *scores, Py_ssize_t count, int withscores) {
    PyObject *result = PyList_New(count);
    if (!result) {
        for (Py_ssize_t i = 0; i < count; i++) sds_free(members[i]);
        free(members); free(scores);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < count; i++) {
        PyObject *item = zset_py_member_score(members[i], scores[i], withscores);
        sds_free(members[i]);
        if (!item) {
            for (Py_ssize_t j = i + 1; j < count; j++) sds_free(members[j]);
            free(members); free(scores);
            Py_DECREF(result);
            return NULL;
        }
        PyList_SET_ITEM(result, i, item);
    }
    free(members); free(scores);
    return result;
}

static PyObject *py_zrange_common(PyObject *self, PyObject *args, PyObject *kw, int reverse) {
    (void)self;
    static char *kwlist[] = {"handle","key","start","stop","withscores",NULL};
    PyObject *handle, *key_obj;
    int start, stop, withscores = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "OOii|b", kwlist,
            &handle, &key_obj, &start, &stop, &withscores))
        return NULL;
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;

    sds *out_members = NULL;
    double *out_scores = NULL;
    Py_ssize_t count = 0;
    int wrongtype = 0;
    int oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_ZSET) {
            wrongtype = 1;
        } else {
            zset *zs = (zset *)o->ptr;
            long len = (long)zs->zsl->length;
            if (start < 0) start = (int)(len + start);
            if (stop < 0) stop = (int)(len + stop);
            if (start < 0) start = 0;
            if (stop >= len) stop = (int)len - 1;
            if (start <= stop && len > 0) {
                Py_ssize_t cap = (Py_ssize_t)(stop - start + 1);
                out_members = calloc((size_t)cap, sizeof(sds));
                out_scores = calloc((size_t)cap, sizeof(double));
                if (!out_members || !out_scores) {
                    oom = 1;
                } else if (!reverse) {
                    zskiplist_node *x = zsl_get_element_by_rank(zs->zsl, (unsigned long)start + 1);
                    for (int i = start; x && i <= stop; i++, x = x->level[0].forward) {
                        sds dup = sds_dup(x->member);
                        if (!dup) { oom = 1; break; }
                        out_members[count] = dup;
                        out_scores[count] = x->score;
                        count++;
                    }
                } else {
                    zskiplist_node *x = zsl_get_element_by_rank(zs->zsl, (unsigned long)(len - start));
                    for (int i = start; x && i <= stop; i++, x = x->backward) {
                        sds dup = sds_dup(x->member);
                        if (!dup) { oom = 1; break; }
                        out_members[count] = dup;
                        out_scores[count] = x->score;
                        count++;
                    }
                }
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype || oom) {
        for (Py_ssize_t i = 0; i < count; i++) sds_free(out_members[i]);
        free(out_members); free(out_scores);
        if (wrongtype) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }
    return zset_build_py_list(out_members, out_scores, count, withscores);
}

PyObject *py_zrange(PyObject *self, PyObject *args, PyObject *kw) {
    return py_zrange_common(self, args, kw, 0);
}

PyObject *py_zrevrange(PyObject *self, PyObject *args, PyObject *kw) {
    return py_zrange_common(self, args, kw, 1);
}

static PyObject *py_zrank_common(PyObject *self, PyObject *args, int reverse) {
    (void)self;
    PyObject *handle, *key_obj, *member_obj;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &member_obj)) return NULL;
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;
    sds member = pyobj_to_sds(member_obj);
    if (!member) return NULL;

    int found = 0;
    int wrongtype = 0;
    unsigned long rank_val = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_ZSET) {
            wrongtype = 1;
        } else {
            zset *zs = (zset *)o->ptr;
            double *score = dict_fetch_value(zs->dict, member);
            if (score) {
                unsigned long rank = zsl_get_rank(zs->zsl, *score, member);
                rank_val = reverse ? (zs->zsl->length - rank) : (rank - 1);
                found = 1;
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    sds_free(member);
    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (!found) Py_RETURN_NONE;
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
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;
    sds member = pyobj_to_sds(member_obj);
    if (!member) return NULL;

    int found = 0;
    int wrongtype = 0;
    double score_val = 0.0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_ZSET) {
            wrongtype = 1;
        } else {
            double *score = dict_fetch_value(((zset *)o->ptr)->dict, member);
            if (score) {
                score_val = *score;
                found = 1;
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    sds_free(member);
    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (!found) Py_RETURN_NONE;
    return PyFloat_FromDouble(score_val);
}

PyObject *py_zrem(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj, *members_list;
    if (!PyArg_ParseTuple(args, "OOO", &handle, &key_obj, &members_list)) return NULL;
    if (!PyList_Check(members_list)) { PyErr_SetString(PyExc_TypeError, "expected list"); return NULL; }
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;

    Py_ssize_t n = PyList_GET_SIZE(members_list);
    sds *members = n > 0 ? calloc((size_t)n, sizeof(sds)) : NULL;
    if (n > 0 && !members)
        return PyErr_NoMemory();
    for (Py_ssize_t i = 0; i < n; i++) {
        members[i] = pyobj_to_sds(PyList_GET_ITEM(members_list, i));
        if (!members[i]) {
            for (Py_ssize_t j = 0; j < i; j++) sds_free(members[j]);
            free(members);
            return NULL;
        }
    }

    int removed = 0;
    int wrongtype = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup_write(db, key, keylen);
    if (o) {
        if (o->type != OBJ_ZSET) {
            wrongtype = 1;
        } else {
            zset *zs = (zset *)o->ptr;
            for (Py_ssize_t i = 0; i < n; i++) {
                if (zset_delete_member(zs, members[i])) {
                    removed++;
                    const char *aof_argv[] = { key, members[i] };
                    size_t aof_lens[] = { (size_t)keylen, SDS_LEN(members[i]) };
                    aof_log(store, db->id, "ZREM", 2, aof_argv, aof_lens);
                }
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    for (Py_ssize_t i = 0; i < n; i++) sds_free(members[i]);
    free(members);

    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromLong(removed);
}

PyObject *py_zcard(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj;
    if (!PyArg_ParseTuple(args, "OO", &handle, &key_obj)) return NULL;
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;

    size_t sz = 0;
    int wrongtype = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_ZSET)
            wrongtype = 1;
        else
            sz = ((zset *)o->ptr)->zsl->length;
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    return PyLong_FromSsize_t((Py_ssize_t)sz);
}

PyObject *py_zrangebyscore(PyObject *self, PyObject *args, PyObject *kw) {
    (void)self;
    static char *kwlist[] = {"handle","key","min","max","withscores",NULL};
    PyObject *handle, *key_obj, *min_obj, *max_obj;
    int withscores = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "OOOO|b", kwlist,
            &handle, &key_obj, &min_obj, &max_obj, &withscores))
        return NULL;
    double min_score, max_score;
    if (!zset_score_from_py(min_obj, &min_score) || !zset_score_from_py(max_obj, &max_score))
        return NULL;
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;

    sds *out_members = NULL;
    double *out_scores = NULL;
    Py_ssize_t count = 0;
    int wrongtype = 0;
    int oom = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup(db, key, keylen);
    if (o) {
        if (o->type != OBJ_ZSET) {
            wrongtype = 1;
        } else if (min_score <= max_score) {
            zskiplist *zsl = ((zset *)o->ptr)->zsl;
            Py_ssize_t cap = (Py_ssize_t)zsl->length;
            if (cap > 0) {
                out_members = calloc((size_t)cap, sizeof(sds));
                out_scores = calloc((size_t)cap, sizeof(double));
                if (!out_members || !out_scores) {
                    oom = 1;
                } else {
                    zskiplist_node *x = zsl->header->level[0].forward;
                    while (x && x->score < min_score) x = x->level[0].forward;
                    while (x && x->score <= max_score) {
                        sds dup = sds_dup(x->member);
                        if (!dup) { oom = 1; break; }
                        out_members[count] = dup;
                        out_scores[count] = x->score;
                        count++;
                        x = x->level[0].forward;
                    }
                }
            }
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    if (wrongtype || oom) {
        for (Py_ssize_t i = 0; i < count; i++) sds_free(out_members[i]);
        free(out_members); free(out_scores);
        if (wrongtype) {
            PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
            return NULL;
        }
        return PyErr_NoMemory();
    }
    return zset_build_py_list(out_members, out_scores, count, withscores);
}

PyObject *py_zincrby(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *handle, *key_obj, *amount_obj, *member_obj;
    if (!PyArg_ParseTuple(args, "OOOO", &handle, &key_obj, &amount_obj, &member_obj)) return NULL;
    double amount;
    if (!zset_score_from_py(amount_obj, &amount)) return NULL;
    credish_store *store = credish_get_store(handle); if (!store) return NULL;
    char *key; int keylen;
    if (!decode_key(key_obj, &key, &keylen)) return NULL;
    credish_db *db = credish_get_db(handle, store); if (!db) return NULL;
    sds member = pyobj_to_sds(member_obj);
    if (!member) return NULL;

    double new_score = 0.0;
    int wrongtype = 0;
    int oom = 0;
    int bad_float = 0;

    Py_BEGIN_ALLOW_THREADS
    credish_rwlock_wrlock(&store->lock);
    credishObject *o = db_lookup_write(db, key, keylen);
    if (!o) {
        o = obj_create_zset();
        if (o) db_set(db, key, keylen, o, store);
        else oom = 1;
    } else if (o->type != OBJ_ZSET) {
        wrongtype = 1;
    }
    if (!wrongtype && !oom) {
        zset *zs = (zset *)o->ptr;
        double *oldp = dict_fetch_value(zs->dict, member);
        new_score = (oldp ? *oldp : 0.0) + amount;
        if (isnan(new_score)) {
            bad_float = 1;
        } else {
            int added = 0, changed = 0;
            zset_add(zs, member, new_score, 0, 0, 0, 0, &added, &changed);
            char scorebuf[64];
            int scorelen = snprintf(scorebuf, sizeof(scorebuf), "%.17g", new_score);
            const char *aof_argv[] = { key, scorebuf, member };
            size_t aof_lens[] = { (size_t)keylen, (size_t)scorelen, SDS_LEN(member) };
            aof_log(store, db->id, "ZADD", 3, aof_argv, aof_lens);
        }
    }
    credish_rwlock_wrunlock(&store->lock);
    Py_END_ALLOW_THREADS

    sds_free(member);
    if (wrongtype) {
        PyErr_SetString(PyExc_TypeError, "WRONGTYPE");
        return NULL;
    }
    if (oom) return PyErr_NoMemory();
    if (bad_float) {
        PyErr_SetString(PyExc_ValueError, "score is not a valid float");
        return NULL;
    }
    return PyFloat_FromDouble(new_score);
}

