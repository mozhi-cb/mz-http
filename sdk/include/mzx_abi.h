/*
 * mzx_abi.h — MZX Library Module ABI, version 1.
 *
 * Vendored SDK header. The declarations below are the published Mozhi MZX
 * ABI contract (distributed with the Mozhi SDK as sdk/include/mzx_abi.h and
 * required inside every module package); they are reproduced verbatim so a
 * module built here binds against any conforming runtime. Do not edit the
 * layout: a module reports MZX_ABI_VERSION in mz_module_desc.abi and the
 * loader refuses mismatches with PKG013.
 *
 * REQUIRED exported symbols (C linkage):
 *   const mz_module_desc* mz_module_init(void);
 *       Called exactly once per process when the module is first imported.
 *       Returns a static descriptor describing the module and its exports.
 *   void mz_value_free(mz_value* v);
 *       Frees a value tree that the module allocated (its own return
 *       values) using the module's own allocator. The runtime calls this
 *       after converting a returned value into Mozhi objects.
 *
 * OPTIONAL exported symbol:
 *   void mz_module_shutdown(void);
 *       Called once at process exit (after main() has finished) if present.
 *
 * Ownership contract (violation = crash, enforced only by discipline):
 *   - Arguments: the runtime owns the entire mz_value argument tree.
 *     The module must NOT free argument values and must NOT retain any
 *     pointer into them after its export function returns.
 *   - Return value: the module owns it. Build it with your own allocator
 *     (malloc), return it, and the runtime will deep-copy it into Mozhi
 *     objects and hand it back to your mz_value_free.
 *     After the runtime calls mz_value_free, the module must not access it.
 *   - Strings are UTF-8 byte arrays; the length excludes the NUL and the
 *     buffer must be NUL-terminated (Mozhi strings are C strings).
 *     Embedded NUL bytes are rejected by the runtime in returned strings.
 *
 * Error convention: an export returns a value of type MZ_VALUE_ERROR to
 * signal failure; the runtime propagates it as a Mozhi error object with
 * the given message. mz_http never returns MZ_VALUE_ERROR for a recoverable
 * failure: it returns the documented {ok:false, error} result map instead.
 *
 * Security note: a module executes native machine code with the full
 * privileges of the mozhi process. Only import containers from sources
 * you trust; the runtime verifies container checksums and ABI/platform
 * compatibility but cannot sandbox native code.
 */
#ifndef MZX_ABI_H
#define MZX_ABI_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MZX_ABI_VERSION is FROZEN at 1: it is the contract value that v1
 * modules report in mz_module_desc.abi and that v1-only runtimes
 * accept. Modules implementing the v2 host API declare
 * MZX_ABI_LATEST (2) instead; see mz_module_init2 below.
 *
 * Compatibility matrix:
 *   v1 module + v1 runtime: unchanged.
 *   v1 module + v2 runtime: unchanged (loader falls back to v1 init).
 *   v2 module + v2 runtime: callbacks available (desc->abi == 2).
 *   v2 module + v1 runtime: PKG013 "update Mozhi" (clear, actionable). */
#define MZX_ABI_VERSION 1
#define MZX_ABI_LATEST  2

/* Value types mirrored from the Mozhi interpreter (v1 surface). */
typedef enum {
    MZ_VALUE_NULL = 0,
    MZ_VALUE_INT,       /* as.i                                        */
    MZ_VALUE_FLOAT,     /* as.f                                        */
    MZ_VALUE_STRING,    /* as.s.ptr (NUL-terminated), as.s.len         */
    MZ_VALUE_BOOL,      /* as.b (0 or 1)                               */
    MZ_VALUE_ARRAY,     /* as.a.items[0..count)                        */
    MZ_VALUE_MAP,       /* as.m.keys/values[0..count), insertion order  */
    MZ_VALUE_ERROR,     /* as.e.message                                */
    /* v2 only: a Mozhi function converted to a host callback handle.
     * The runtime never sends this to an ABI-1 binding. Payload is the
     * 64-bit handle in as.i (no mz_value layout change). */
    MZ_VALUE_CALLBACK = 8
} mz_type;

/* Optional export: unsigned mz_module_capabilities(void). Informational
 * bitmask recorded by the loader and shown by `mz pkg inspect`. */
#define MZX_CAP_CALLBACKS 0x1u

typedef struct mz_value mz_value;

struct mz_value {
    mz_type type;
    union {
        long long i;
        double f;
        int b;
        struct { const char* ptr; size_t len; } s;
        struct { mz_value** items; size_t count; } a;
        struct { const char** keys; mz_value** values; size_t count; } m;
        struct { const char* message; } e;
    } as;
};

/* One exported function. arity is the minimum required argument count;
 * pass -1 when any number of arguments is acceptable. The runtime passes
 * evaluated arguments as an mz_value array root (type MZ_VALUE_ARRAY). */
typedef struct {
    const char* name;
    int arity;
    mz_value* (*fn)(const mz_value* args, size_t argc);
} mz_export;

