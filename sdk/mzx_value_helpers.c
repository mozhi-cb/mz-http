/*
 * mzx_value_helpers.c — value constructors required by mzx_abi.h.
 *
 * Every value is allocated with calloc/malloc and released by the single
 * recursive mz_value_free below. The runtime never frees module memory and
 * these helpers never free runtime memory: the ownership boundary in
 * mzx_abi.h is preserved exactly.
 */
#include "mzx_abi.h"

#include <stdlib.h>
#include <string.h>

static mz_value* vnew(mz_type t) {
    mz_value* v = (mz_value*)calloc(1, sizeof(mz_value));
    if (v) v->type = t;
    return v;
}

static char* vdup(const char* s, size_t len) {
    char* copy = (char*)malloc(len + 1);
    if (!copy) return NULL;
    if (len) memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}

void mz_value_free(mz_value* v) {
    if (!v) return;
    switch (v->type) {
        case MZ_VALUE_STRING:
            free((void*)v->as.s.ptr);
            break;
        case MZ_VALUE_ERROR:
            free((void*)v->as.e.message);
            break;
        case MZ_VALUE_ARRAY:
            for (size_t i = 0; i < v->as.a.count; i++) mz_value_free(v->as.a.items[i]);
            free(v->as.a.items);
            break;
        case MZ_VALUE_MAP:
            for (size_t i = 0; i < v->as.m.count; i++) {
                free((void*)v->as.m.keys[i]);
                mz_value_free(v->as.m.values[i]);
            }
            free((void*)v->as.m.keys);
            free((void*)v->as.m.values);
            break;
        default:
            break;
    }
    free(v);
}

mz_value* mz_value_null_new(void) { return vnew(MZ_VALUE_NULL); }

mz_value* mz_value_int_new(long long v) {
    mz_value* out = vnew(MZ_VALUE_INT);
    if (out) out->as.i = v;
    return out;
}

mz_value* mz_value_float_new(double v) {
    mz_value* out = vnew(MZ_VALUE_FLOAT);
    if (out) out->as.f = v;
    return out;
}

mz_value* mz_value_string_len_new(const char* s, size_t len) {
    if (!s) return NULL;
    mz_value* out = vnew(MZ_VALUE_STRING);
    if (!out) return NULL;
    char* copy = vdup(s, len);
    if (!copy) { free(out); return NULL; }
    out->as.s.ptr = copy;
    out->as.s.len = len;
    return out;
}

mz_value* mz_value_string_new(const char* s) {
    return s ? mz_value_string_len_new(s, strlen(s)) : NULL;
}

mz_value* mz_value_bool_new(int v) {
    mz_value* out = vnew(MZ_VALUE_BOOL);
    if (out) out->as.b = v ? 1 : 0;
    return out;
}

mz_value* mz_value_error_new(const char* message) {
    if (!message) return NULL;
    mz_value* out = vnew(MZ_VALUE_ERROR);
    if (!out) return NULL;
    out->as.e.message = vdup(message, strlen(message));
    if (!out->as.e.message) { free(out); return NULL; }
    return out;
}

mz_value* mz_value_array_new(size_t reserved) {
    mz_value* out = vnew(MZ_VALUE_ARRAY);
    if (!out) return NULL;
    if (reserved) {
        out->as.a.items = (mz_value**)calloc(reserved, sizeof(mz_value*));
        if (!out->as.a.items) { free(out); return NULL; }
    }
    return out;
}

int mz_value_array_push(mz_value* arr, mz_value* item) {
    if (!arr || arr->type != MZ_VALUE_ARRAY || !item) {
        mz_value_free(item);
        return 0;
    }
    mz_value** grown = (mz_value**)realloc(
        (void*)arr->as.a.items, (arr->as.a.count + 1) * sizeof(mz_value*));
    if (!grown) { mz_value_free(item); return 0; }
    arr->as.a.items = grown;
    arr->as.a.items[arr->as.a.count++] = item;
    return 1;
}

mz_value* mz_value_map_new(size_t reserved) {
    mz_value* out = vnew(MZ_VALUE_MAP);
    if (!out) return NULL;
    if (reserved) {
        out->as.m.keys = (const char**)calloc(reserved, sizeof(char*));
        out->as.m.values = (mz_value**)calloc(reserved, sizeof(mz_value*));
        if (!out->as.m.keys || !out->as.m.values) {
            free((void*)out->as.m.keys);
            free((void*)out->as.m.values);
            free(out);
            return NULL;
        }
    }
    return out;
}

int mz_value_map_set(mz_value* map, const char* key, mz_value* v) {
    if (!map || map->type != MZ_VALUE_MAP || !key || !v) {
        mz_value_free(v);
        return 0;
    }
    /* Assigning an existing key keeps its position and replaces the value,
     * matching Mozhi's map assignment semantics. */
    for (size_t i = 0; i < map->as.m.count; i++) {
        if (strcmp(map->as.m.keys[i], key) == 0) {
            mz_value_free(map->as.m.values[i]);
            map->as.m.values[i] = v;
            return 1;
        }
    }
    char** keys = (char**)realloc((void*)map->as.m.keys,
                                  (map->as.m.count + 1) * sizeof(char*));
    if (!keys) { mz_value_free(v); return 0; }
    map->as.m.keys = (const char**)keys;
    keys[map->as.m.count] = vdup(key, strlen(key));
    if (!keys[map->as.m.count]) { mz_value_free(v); return 0; }
    mz_value** vals = (mz_value**)realloc((void*)map->as.m.values,
                                          (map->as.m.count + 1) * sizeof(mz_value*));
    if (!vals) { mz_value_free(v); return 0; }
    map->as.m.values = vals;
    map->as.m.values[map->as.m.count] = v;
    map->as.m.count++;
    return 1;
}
