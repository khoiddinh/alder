// Runtime helpers shared between the runtime's own files. Not part of the interface generated
// code uses (that's alder_rt.h).
#ifndef ALDER_INTERNAL_H
#define ALDER_INTERNAL_H

#include "alder_rt.h"

#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>

_Noreturn void rt_out_of_memory(void);
/// With -g: the program's frames below the panic at `at`, one "called from" line each (trace.c).
void rt_print_trace(const AlderLoc* at);
void* rt_malloc(size_t size);
void* rt_calloc(size_t count, size_t size);
void* rt_realloc(void* old, size_t size);
/// A new object of `size` bytes (header included) with a count of 1.
void* rt_alloc_object(const AlderTypeInfo* type, size_t size);
/// Count a freed object (for `--rc-stats`).
void rt_count_free(void);

// ---- regions (§20) ----
typedef struct RtArena RtArena;
/// The innermost `region:` running on this thread, or null.
extern _Thread_local RtArena* rt_arena;
/// While a deep copy takes something out of a region: strings in the arena are copied too.
extern _Thread_local int rt_copying_out;
/// `size` bytes from the current arena; `keep` if the object must be taken apart at the end.
void* rt_arena_alloc(size_t size, int keep);
/// Whether only one region is running on this thread (so an arena object belongs to it).
int rt_arena_single(void);
/// Release what an object holds and free its buffers, but not the object itself.
void rt_free_contents(AlderObject* obj);
/// A reference to `obj` for a copy: `obj` counted again, or while copying out of a region, a
/// new string in place of one in the arena.
AlderObject* rt_share(AlderObject* obj);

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

// ---- per-thread state, and the cycle collector's lists (gc.c) ----

enum { RT_GC_YOUNG = 1, RT_GC_OLD = 2 }; // a tracked object's generation, in its header's `reserved`

/// Everything the runtime keeps per thread: allocation counts, and the cycle collector's two
/// generations (circular lists through the header's gc links, each with a sentinel). The
/// current region joins it later (§20).
typedef struct RtThread {
    int64_t allocs;
    int64_t frees;
    AlderObject gc_head[3];  // [RT_GC_YOUNG], [RT_GC_OLD]; [0] unused
    int64_t gc_count[3];     // objects in each generation
    int64_t gc_since;        // tracked allocations since the last collection
    int64_t gc_young_limit;  // ... that start the next one
    int64_t gc_old_after;    // the old generation's size after the last full collection
    int gc_ready;
    int gc_paused;           // runtime code holding uncounted references (a deep copy) is running
    int gc_collecting;
    int64_t arena_allocs; // objects made in regions (never counted or freed one by one)
} RtThread;

extern _Thread_local RtThread rt_thread;

// ---- Object memory (pool.c) ----

enum { RT_POOL_MAX = 512, RT_POOL_CLASSES = RT_POOL_MAX / 16 + 1, RT_POOL_LIST_LIMIT = 4096 };
#define RT_POOL_CHUNK ((size_t)256 << 10)

typedef struct PoolBlock {
    struct PoolBlock* next;
} PoolBlock;

typedef struct RtPool {
    PoolBlock* free[RT_POOL_CLASSES]; // by class: size / 16, rounded up
    int64_t len[RT_POOL_CLASSES];
    PoolBlock* spare[RT_POOL_CLASSES]; // a full list, taken when `free` runs out
    int64_t spare_len[RT_POOL_CLASSES];
} RtPool;

extern _Thread_local RtPool rt_pool;
extern char* rt_pool_base;
extern char* rt_pool_end;
void* rt_pool_refill(size_t c);
void rt_pool_spill(size_t c);
void rt_pool_thread_exit(void);
void* rt_obj_realloc(void* old, size_t size);

static inline int rt_pool_owns(const void* p) {
    return (const char*)p >= rt_pool_base && (const char*)p < rt_pool_end;
}

static inline size_t rt_pool_class(const void* p) {
    const char* chunk = rt_pool_base + (((const char*)p - rt_pool_base) & ~(RT_POOL_CHUNK - 1));
    return *(const size_t*)chunk;
}

/// Memory for an object of `size` bytes (not zeroed).
static inline void* rt_obj_alloc(size_t size) {
    size_t c = (size + 15) / 16;
    if (__builtin_expect(c < RT_POOL_CLASSES, 1)) {
        RtPool* pool = &rt_pool;
        PoolBlock* b = pool->free[c];
        if (__builtin_expect(b != NULL, 1)) {
            pool->free[c] = b->next;
            --pool->len[c];
            return b;
        }
        if ((b = rt_pool_refill(c))) return b;
    }
    void* p = malloc(size ? size : 1);
    if (!p) rt_out_of_memory();
    return p;
}

static inline void rt_obj_free(void* p) {
    if (!rt_pool_owns(p)) {
        free(p);
        return;
    }
    size_t c = rt_pool_class(p);
    RtPool* pool = &rt_pool;
    PoolBlock* b = p;
    b->next = pool->free[c];
    pool->free[c] = b;
    if (__builtin_expect(++pool->len[c] >= RT_POOL_LIST_LIMIT, 0)) rt_pool_spill(c);
}

