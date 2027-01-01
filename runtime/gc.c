// The cycle collector (§15): frees objects that only refer to each other.
//
// Reference counting frees everything else the moment it's no longer used. The compiler works
// out which types can be part of a cycle (a class with a field leading back to the class, a
// list of such objects, ...) and marks their type info ALDER_TYPE_GC; only objects of those
// types are tracked, in a per-thread list threaded through the header's gc links. A tracked
// object's `gc_next` is never null, so it doubles as the "tracked" mark.
//
// A collection is CPython's trial deletion:
//  1. Copy each tracked object's count (into `gc_prev`, which is relinked afterwards).
//  2. Subtract every reference one tracked object holds to another. What's left counts the
//     references from outside: variables, untracked objects, the stack.
//  3. Objects with references left, and everything they reach, are alive.
//  4. The rest is garbage. Each is held (so none is freed early), emptied (releasing what it
//     holds, which frees what only it reached), then released, which frees it.
//
// There are two generations. New objects are young; those still alive at a collection become
// old. Every so many tracked allocations (see RT_GC_YOUNG_MIN) the young generation is collected, treating
// references from old objects as outside ones; the old generation too only once it has doubled
// since the last full collection. So long-lived objects (a big tree built at startup) aren't
// scanned over and over, and the work stays proportional to allocation. `gc_collect()` and
// `--rc-stats` collect both. Nothing runs user code during a collection: Alder has no finalizers.
#include "internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

void rt_gc_init(RtThread* t) {
    for (int gen = RT_GC_YOUNG; gen <= RT_GC_OLD; ++gen)
        t->gc_head[gen].gc_next = t->gc_head[gen].gc_prev = &t->gc_head[gen];
    t->gc_young_limit = RT_GC_YOUNG_MIN;
    t->gc_ready = 1;
}

// ---- what an object refers to ----

typedef RtVisit RefVisit;

void rt_visit_refs(AlderObject* obj, RefVisit visit, void* ctx) {
    const AlderTypeInfo* type = obj->type;
    if (type->kind == ALDER_KIND_CLASS) {
        const AlderClassInfo* info = (const AlderClassInfo*)type;
        for (int64_t i = 0; i < info->ref_count; ++i) {
            AlderObject* child = *(AlderObject**)((char*)obj + info->ref_offsets[i]);
            if (child) visit(child, ctx);
        }
    } else if (type->kind == ALDER_KIND_LIST) {
        const AlderList* list = (const AlderList*)obj;
        int64_t refs = rt_ref_count(type->elem);
        for (int64_t i = 0; i < list->len; ++i)
            for (int64_t k = 0; k < refs; ++k) {
                AlderObject* child = *rt_ref_at(type->elem, (char*)list->data + i * type->elem_size, k);
                if (child) visit(child, ctx);
            }
    } else if (type->kind == ALDER_KIND_MAP || type->kind == ALDER_KIND_SET) {
        rt_map_visit_refs((AlderMap*)obj, visit, ctx);
    }
}

/// Release everything `obj` refers to and leave it empty (it's garbage, about to be freed).
static void clear_refs(AlderObject* obj) {
    const AlderTypeInfo* type = obj->type;
    if (type->kind == ALDER_KIND_CLASS) {
        const AlderClassInfo* info = (const AlderClassInfo*)type;
        for (int64_t i = 0; i < info->ref_count; ++i) {
            AlderObject** slot = (AlderObject**)((char*)obj + info->ref_offsets[i]);
            AlderObject* child = *slot;
            *slot = NULL;
            rt_release(child);
        }
    } else if (type->kind == ALDER_KIND_LIST) {
        AlderList* list = (AlderList*)obj;
        int64_t len = list->len, refs = rt_ref_count(type->elem);
        list->len = 0;
        for (int64_t i = 0; i < len; ++i)
            for (int64_t k = 0; k < refs; ++k)
                rt_release(*rt_ref_at(type->elem, (char*)list->data + i * type->elem_size, k));
    } else if (type->kind == ALDER_KIND_MAP || type->kind == ALDER_KIND_SET) {
        rt_map_clear((AlderMap*)obj);
    }
}

// ---- a collection ----

typedef struct Stack {
    AlderObject** items;
    size_t len, cap;
} Stack;

static void push(Stack* s, AlderObject* obj) {
    if (s->len == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->items = rt_realloc(s->items, s->cap * sizeof *s->items);
    }
    s->items[s->len++] = obj;
}

// During a collection `gc_prev` holds the object's count of outside references, or REACHABLE.
// The objects being collected are those tracked in generation `gen`.
enum { REACHABLE = -1 };
static int64_t outside(const AlderObject* obj) { return (int64_t)(intptr_t)obj->gc_prev; }
static void set_outside(AlderObject* obj, int64_t n) { obj->gc_prev = (AlderObject*)(intptr_t)n; }

typedef struct Pass {
    uint32_t gen;
    Stack stack;
} Pass;

static int in_pass(const AlderObject* obj, const Pass* pass) { return obj->gc_next && obj->reserved == pass->gen; }

static void subtract(AlderObject* child, void* ctx) {
    if (in_pass(child, ctx)) set_outside(child, outside(child) - 1);
}

static void mark(AlderObject* child, void* ctx) {
    Pass* pass = ctx;
    if (!in_pass(child, pass) || outside(child) == REACHABLE) return;
    set_outside(child, REACHABLE);
    push(&pass->stack, child);
}

