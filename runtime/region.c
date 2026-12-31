// `region:` blocks (§20): while one runs, objects are bump-allocated from an arena and marked
// ARENA | IMMORTAL, so they're never counted; when it ends they're all freed at once. The
// compiler makes sure nothing outside the block can still refer to them.
#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct Chunk {
    struct Chunk* next;
    size_t cap;
    size_t used;
    _Alignas(16) char data[];
} Chunk;

struct RtArena {
    RtArena* prev; // the region this one is inside
    Chunk* chunks; // the one being filled first
    // What must be taken apart at the end (strings have nothing to release and aren't kept).
    AlderObject** objects;
    size_t count;
    size_t cap;
    int64_t allocs;
};

_Thread_local RtArena* rt_arena;
_Thread_local int rt_copying_out;

enum { CHUNK_SIZE = 64 * 1024, BIG = CHUNK_SIZE / 4, MAX_SPARE = 8 };

// Kept from finished regions for the next ones (a region in a loop runs many times).
static _Thread_local Chunk* spare_chunks;
static _Thread_local int spare_count;
static _Thread_local RtArena* spare_arena;

int rt_arena_single(void) { return rt_arena && !rt_arena->prev; }

static Chunk* new_chunk(size_t cap) {
    if (cap == CHUNK_SIZE && spare_chunks) {
        Chunk* c = spare_chunks;
        spare_chunks = c->next;
        --spare_count;
        c->used = 0;
        return c;
    }
    Chunk* c = rt_malloc(sizeof(Chunk) + cap);
    c->cap = cap;
    c->used = 0;
    return c;
}

void* rt_arena_alloc(size_t size, int keep) {
    RtArena* a = rt_arena;
    size = (size + 15) & ~(size_t)15;
    Chunk* c = a->chunks;
    if (!c || c->used + size > c->cap) {
        Chunk* fresh = new_chunk(size > BIG ? size : CHUNK_SIZE);
        if (c && size > BIG) { // a big object gets a chunk of its own; keep filling the current one
            fresh->next = c->next;
            c->next = fresh;
        } else {
            fresh->next = c;
            a->chunks = fresh;
        }
        c = fresh;
    }
    void* p = c->data + c->used;
    c->used += size;
    ++a->allocs;
    if (keep) {
        if (a->count == a->cap) {
            a->cap = a->cap ? a->cap * 2 : 256;
            a->objects = rt_realloc(a->objects, a->cap * sizeof *a->objects);
        }
        a->objects[a->count++] = p;
    }
    return p;
}

void alder_region_enter(void) {
    RtArena* a = spare_arena;
    if (a) {
        spare_arena = NULL;
    } else {
        a = rt_calloc(1, sizeof *a);
    }
    a->prev = rt_arena;
    rt_arena = a;
}

void alder_region_exit(void) {
    RtArena* a = rt_arena;
    rt_arena = a->prev;
    rt_thread.arena_allocs += a->allocs;
    // What the objects hold outside the arena is released; what they hold inside it isn't
    // counted, so the order doesn't matter.
    for (size_t i = a->count; i-- > 0;) rt_free_contents(a->objects[i]);
    for (Chunk* c = a->chunks; c;) {
        Chunk* next = c->next;
        if (c->cap == CHUNK_SIZE && spare_count < MAX_SPARE) {
            c->next = spare_chunks;
            spare_chunks = c;
            ++spare_count;
        } else {
            free(c);
        }
        c = next;
    }
    if (!spare_arena) { // kept, with its list of objects, for the next region
        a->chunks = NULL;
        a->count = 0;
        a->allocs = 0;
        spare_arena = a;
    } else {
        free(a->objects);
        free(a);
    }
}

AlderObject* alder_region_rescue(AlderObject* obj) {
    if (!obj || !(obj->flags & ALDER_OBJ_ARENA)) return obj;
    return alder_deep_copy(obj); // made outside the arena
}

AlderObject* rt_share(AlderObject* obj) {
    if (rt_copying_out && obj && (obj->flags & ALDER_OBJ_ARENA) && obj->type->kind == ALDER_KIND_STRING) {
        AlderString* s = (AlderString*)obj;
        return &alder_str_new(s->data, s->len)->header;
    }
    rt_retain(obj);
    return obj;
}