// Tracked allocations between collections of the young generation: RT_GC_YOUNG_MIN, doubling
// after each collection that finds nothing (up to RT_GC_YOUNG_MAX), so a program that makes no
// cycles (trees, linked lists) is rarely scanned.
enum { RT_GC_YOUNG_MIN = 10000, RT_GC_YOUNG_MAX = 1 << 18 };

void rt_gc_init(RtThread* t);
/// Collect the young generation, and the old one too if it has doubled.
void rt_gc_collect_auto(RtThread* t);

/// Before allocating an object of a tracked type (so no half-made object is seen).
static inline void rt_gc_before_alloc(RtThread* t) {
    if (++t->gc_since >= t->gc_young_limit && !t->gc_paused && !t->gc_collecting) rt_gc_collect_auto(t);
}

static inline void rt_gc_link(RtThread* t, AlderObject* obj, int gen) {
    AlderObject* head = &t->gc_head[gen];
    AlderObject* last = head->gc_prev;
    obj->gc_prev = last;
    obj->gc_next = head;
    last->gc_next = obj;
    head->gc_prev = obj;
    obj->reserved = (uint32_t)gen;
    ++t->gc_count[gen];
}

static inline void rt_gc_track(RtThread* t, AlderObject* obj) {
    if (!t->gc_ready) rt_gc_init(t);
    rt_gc_link(t, obj, RT_GC_YOUNG);
}

static inline void rt_gc_untrack(RtThread* t, AlderObject* obj) {
    obj->gc_prev->gc_next = obj->gc_next;
    obj->gc_next->gc_prev = obj->gc_prev;
    obj->gc_prev = obj->gc_next = NULL;
    --t->gc_count[obj->reserved];
}

/// Around runtime code that allocates while an object holds references it hasn't counted yet.
static inline void rt_gc_pause(void) { ++rt_thread.gc_paused; }
static inline void rt_gc_resume(void) { --rt_thread.gc_paused; }

// ---- what objects refer to (gc.c), and threads (thread.c) ----

typedef void (*RtVisit)(AlderObject* child, void* ctx);
/// Call `visit` on each reference a class instance, list, map (values) or set holds.
void rt_visit_refs(AlderObject* obj, RtVisit visit, void* ctx);

struct AlderThread {
    AlderObject header; // shared from the start
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int32_t done;       // set (atomically) once `result` (or `error`) is there
    int32_t joined;     // whether `join()` was called: an error nobody joined is a bug
    AlderObject* error; // what the function raised, if it did (then `result` is empty)
    char result[];      // header.type->elem_size bytes
};

struct AlderChannel {
    AlderObject header;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    char* buf; // a ring of `cap` values
    int64_t len, cap, head;
    int32_t closed;
};

void rt_thread_free_contents(AlderThread* t);
/// In the runtime's functions on lists and maps: lock `obj` if it's shared (for writing if
/// the function changes it, else as the statement does).
void rt_lock_shared(AlderObject* obj, int writes);
/// A shared object whose count reached zero: freed once no other thread can still be reading it.
void rt_retire(AlderObject* obj);
static inline void rt_lock_if_shared(AlderObject* obj, int writes) {
    if (obj && (obj->flags & (ALDER_OBJ_SHARED | ALDER_OBJ_FROZEN)) == ALDER_OBJ_SHARED) rt_lock_shared(obj, writes);
}
void rt_channel_free_contents(AlderChannel* ch);
/// Allocations and frees counted by threads that have ended.
void rt_thread_totals(int64_t* allocs, int64_t* frees);

// ---- maps and sets (map.c) ----

/// Call `visit` on each reference a map's values hold (keys are never tracked).
void rt_map_visit_refs(AlderMap* m, void (*visit)(AlderObject* child, void* ctx), void* ctx);
/// The same for its keys (strings are the only counted keys).
void rt_map_visit_keys(AlderMap* m, void (*visit)(AlderObject* child, void* ctx), void* ctx);
/// Release everything in the map and leave it empty.
void rt_map_clear(AlderMap* m);

void rt_map_free_contents(AlderMap* m);
AlderObject* rt_map_deep_copy(AlderMap* m, CopyMemo* memo, int nested);
int rt_map_deeply_unique(const AlderMap* m);
void rt_map_freeze(AlderMap* m);

// ---- class instances (object.c) ----

void rt_object_free_fields(AlderObject* obj);
/// Runs the object's `__del__` chain, once (before it's freed, or before a cycle is broken).
void rt_object_drop(AlderObject* obj);
AlderObject* rt_object_deep_copy(AlderObject* obj, CopyMemo* memo);
int rt_object_deeply_unique(const AlderObject* obj);
void rt_object_freeze(AlderObject* obj);

// ---- formatting ----

_Noreturn void rt_panic_buf(AlderBuf* buf, const AlderLoc* loc);

#endif