/// Move every object of generation `from` to the end of generation `to`.
static void merge(RtThread* t, int from, int to) {
    AlderObject* src = &t->gc_head[from];
    if (src->gc_next == src) return;
    for (AlderObject* o = src->gc_next; o != src; o = o->gc_next) o->reserved = (uint32_t)to;
    AlderObject* dst = &t->gc_head[to];
    AlderObject* first = src->gc_next;
    AlderObject* last = src->gc_prev;
    first->gc_prev = dst->gc_prev;
    dst->gc_prev->gc_next = first;
    last->gc_next = dst;
    dst->gc_prev = last;
    src->gc_next = src->gc_prev = src;
    t->gc_count[to] += t->gc_count[from];
    t->gc_count[from] = 0;
}

/// Free the garbage cycles among the objects of generation `gen`. Returns how many objects.
static int64_t collect(RtThread* t, int gen) {
    AlderObject* head = &t->gc_head[gen];
    Pass pass = {(uint32_t)gen, {NULL, 0, 0}};

    for (AlderObject* o = head->gc_next; o != head; o = o->gc_next) set_outside(o, o->rc);
    for (AlderObject* o = head->gc_next; o != head; o = o->gc_next) rt_visit_refs(o, subtract, &pass);
    for (AlderObject* o = head->gc_next; o != head; o = o->gc_next) {
        if (outside(o) <= 0) continue; // garbage unless something alive reaches it
        set_outside(o, REACHABLE);
        push(&pass.stack, o);
        while (pass.stack.len) rt_visit_refs(pass.stack.items[--pass.stack.len], mark, &pass);
    }

    // What's left with no outside references is garbage. Put the list back together first.
    Stack garbage = {NULL, 0, 0};
    AlderObject* prev = head;
    for (AlderObject* o = head->gc_next; o != head; o = o->gc_next) {
        if (outside(o) != REACHABLE) push(&garbage, o);
        o->gc_prev = prev;
        prev = o;
    }
    head->gc_prev = prev;

    for (size_t i = 0; i < garbage.len; ++i) {
        rt_gc_untrack(t, garbage.items[i]);
        ++garbage.items[i]->rc; // held, so emptying one can't free another
    }
    // Every `__del__` first, while the cycles are still whole (one may look at another). None
    // may keep a part of the garbage alive: its counts must come out as they went in.
    int dropped = 0;
    for (size_t i = 0; i < garbage.len; ++i) {
        AlderObject* o = garbage.items[i];
        if (o->type->kind != ALDER_KIND_CLASS || !((const AlderClassInfo*)o->type)->drop) continue;
        if (!dropped) {
            rt_gc_pause(); // `__del__` may allocate: no collection inside this one
            for (size_t k = 0; k < garbage.len; ++k)
                garbage.items[k]->gc_prev = (AlderObject*)(intptr_t)garbage.items[k]->rc;
            dropped = 1;
        }
        rt_object_drop(o);
    }
    if (dropped) {
        rt_gc_resume();
        for (size_t k = 0; k < garbage.len; ++k) {
            if (garbage.items[k]->rc != (int64_t)(intptr_t)garbage.items[k]->gc_prev) {
                char msg[256];
                int n = snprintf(msg, sizeof msg,
                                 "a `__del__` kept a `%s` alive while its cycle was being freed (it stored it where "
                                 "it's still used)",
                                 garbage.items[k]->type->name);
                alder_panic(msg, n, NULL);
            } else {
                garbage.items[k]->gc_prev = NULL;
            }
        }
    }
    for (size_t i = 0; i < garbage.len; ++i) clear_refs(garbage.items[i]);
    for (size_t i = 0; i < garbage.len; ++i) rt_release(garbage.items[i]); // now only this count is left

    int64_t found = (int64_t)garbage.len;
    free(pass.stack.items);
    free(garbage.items);
    return found;
}

static int64_t collect_full(RtThread* t) {
    merge(t, RT_GC_YOUNG, RT_GC_OLD);
    int64_t found = collect(t, RT_GC_OLD);
    t->gc_old_after = t->gc_count[RT_GC_OLD];
    return found;
}

void rt_gc_collect_auto(RtThread* t) {
    t->gc_since = 0;
    if (!t->gc_ready) return;
    t->gc_collecting = 1;
    int64_t found = collect(t, RT_GC_YOUNG);
    merge(t, RT_GC_YOUNG, RT_GC_OLD); // the survivors are old now
    int64_t limit = t->gc_old_after > RT_GC_YOUNG_MIN ? 2 * t->gc_old_after : 2 * RT_GC_YOUNG_MIN;
    if (t->gc_count[RT_GC_OLD] > limit) found += collect_full(t);
    if (found)
        t->gc_young_limit = RT_GC_YOUNG_MIN;
    else if (t->gc_young_limit < RT_GC_YOUNG_MAX)
        t->gc_young_limit *= 2;
    t->gc_collecting = 0;
}

int64_t alder_gc_collect(void) {
    RtThread* t = &rt_thread;
    t->gc_since = 0;
    if (!t->gc_ready || t->gc_collecting) return 0;
    t->gc_collecting = 1;
    int64_t found = collect_full(t);
    t->gc_collecting = 0;
    return found;
}

int64_t alder_gc_tracked(void) { return rt_thread.gc_count[RT_GC_YOUNG] + rt_thread.gc_count[RT_GC_OLD]; }
