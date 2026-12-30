// Runtime helpers shared between the runtime's own files. Not part of the interface generated
// code uses (that's alder_rt.h).
#ifndef ALDER_INTERNAL_H
#define ALDER_INTERNAL_H

#include "alder_rt.h"

#include <stddef.h>

_Noreturn void rt_out_of_memory(void);
void* rt_malloc(size_t size);
void* rt_calloc(size_t count, size_t size);
void* rt_realloc(void* old, size_t size);
/// A new object of `size` bytes (header included) with a count of 1.
void* rt_alloc_object(const AlderTypeInfo* type, size_t size);
/// Count a freed object (for `--rc-stats`).
void rt_count_free(void);

enum { RT_SLOW_FLAGS = ALDER_OBJ_SHARED | ALDER_OBJ_IMMORTAL };

// A null reference is `none` (an optional, §11): counting, copying and freezing skip it.
static inline void rt_retain(AlderObject* obj) {
    if (!obj) return;
    if (obj->flags & RT_SLOW_FLAGS)
        alder_retain_slow(obj);
    else
        ++obj->rc;
}

static inline void rt_release(AlderObject* obj) {
    if (!obj) return;
    if (obj->flags & RT_SLOW_FLAGS)
        alder_release_slow(obj);
    else if (--obj->rc == 0)
        alder_free(obj);
}

/// Whether values of this element type hold something a deep copy or freeze must visit (a
/// list, map or set; strings are immutable and shared).
static inline int rt_holds_modifiable(const AlderTypeInfo* elem) { return elem && elem->kind != ALDER_KIND_STRING; }

static inline int rt_is_object(const AlderObject* obj) { return obj->type->kind == ALDER_KIND_CLASS; }

/// How many references a value of element type `elem` holds (a list element or map value).
static inline int64_t rt_ref_count(const AlderTypeInfo* elem) {
    if (!elem) return 0;
    return elem->kind == ALDER_KIND_STRUCT ? ((const AlderClassInfo*)elem)->ref_count : 1;
}

/// Where its `k`th reference is, in the value at `value`.
static inline AlderObject** rt_ref_at(const AlderTypeInfo* elem, const void* value, int64_t k) {
    int64_t offset = elem->kind == ALDER_KIND_STRUCT ? ((const AlderClassInfo*)elem)->ref_offsets[k] : 0;
    return (AlderObject**)((char*)value + offset);
}

// ---- deep copy, uniqueness and freezing, for every kind of object ----

typedef struct CopyMemo CopyMemo;
AlderObject* rt_deep_copy(AlderObject* obj, CopyMemo* memo, int nested);
void rt_memo_put(CopyMemo* memo, AlderObject* key, AlderObject* value);
int rt_deeply_unique(const AlderObject* obj);
void rt_freeze(AlderObject* obj);

// ---- maps and sets (map.c) ----

void rt_map_free_contents(AlderMap* m);
AlderObject* rt_map_deep_copy(AlderMap* m, CopyMemo* memo, int nested);
int rt_map_deeply_unique(const AlderMap* m);
void rt_map_freeze(AlderMap* m);

// ---- class instances (object.c) ----

void rt_object_free_fields(AlderObject* obj);
AlderObject* rt_object_deep_copy(AlderObject* obj, CopyMemo* memo);
int rt_object_deeply_unique(const AlderObject* obj);
void rt_object_freeze(AlderObject* obj);

// ---- formatting ----

_Noreturn void rt_panic_buf(AlderBuf* buf, const AlderLoc* loc);

#endif