typedef struct {
    const char* name;      /* container identity: must equal the
                           * container metadata name (the [package]
                           * name, [A-Za-z0-9_-], <= 128 chars)       */
    const char* version;   /* module version string, <= 64 chars          */
    int abi;               /* 1 = v1 contract (MZX_ABI_VERSION);
                           * 2 = v2 host API (MZX_ABI_LATEST).
                           * Newer values are rejected with PKG013.    */
    size_t export_count;
    const mz_export* exports;
} mz_module_desc;

/* -------------------------------------------------------------- */
/* ABI v2: dynamic Mozhi callbacks                                 */
/* -------------------------------------------------------------- */

/* Host API passed to mz_module_init2. Function pointers only, appended
 * in minor versions, never removed or reordered: modules check
 * host->version (and host->size when using trailing fields) before use.
 *
 * Ownership (explicit):
 *   - Values built with host->value_* are HOST memory; free them with
 *     host->value_free, never with the module's mz_value_free.
 *   - callback_invoke takes ownership of args and ctx no matter how it
 *     returns; the return value is host memory (free with value_free).
 *   - Module-allocated v1 trees keep using the module's mz_value_free. */
typedef struct mz_host_api mz_host_api;
struct mz_host_api {
    unsigned version;   /* MZX_ABI_LATEST the host implements (2)      */
    size_t   size;      /* sizeof(mz_host_api) at host compile time    */
    /* host-allocated value construction */
    mz_value* (*value_new)(mz_type type);
    mz_value* (*value_int_new)(long long v);
    mz_value* (*value_float_new)(double v);
    mz_value* (*value_string_new)(const char* s);            /* copies   */
    mz_value* (*value_string_len_new)(const char* s, size_t len);
    mz_value* (*value_bool_new)(int v);
    mz_value* (*value_error_new)(const char* message);       /* copies   */
    mz_value* (*value_array_new)(size_t reserved);
    int       (*value_array_push)(mz_value* arr, mz_value* item);
    mz_value* (*value_map_new)(size_t reserved);
    int       (*value_map_set)(mz_value* map, const char* key, mz_value* v);
    void      (*value_free)(mz_value* v);
    /* Invoke a registered Mozhi callback (serialized against all other
     * Mozhi evaluation by the runtime). args: host-allocated
     * MZ_VALUE_ARRAY — ownership moves to the host. ctx: host-allocated
     * request context value or NULL — ownership moves to the host.
     * Returns a host-allocated value: the handler's return converted,
     * or MZ_VALUE_ERROR when the handler failed. NULL means host-side
     * misuse (unknown/released handle, allocation failure) with errbuf
     * set. */
    mz_value* (*callback_invoke)(unsigned long long handle,
                                 mz_value* args, mz_value* ctx,
                                 char* errbuf, size_t errlen);
    int       (*callback_release)(unsigned long long handle); /* 1 = ok */
    /* Request scopes: bracket per-request callback activity.
     * request_begin returns a nonzero id (0 = failure); request_end
     * closes the scope. Nested begin/end is allowed (ids stack). */
    unsigned long long (*request_begin)(const char* source);
    void               (*request_end)(unsigned long long request_id);
};

/* Required module-side symbols (implemented by the module, resolved by
 * the loader with dlsym). Declared here so the compiler enforces the
 * exact signatures in module sources. */
const mz_module_desc* mz_module_init(void);   /* required            */
void mz_value_free(mz_value* v);              /* required            */
void mz_module_shutdown(void);                /* optional            */

/* ABI v2 (optional, preferred by the loader when present): receives the
 * host API and returns the descriptor. Store `host`; return a desc with
 * abi = MZX_ABI_LATEST to bind as ABI 2 (callbacks enabled), or
 * abi = MZX_ABI_VERSION to downgrade to the plain v1 binding. */
const mz_module_desc* mz_module_init2(const mz_host_api* host);

/* ABI v2 (optional): capability bitmask, e.g. MZX_CAP_CALLBACKS. */
unsigned mz_module_capabilities(void);

/* Convenience constructors for C module authors (each returns a value
 * allocated with malloc; free the tree with mz_value_free). */
mz_value* mz_value_null_new(void);
mz_value* mz_value_int_new(long long v);
mz_value* mz_value_float_new(double v);
mz_value* mz_value_string_new(const char* s);      /* copies s          */
mz_value* mz_value_string_len_new(const char* s, size_t len);
mz_value* mz_value_bool_new(int v);
mz_value* mz_value_error_new(const char* message); /* copies message    */
mz_value* mz_value_array_new(size_t reserved);
int      mz_value_array_push(mz_value* arr, mz_value* item); /* takes ownership */
mz_value* mz_value_map_new(size_t reserved);
int      mz_value_map_set(mz_value* map, const char* key, mz_value* v); /* takes ownership */

#ifdef __cplusplus
}
#endif

#endif /* MZX_ABI_H */
