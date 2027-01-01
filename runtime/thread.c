// Threads (§22): `spawn`, thread handles, `with threads:` groups, channels, sharing and
// the locks that make statements on shared objects atomic.
//
// Sharing. An object is SHARED once another thread may see it: everything passed to `spawn`
// (but not `copy` arguments), a thread's result, what's sent on a shared channel, what's
// stored in a shared object or a global (generated code calls alder_share then). Sharing is
// deep, and it is always done by the one thread that can see the object until then, so the
// flag never changes under another thread. Shared objects are counted atomically (the RC slow
// path) and leave the cycle collector (each thread collects only its own, unshared objects;
// a cycle of shared objects is never freed).
//
// Locking. Every shared object has a reader-writer lock. Its writer mark is the `reserved`
// word of its header, which the cycle collector no longer uses once the object is shared;
// readers announce themselves in their own thread's record (see "Locks" below). A statement
// locks each shared object (not frozen) the first time it touches it: for reading, or for
// writing if the statement writes to the heap (generated code decides,
// and tells the runtime's own functions through `alder_lock_write`). Many threads can read
// an object at once; a writer has it alone. The statement's locks are given back at its end
// and before it calls Alder code. Globals and static fields share one more lock.
//
// Each thread keeps the locks it holds in a list; `alder_lock_depth` is its length. A
// statement records the depth at its start (its mark) and releases back to it. `lock a, b:`
// takes its objects for writing, in address order, and keeps them for its block ("block"
// entries). Waiting for another thread (join, a channel, a group's end) gives every lock up
// and takes them back afterwards, so a statement that waits can't stop the thread it waits
// for.
//
// Deadlock. Locks are taken in address order when they can be. A statement that needs a lock
// below one it holds tries it without waiting; if that fails, it gives back the locks it took
// itself and takes them all again in order (another thread may change those objects in
// between: this is the one place a statement isn't atomic, and it needs two threads using the
// same two objects in opposite orders at the same moment). A statement that read an object and
// then writes it is the same case when another thread reads it too. Nested `lock` blocks taking the
// same objects in opposite orders can deadlock; `lock a, b:` can't.
#include "internal.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ============================================================================
// Locks
// ============================================================================

// A reader announces itself in a slot of its own thread's record (its own cache line), then
// checks that the object has no writer; a writer marks the object's word, then waits until no
// other thread's slot names it. Readers write nothing the other threads read often, so any
// number of them read the same object at full speed. Both sides use sequentially consistent
// operations, so a reader and a writer can't both miss each other.
// The word is a version: odd while a writer has the object. Each writer adds one when it
// takes it and one when it lets go, so a lock-free reader (generated code: see
// IRGen::lockFreeRead) that sees the same even version before and after its loads read a
// state no writer was in the middle of.
enum { LOCK_WRITER = 1, READ_SLOTS = 16 };

typedef struct Held {
    uint32_t* word;
    int8_t slot;   // a read lock: its slot in this thread's record; -1 for a write lock
    uint8_t block; // taken by a `lock` block: kept until the block ends
} Held;

// Records are never freed (a thread's goes back for reuse when it ends), so writers scan them
// without a lock.
typedef struct Reader {
    _Alignas(128) uint32_t reading; // slots in use: writers skip a record with none
    uint32_t* slots[READ_SLOTS];    // what this thread is reading
    int in_use;
    _Alignas(128) uint64_t seen; // the epoch at this thread's last quiescent point (see Freeing)
} Reader;
enum { MAX_READERS = 4096 };

_Thread_local int64_t alder_lock_depth; // how many locks this thread holds; generated code reads it
_Thread_local int32_t alder_lock_write; // whether the current statement writes to the heap
static _Thread_local Held* held;
static _Thread_local int64_t held_cap;
static _Thread_local Reader* me;
static Reader* all_readers[MAX_READERS];
static int64_t reader_count; // records made so far
static pthread_mutex_t readers_mu = PTHREAD_MUTEX_INITIALIZER;
uint32_t alder_globals_lock; // every global and static field (generated code reads its version)
#define globals_lock alder_globals_lock

/// Waiting for a lock: pause for longer each time (so waiting threads don't all retry at
/// once), then give the processor up.
static void backoff(unsigned* spins) {
    unsigned n = ++*spins;
    if (n > 12) {
        sched_yield();
        return;
    }
    for (unsigned i = 0; i < (1u << n); ++i) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#elif defined(__x86_64__)
        __asm__ volatile("pause");
#endif
    }
}

uint64_t alder_epoch = 1;                              // see Freeing
static uint64_t offline_seen;                          // where an unregistered thread's quiescent points go
_Thread_local uint64_t* alder_seen_at = &offline_seen; // generated code stores the epoch here

static void register_reader(void) {
    int64_t n = __atomic_load_n(&reader_count, __ATOMIC_ACQUIRE);
    for (int64_t i = 0; i < n; ++i) { // a finished thread's
        int free_record = 0;
        if (__atomic_compare_exchange_n(&all_readers[i]->in_use, &free_record, 1, 0, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            me = all_readers[i];
            __atomic_store_n(&me->seen, __atomic_load_n(&alder_epoch, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
            alder_seen_at = &me->seen;
            return;
        }
    }
    Reader* r = NULL;
    if (posix_memalign((void**)&r, 128, sizeof *r) != 0) abort();
    memset(r, 0, sizeof *r);
    r->seen = __atomic_load_n(&alder_epoch, __ATOMIC_SEQ_CST);
    r->in_use = 1;
    pthread_mutex_lock(&readers_mu);
    n = reader_count;
    if (n == MAX_READERS) {
        static const char msg[] = "too many threads reading shared objects at once";
        alder_panic(msg, sizeof msg - 1, NULL);
    }
    all_readers[n] = r;
    __atomic_store_n(&reader_count, n + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&readers_mu);
    me = r;
    alder_seen_at = &me->seen;
}

/// At a thread's end: its record (with no slots in use) goes back for another thread.
static void unregister_reader(void) {
    if (!me) return;
    alder_seen_at = &offline_seen;
    __atomic_store_n(&me->in_use, 0, __ATOMIC_RELEASE);
    me = NULL;
}

// ============================================================================
// Freeing shared objects
// ============================================================================
//
// A lock-free read of a reference loads it and then counts it; in between, another thread
// could drop the object's last count. So a shared object whose count reaches zero isn't freed
// at once: its count is set to RETIRED (a count raised and lowered again from there by such a
// reader stays far from zero) and it waits in its thread's list until every other thread has
// passed a quiescent point, where it holds no uncounted reference: generated code stores the
// epoch in `*alder_seen_at` on entering a function and on each loop step, and a thread waiting
// for another (join, a channel, a group) is offline. It's freed once every thread's `seen` is
// past the epoch it was retired in. Quiescent-state-based reclamation, as RCU does it.

enum { RETIRE_BATCH = 64 };
#define RETIRED (INT64_MIN / 2)
#define OFFLINE UINT64_MAX

typedef struct Retired {
    AlderObject* obj;
    uint64_t epoch;
} Retired;

static _Thread_local Retired* retired;
static _Thread_local size_t retired_len, retired_cap;
static Retired* orphans; // from threads that have ended
static size_t orphans_len, orphans_cap;
static pthread_mutex_t orphans_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t total_allocs, total_frees; // of threads that have ended (and frees done here)
static int64_t orphans_pending;           // whether `orphans` has anything (read without the lock)
static int64_t threads_alive;             // spawned threads still running
static int64_t workers_alive;             // those that aren't daemons: the program waits for them

static void retired_push(Retired r) {
    if (retired_len == retired_cap) {
        retired_cap = retired_cap ? retired_cap * 2 : 64;
        retired = rt_realloc(retired, retired_cap * sizeof *retired);
    }
    retired[retired_len++] = r;
}

/// The oldest epoch another thread may still be reading in.
static uint64_t oldest_seen(void) {
    uint64_t oldest = OFFLINE;
    int64_t n = __atomic_load_n(&reader_count, __ATOMIC_ACQUIRE);
    for (int64_t k = 0; k < n; ++k) {
        Reader* r = all_readers[k];
        if (r == me || !__atomic_load_n(&r->in_use, __ATOMIC_ACQUIRE)) continue;
        uint64_t seen = __atomic_load_n(&r->seen, __ATOMIC_SEQ_CST);
        if (seen < oldest) oldest = seen;
    }
    return oldest;
}

/// Free what no thread can be reading any more (everything, with `all`): this thread's list,
/// and what ended threads left (which stays shared, so whoever cleans up next sees the rest).
static void reclaim(int all) {
    __atomic_fetch_add(&alder_epoch, 1, __ATOMIC_SEQ_CST);
    uint64_t oldest = all ? OFFLINE : oldest_seen();
    // Freeing an object can retire what it holds, onto this thread's list: take the list (and
    // the ended threads' ready ones) first.
    Retired* list = retired;
    size_t len = retired_len;
    retired = NULL;
    retired_len = retired_cap = 0;
    Retired* ready = NULL;
    size_t ready_len = 0;
    if (__atomic_load_n(&orphans_pending, __ATOMIC_RELAXED) && pthread_mutex_trylock(&orphans_mu) == 0) {
        size_t kept = 0;
        for (size_t i = 0; i < orphans_len; ++i) {
            if (orphans[i].epoch < oldest) {
                if (!ready) ready = rt_realloc(NULL, orphans_len * sizeof *ready);
                ready[ready_len++] = orphans[i];
            } else {
                orphans[kept++] = orphans[i];
            }
        }
        orphans_len = kept;
        __atomic_store_n(&orphans_pending, kept != 0, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&orphans_mu);
    }
    int64_t frees_before = rt_thread.frees;
    for (size_t i = 0; i < ready_len; ++i) alder_free(ready[i].obj);
    free(ready);
    for (size_t i = 0; i < len; ++i) {
        if (list[i].epoch < oldest)
            alder_free(list[i].obj);
        else
            retired_push(list[i]);
    }
    free(list);
    // Counted now, for `--rc-stats`: a daemon that frees others' objects never ends to count them.
    int64_t freed = rt_thread.frees - frees_before;
    rt_thread.frees -= freed;
    __atomic_fetch_add(&total_frees, freed, __ATOMIC_RELAXED);
}

void rt_retire(AlderObject* obj) {
    // Its count was just lowered to zero: claim it (a reader may raise it for a moment).
    int64_t zero = 0;
    if (!__atomic_compare_exchange_n(&obj->rc, &zero, RETIRED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return; // a reader counted it meanwhile; its release retires it
    if (__atomic_load_n(&threads_alive, __ATOMIC_ACQUIRE) == 0) { // nobody else can be reading
        alder_free(obj);
        return;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // retired after it was unlinked
    retired_push((Retired){obj, __atomic_load_n(&alder_epoch, __ATOMIC_SEQ_CST)});
    if (retired_len >= RETIRE_BATCH && retired_len % RETIRE_BATCH == 0) reclaim(0);
}

// Cleaning up now and then: generated code counts this down at each quiescent point and calls
// `alder_quiescent` when it runs out, so a check-in costs a decrement. That call announces the
// epoch and, if something is waiting to be freed and it's been a while, frees what it can, so
// a thread that stops dropping objects still frees the last ones. Nothing waits: a thread
// that's behind only holds frees back.
enum { QUIESCENT_EVERY = 128 };
#define RECLAIM_EVERY_NS 1000000 // 1 ms
_Thread_local int32_t alder_quiescent_countdown = QUIESCENT_EVERY;
static _Thread_local uint64_t last_reclaim;

/// A clock in nanoseconds, cheap enough to read often (the processor's counter where there's one).
static uint64_t now_ns(void) {
#if defined(__aarch64__)
    static uint64_t freq;
    if (!freq) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    return (uint64_t)((__uint128_t)ticks * 1000000000u / freq);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

void alder_quiescent(void) {
    alder_quiescent_countdown = QUIESCENT_EVERY;
    __atomic_store_n(alder_seen_at, __atomic_load_n(&alder_epoch, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
    if (!retired_len && !__atomic_load_n(&orphans_pending, __ATOMIC_RELAXED)) return;
    uint64_t now = now_ns();
    if (now - last_reclaim < RECLAIM_EVERY_NS) return;
    last_reclaim = now;
    reclaim(0);
}

/// A thread is offline while it waits: it holds no uncounted reference. It frees what it can
/// first (it may wait a long time).
static void go_offline(void) {
    if (retired_len) reclaim(0);
    __atomic_store_n(alder_seen_at, OFFLINE, __ATOMIC_SEQ_CST);
}
static void go_online(void) {
    __atomic_store_n(alder_seen_at, __atomic_load_n(&alder_epoch, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
}

/// At a thread's end: what it retired waits for the other threads.
static void retired_orphan(void) {
    if (!retired_len) return;
    pthread_mutex_lock(&orphans_mu);
    for (size_t i = 0; i < retired_len; ++i) {
        if (orphans_len == orphans_cap) {
            orphans_cap = orphans_cap ? orphans_cap * 2 : 64;
            orphans = rt_realloc(orphans, orphans_cap * sizeof *orphans);
        }
        orphans[orphans_len++] = retired[i];
    }
    __atomic_store_n(&orphans_pending, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&orphans_mu);
    free(retired);
    retired = NULL;
    retired_len = retired_cap = 0;
}

/// Whether another thread reads `w` (with `wait`, until none does).
static int other_readers(uint32_t* w, int wait) {
    int64_t n = __atomic_load_n(&reader_count, __ATOMIC_ACQUIRE);
    for (int64_t k = 0; k < n; ++k) {
        Reader* r = all_readers[k];
        if (r == me || !__atomic_load_n(&r->reading, __ATOMIC_SEQ_CST)) continue;
        for (int i = 0; i < READ_SLOTS; ++i) {
            unsigned spins = 0;
            while (__atomic_load_n(&r->slots[i], __ATOMIC_SEQ_CST) == w) {
                if (!wait) return 1;
                backoff(&spins);
            }
        }
    }
    return 0;
}

/// A read lock, in a free slot; -1 if there's no free slot (then the caller writes instead),
/// -2 if a writer has it and `wait` is false.
static int read_lock(uint32_t* w, int wait) {
    if (!me) register_reader();
    int slot = 0;
    while (slot < READ_SLOTS && me->slots[slot]) ++slot;
    if (slot == READ_SLOTS) return -1;
    unsigned spins = 0;
    for (;;) {
        // Counted before the slot is filled, so a writer that finds no count finds no slot.
        __atomic_fetch_add(&me->reading, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&me->slots[slot], w, __ATOMIC_SEQ_CST);
        if (!(__atomic_load_n(w, __ATOMIC_SEQ_CST) & LOCK_WRITER)) return slot;
        __atomic_store_n(&me->slots[slot], NULL, __ATOMIC_RELEASE); // let the writer finish
        __atomic_fetch_sub(&me->reading, 1, __ATOMIC_RELEASE);
        if (!wait) return -2;
        while (__atomic_load_n(w, __ATOMIC_RELAXED) & LOCK_WRITER) backoff(&spins);
    }
}

/// Let go of a write lock: the next (even) version.
static void write_unlock(uint32_t* w) {
    __atomic_store_n(w, __atomic_load_n(w, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
}

/// A write lock: an odd version, then no other readers. Without `wait`, fails rather than wait.
static int write_lock(uint32_t* w, int wait) {
    unsigned spins = 0;
    for (;;) {
        uint32_t v = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(v & LOCK_WRITER) && __atomic_compare_exchange_n(w, &v, v + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            break;
        if (!wait) return 0;
        backoff(&spins);
    }
    // Lock-free readers must see the odd version before any of this writer's changes (and a
    // reader that counted an object this writer drops sees it afterwards: both fence).
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!other_readers(w, 0)) return 1;
    if (!wait) { // readers may be waiting for a lock this thread holds: don't wait for them
        write_unlock(w);
        return 0;
    }
    other_readers(w, 1);
    return 1;
}

static void release(Held* h) {
    if (h->slot >= 0) {
        __atomic_store_n(&me->slots[h->slot], NULL, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&me->reading, 1, __ATOMIC_RELEASE);
    } else
        write_unlock(h->word);
}

/// Take `w`, waiting if `wait`; fills `h`. Fails (without `wait`) if another thread has it.
static int take(uint32_t* w, int write, int wait, Held* h) {
    h->word = w;
    h->block = 0;
    if (!write) {
        int slot = read_lock(w, wait);
        if (slot >= 0) {
            h->slot = (int8_t)slot;
            return 1;
        }
        if (slot == -2) return 0;
        // No free slot: write instead.
    }
    h->slot = -1;
    return write_lock(w, wait);
}

static void push_held(Held h) {
    if (alder_lock_depth == held_cap) {
        held_cap = held_cap ? held_cap * 2 : 16;
        held = rt_realloc(held, (size_t)held_cap * sizeof *held);
    }
    held[alder_lock_depth++] = h;
}

typedef struct Want {
    uint32_t* word;
    int write;
} Want;

static int by_address(const void* a, const void* b) {
    uintptr_t x = (uintptr_t)((const Want*)a)->word, y = (uintptr_t)((const Want*)b)->word;
    return x < y ? -1 : x > y;
}

/// Take `w` with the locks this statement holds (not the block entries) in address order:
/// give those back, then take them all again.
static void reacquire_in_order(uint32_t* w, int write) {
    Want* retake = malloc((size_t)(alder_lock_depth + 1) * sizeof *retake);
    int64_t n = 0, kept = 0;
    for (int64_t i = 0; i < alder_lock_depth; ++i) {
        if (held[i].block) {
            held[kept++] = held[i];
        } else {
            release(&held[i]);
            retake[n++] = (Want){held[i].word, held[i].slot < 0};
        }
    }
    retake[n++] = (Want){w, write};
    qsort(retake, (size_t)n, sizeof *retake, by_address);
    alder_lock_depth = kept;
    for (int64_t i = 0; i < n; ++i) {
        Held h;
        take(retake[i].word, retake[i].write, 1, &h);
        push_held(h);
    }
    free(retake);
}

static void lock_word(uint32_t* w, int write) {
    uintptr_t highest = 0;
    for (int64_t i = alder_lock_depth; i-- > 0;) {
        if (held[i].word == w) {
            if (held[i].slot < 0 || !write) return; // held already, well enough
            if (held[i].block) {
                static const char msg[] = "an object held by `lock final` can't be changed in its block";
                alder_panic(msg, sizeof msg - 1, NULL);
            }
            // Read, now write: the statement's first write to it.
            Held h = held[i];
            held[i] = held[--alder_lock_depth];
            release(&h);
            Held now;
            if (take(w, 1, 0, &now)) {
                push_held(now);
                return;
            }
            reacquire_in_order(w, 1); // another thread wants it too: take turns, in order
            return;
        }
        if ((uintptr_t)held[i].word > highest) highest = (uintptr_t)held[i].word;
    }
    Held h;
    if (take(w, write, (uintptr_t)w > highest, &h)) { // in address order, it's safe to wait
        push_held(h);
        return;
    }
    reacquire_in_order(w, write);
}

void alder_lock(AlderObject* obj, int32_t write) { lock_word(&obj->reserved, write); }

void alder_lock_globals(int32_t write) { lock_word(&globals_lock, write); }

/// The runtime's own functions: write if they change `obj`, else as the statement does.
void rt_lock_shared(AlderObject* obj, int writes) { lock_word(&obj->reserved, writes || alder_lock_write); }

void alder_lock_block(AlderObject** objs, int64_t n, int32_t write) {
    // `lock a, b:` (for writing) or `lock final a, b:` (for reading), in address order, kept
    // for the block.
    Want* want = malloc((size_t)(n ? n : 1) * sizeof *want);
    int64_t m = 0;
    for (int64_t i = 0; i < n; ++i) {
        AlderObject* o = objs[i];
        if (o && (o->flags & (ALDER_OBJ_SHARED | ALDER_OBJ_FROZEN)) == ALDER_OBJ_SHARED)
            want[m++] = (Want){&o->reserved, write};
    }
    qsort(want, (size_t)m, sizeof *want, by_address);
    for (int64_t i = 0; i < m; ++i) {
        if (i > 0 && want[i].word == want[i - 1].word) continue; // `lock a, a:`
        int found = 0;
        for (int64_t j = 0; j < alder_lock_depth; ++j) // an outer block's, well enough
            if (held[j].word == want[i].word && held[j].block && (held[j].slot < 0 || !write)) found = 1;
        if (found) continue;
        Held h;
        take(want[i].word, write, 1, &h);
        h.block = 1;
        push_held(h);
    }
    free(want);
}

int32_t alder_read_wait(uint32_t* w) {
    // A lock-free read found a writer at work. If this thread holds the lock itself, it reads
    // directly; if it holds others, it takes a read lock (in order, so it can't deadlock with
    // the writer); else it waits for the writer and tries again (0).
    for (int64_t i = 0; i < alder_lock_depth; ++i)
        if (held[i].word == w) return 1;
    if (alder_lock_depth > 0) {
        lock_word(w, 0);
        return 1;
    }
    unsigned spins = 0;
    while (__atomic_load_n(w, __ATOMIC_ACQUIRE) & LOCK_WRITER) backoff(&spins);
    return 0;
}

void alder_lock_release_to(int64_t mark) {
    while (alder_lock_depth > mark) release(&held[--alder_lock_depth]);
}

/// Before waiting for another thread: give every lock up. `wait_end` takes them back.
typedef struct Saved {
    Held* entries;
    int64_t n;
    int32_t write;
} Saved;

static Saved wait_begin(void) {
    go_offline();
    Saved s = {NULL, alder_lock_depth, alder_lock_write};
    if (s.n) {
        s.entries = malloc((size_t)s.n * sizeof *s.entries);
        memcpy(s.entries, held, (size_t)s.n * sizeof *s.entries);
        alder_lock_release_to(0);
    }
    return s;
}

static void wait_end(Saved s) {
    go_online();
    alder_lock_write = s.write;
    if (!s.n) return;
    Want* sorted = malloc((size_t)s.n * sizeof *sorted);
    for (int64_t i = 0; i < s.n; ++i) sorted[i] = (Want){s.entries[i].word, s.entries[i].slot < 0};
    qsort(sorted, (size_t)s.n, sizeof *sorted, by_address);
    alder_lock_depth = 0;
    for (int64_t i = 0; i < s.n; ++i) {
        Held h;
        take(sorted[i].word, sorted[i].write, 1, &h);
        for (int64_t j = 0; j < s.n; ++j) // keep each one's place as a block entry
            if (s.entries[j].word == h.word) h.block = s.entries[j].block;
        push_held(h);
    }
    free(sorted);
    free(s.entries);
}

// ============================================================================
// Sharing
// ============================================================================

typedef struct Work {
    AlderObject** items;
    size_t len, cap;
} Work;

static void work_push(Work* w, AlderObject* obj) {
    if (w->len == w->cap) {
        w->cap = w->cap ? w->cap * 2 : 32;
        w->items = rt_realloc(w->items, w->cap * sizeof *w->items);
    }
    w->items[w->len++] = obj;
}

/// Call `visit` on every reference `obj` holds: fields, elements, map keys and values, a
/// channel's waiting values, a thread's result.
static void visit_all(AlderObject* obj, RtVisit visit, void* ctx) {
    uint32_t kind = obj->type->kind;
    if (kind == ALDER_KIND_THREAD) {
        AlderThread* t = (AlderThread*)obj;
        if (!t->done) return; // its result isn't there yet (and is shared when it is)
        if (t->error) visit(t->error, ctx);
        const AlderTypeInfo* elem = obj->type->elem;
        for (int64_t k = 0; k < rt_ref_count(elem); ++k)
            if (*rt_ref_at(elem, t->result, k)) visit(*rt_ref_at(elem, t->result, k), ctx);
        return;
    }
    if (kind == ALDER_KIND_CHANNEL) {
        AlderChannel* ch = (AlderChannel*)obj;
        const AlderTypeInfo* elem = obj->type->elem;
        int64_t size = obj->type->elem_size;
        for (int64_t i = 0; i < ch->len; ++i) {
            char* value = ch->buf + ((ch->head + i) % ch->cap) * size;
            for (int64_t k = 0; k < rt_ref_count(elem); ++k)
                if (*rt_ref_at(elem, value, k)) visit(*rt_ref_at(elem, value, k), ctx);
        }
        return;
    }
    rt_visit_refs(obj, visit, ctx);
    if (kind == ALDER_KIND_MAP || kind == ALDER_KIND_SET) rt_map_visit_keys((AlderMap*)obj, visit, ctx);
}

static void share_visit(AlderObject* child, void* ctx) {
    if (child->flags & (ALDER_OBJ_SHARED | ALDER_OBJ_IMMORTAL)) return;
    child->flags |= ALDER_OBJ_SHARED;
    work_push(ctx, child);
}

void alder_share(AlderObject* obj) {
    if (!obj || (obj->flags & (ALDER_OBJ_SHARED | ALDER_OBJ_IMMORTAL))) return;
    RtThread* t = &rt_thread;
    Work work = {0};
    obj->flags |= ALDER_OBJ_SHARED;
    work_push(&work, obj);
    while (work.len) {
        AlderObject* o = work.items[--work.len];
        if (o->gc_next) rt_gc_untrack(t, o); // the collector only looks at this thread's own objects
        if (o->type->kind != ALDER_KIND_STRING) o->reserved = 0; // its lock now (a string's is its capacity)
        visit_all(o, share_visit, &work);
    }
    free(work.items);
}

/// Share every reference in a value of element type `elem` (a result, a value sent).
static void share_value(const AlderTypeInfo* elem, const void* value) {
    for (int64_t k = 0; k < rt_ref_count(elem); ++k) alder_share(*rt_ref_at(elem, value, k));
}

void alder_share_into(AlderObject* container, AlderObject* value) {
    if (container && (container->flags & ALDER_OBJ_SHARED)) alder_share(value);
}

// ---- handing an unshared object to another thread (`copy` arguments) ----

/// The objects a `copy` argument is made of that the cycle collector tracked: the new thread
/// tracks them instead, since only it will use them.
typedef struct Handover {
    Work tracked;
    Work seen; // to clear the walk mark
} Handover;

enum { WALKED = 1u << 5 }; // a temporary mark while walking an unshared object graph

static void handover_visit(AlderObject* child, void* ctx) {
    if (child->flags & (ALDER_OBJ_SHARED | ALDER_OBJ_IMMORTAL | WALKED)) return;
    if (child->type->kind == ALDER_KIND_THREAD || child->type->kind == ALDER_KIND_CHANNEL) {
        alder_share(child); // not copied: both threads use the same one
        return;
    }
    child->flags |= WALKED;
    work_push(&((Handover*)ctx)->seen, child);
}

static void handover_add(Handover* h, AlderObject* obj) {
    if (!obj || (obj->flags & (ALDER_OBJ_SHARED | ALDER_OBJ_IMMORTAL | WALKED))) return;
    RtThread* t = &rt_thread;
    size_t start = h->seen.len;
    obj->flags |= WALKED;
    work_push(&h->seen, obj);
    for (size_t i = start; i < h->seen.len; ++i) { // `seen` grows as the walk goes
        AlderObject* o = h->seen.items[i];
        if (o->gc_next) {
            rt_gc_untrack(t, o);
            work_push(&h->tracked, o);
        }
        visit_all(o, handover_visit, h);
    }
}

static void handover_done(Handover* h) {
    for (size_t i = 0; i < h->seen.len; ++i) h->seen.items[i]->flags &= ~(uint32_t)WALKED;
    free(h->seen.items);
    h->seen = (Work){0};
}

// ============================================================================
// Threads
// ============================================================================

/// A spawn being set up: the closure's values (generated code lays them out), then the
/// thread's start.
struct AlderSpawn {
    AlderObject* (*run)(char* env, char* result);
    int32_t daemon;
    AlderThread* thread;
    Handover handover;
    char env[];
};

/// The threads of a `with threads:` block, or of the program (those spawned outside any
/// block, by any thread: guarded by `program_mu`).
struct AlderGroup {
    AlderThread** items;
    size_t len, cap;
    struct AlderGroup* outer; // the block around it on this thread
};
static _Thread_local AlderGroup* current_group;
static AlderGroup program_group;
static pthread_mutex_t program_mu = PTHREAD_MUTEX_INITIALIZER;

AlderSpawn* alder_spawn_begin(int64_t env_size) {
    AlderSpawn* s = rt_calloc(1, sizeof(AlderSpawn) + (size_t)env_size);
    return s;
}

char* alder_spawn_env(AlderSpawn* s) { return s->env; }

void alder_spawn_copy_arg(AlderSpawn* s, AlderObject* obj) { handover_add(&s->handover, obj); }

// Finished threads are checked under their mutex too (not just with an atomic load), so tools
// such as ThreadSanitizer, which see pthread calls but not this uninstrumented code's atomics,
// see the thread's writes happen before what follows a join.
static int is_done(AlderThread* t) {
    pthread_mutex_lock(&t->mu);
    int done = t->done;
    pthread_mutex_unlock(&t->mu);
    return done;
}

static void wait_done(AlderThread* t) {
    if (is_done(t)) return;
    Saved depth = wait_begin();
    pthread_mutex_lock(&t->mu);
    while (!t->done) pthread_cond_wait(&t->cv, &t->mu);
    pthread_mutex_unlock(&t->mu);
    wait_end(depth);
}

static void* thread_main(void* arg) {
    AlderSpawn* s = arg;
    AlderThread* t = s->thread;
    RtThread* me = &rt_thread;
    for (size_t i = 0; i < s->handover.tracked.len; ++i) { // ours now
        AlderObject* o = s->handover.tracked.items[i];
        if (!me->gc_ready) rt_gc_init(me);
        rt_gc_link(me, o, RT_GC_YOUNG);
    }
    free(s->handover.tracked.items);
    register_reader();
    int daemon = s->daemon;
    AlderObject* err = s->run(s->env, t->result); // the arguments are released by `run`
    if (err) {
        t->error = err; // `join()` raises it
        alder_share(err);
    } else {
        share_value(t->header.type->elem, t->result);
    }
    free(s);
    alder_lock_release_to(0);
    alder_gc_collect(); // this thread's cycles: nobody else can free them
    pthread_mutex_lock(&t->mu);
    __atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    alder_release_slow(&t->header); // the running thread's own reference
    reclaim(0);
    unregister_reader();
    retired_orphan(); // the rest waits for the other threads
    rt_pool_thread_exit();
    __atomic_fetch_add(&total_allocs, me->allocs, __ATOMIC_RELAXED);
    __atomic_fetch_add(&total_frees, me->frees, __ATOMIC_RELAXED);
    me->allocs = me->frees = 0;
    if (!daemon) __atomic_fetch_sub(&workers_alive, 1, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&threads_alive, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void group_add(AlderGroup* g, AlderThread* t) {
    if (g->len == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 16;
        g->items = rt_realloc(g->items, g->cap * sizeof *g->items);
    }
    g->items[g->len++] = t;
}

/// Threads and channels are never in a region's arena: they outlive it.
static void* alloc_outside_regions(const AlderTypeInfo* type, size_t size) {
    RtArena* arena = rt_arena;
    rt_arena = NULL;
    void* obj = rt_alloc_object(type, size);
    rt_arena = arena;
    return obj;
}

AlderThread* alder_spawn_start(AlderSpawn* s, AlderObject* (*run)(char*, char*), const AlderTypeInfo* type,
                               int32_t daemon) {
    size_t size = sizeof(AlderThread) + (size_t)type->elem_size;
    AlderThread* t = alloc_outside_regions(type, size);
    memset((char*)t + sizeof(AlderObject), 0, size - sizeof(AlderObject));
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->header.flags |= ALDER_OBJ_SHARED;
    t->header.rc = 2; // the caller's, and the running thread's
    s->run = run;
    s->thread = t;
    s->daemon = daemon;
    if (!me) register_reader(); // the main thread, at its first spawn
    __atomic_fetch_add(&threads_alive, 1, __ATOMIC_ACQ_REL);
    if (!daemon) __atomic_fetch_add(&workers_alive, 1, __ATOMIC_ACQ_REL);
    handover_done(&s->handover);
    if (!daemon) {
        alder_retain_slow(&t->header); // the group's
        if (current_group) {
            group_add(current_group, t);
        } else {
            AlderGroup* g = &program_group;
            pthread_mutex_lock(&program_mu);
            // Let go of the ones that have finished, so a long-running program doesn't keep them.
            if (g->len >= 64) {
                size_t kept = 0;
                for (size_t i = 0; i < g->len; ++i) {
                    AlderThread* p = g->items[i];
                    if (is_done(p))
                        alder_release_slow(&p->header);
                    else
                        g->items[kept++] = p;
                }
                g->len = kept;
            }
            group_add(g, t);
            pthread_mutex_unlock(&program_mu);
        }
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)8 << 20); // as much as the main thread
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t id;
    if (pthread_create(&id, &attr, thread_main, s) != 0) {
        static const char msg[] = "can't start a thread";
        alder_panic(msg, sizeof msg - 1, NULL);
    }
    pthread_attr_destroy(&attr);
    return t;
}

char* alder_thread_join(AlderThread* t) {
    wait_done(t);
    __atomic_store_n(&t->joined, 1, __ATOMIC_RELAXED);
    return t->result;
}

AlderObject* alder_thread_error(AlderThread* t) {
    if (t->error) alder_retain_slow(t->error);
    return t->error;
}

int32_t alder_thread_done(AlderThread* t) { return is_done(t); }

AlderGroup* alder_group_enter(void) {
    AlderGroup* g = rt_calloc(1, sizeof *g);
    g->outer = current_group;
    current_group = g;
    return g;
}

void alder_group_exit(AlderGroup* g) {
    for (size_t i = 0; i < g->len; ++i) {
        wait_done(g->items[i]);
        alder_release_slow(&g->items[i]->header);
    }
    current_group = g->outer;
    free(g->items);
    free(g);
}

void alder_threads_join_program(void) {
    for (;;) { // the threads may start more
        pthread_mutex_lock(&program_mu);
        AlderThread** items = program_group.items;
        size_t len = program_group.len;
        program_group = (AlderGroup){0};
        pthread_mutex_unlock(&program_mu);
        if (!len) break;
        for (size_t i = 0; i < len; ++i) {
            wait_done(items[i]);
            alder_release_slow(&items[i]->header);
        }
        free(items);
    }
    // The threads' last steps, after they're done; then, with nobody else running, everything
    // retired can go (with daemons still running, it waits for them: it stays).
    unsigned spins = 0;
    while (__atomic_load_n(&workers_alive, __ATOMIC_ACQUIRE) > 0) backoff(&spins);
    // Daemons may still run: then what they could be reading waits for them to pass a
    // quiescent point (they do, often, unless stuck in one long step: then it stays).
    for (int tries = 0; tries < 10000; ++tries) {
        pthread_mutex_lock(&orphans_mu);
        size_t waiting = orphans_len;
        pthread_mutex_unlock(&orphans_mu);
        if (!waiting && !retired_len) break;
        reclaim(__atomic_load_n(&threads_alive, __ATOMIC_ACQUIRE) == 0);
        sched_yield();
    }
}

void rt_thread_free_contents(AlderThread* t) {
    if (t->error && !t->joined) {
        // The compiler makes sure a thread that can raise is kept, but not that it's joined.
        char msg[256];
        int len = snprintf(msg, sizeof msg, "a thread raised `%s` and was never joined, so the error was lost",
                           t->error->type->name);
        alder_panic(msg, len, NULL);
    }
    rt_release(t->error);
    const AlderTypeInfo* elem = t->header.type->elem;
    if (t->done && !t->error)
        for (int64_t k = 0; k < rt_ref_count(elem); ++k) rt_release(*rt_ref_at(elem, t->result, k));
    pthread_mutex_destroy(&t->mu);
    pthread_cond_destroy(&t->cv);
}

void rt_thread_totals(int64_t* allocs, int64_t* frees) {
    *allocs = __atomic_load_n(&total_allocs, __ATOMIC_RELAXED);
    *frees = __atomic_load_n(&total_frees, __ATOMIC_RELAXED);
}

// ============================================================================
// Channels
// ============================================================================

AlderChannel* alder_channel_new(const AlderTypeInfo* type) {
    AlderChannel* ch = alloc_outside_regions(type, sizeof(AlderChannel));
    memset((char*)ch + sizeof(AlderObject), 0, sizeof(AlderChannel) - sizeof(AlderObject));
    pthread_mutex_init(&ch->mu, NULL);
    pthread_cond_init(&ch->cv, NULL);
    return ch;
}

void alder_channel_send(AlderChannel* ch, const void* value, const AlderLoc* loc) {
    const AlderTypeInfo* type = ch->header.type;
    int64_t size = type->elem_size;
    if (ch->header.flags & ALDER_OBJ_SHARED) share_value(type->elem, value);
    pthread_mutex_lock(&ch->mu);
    if (ch->closed) {
        pthread_mutex_unlock(&ch->mu);
        static const char msg[] = "send on a closed channel";
        alder_panic(msg, sizeof msg - 1, loc);
    }
    if (ch->len == ch->cap) { // grow, unrolling the ring
        int64_t cap = ch->cap ? ch->cap * 2 : 16;
        char* buf = rt_malloc((size_t)(cap * (size ? size : 1)));
        for (int64_t i = 0; i < ch->len; ++i)
            memcpy(buf + i * size, ch->buf + ((ch->head + i) % ch->cap) * size, (size_t)size);
        free(ch->buf);
        ch->buf = buf;
        ch->cap = cap;
        ch->head = 0;
    }
    memcpy(ch->buf + ((ch->head + ch->len) % ch->cap) * size, value, (size_t)size); // the count moves in
    ++ch->len;
    pthread_cond_signal(&ch->cv);
    pthread_mutex_unlock(&ch->mu);
}

int32_t alder_channel_recv(AlderChannel* ch, void* out) {
    int64_t size = ch->header.type->elem_size;
    pthread_mutex_lock(&ch->mu);
    if (!ch->len && !ch->closed) {
        pthread_mutex_unlock(&ch->mu);
        Saved depth = wait_begin();
        pthread_mutex_lock(&ch->mu);
        while (!ch->len && !ch->closed) pthread_cond_wait(&ch->cv, &ch->mu);
        pthread_mutex_unlock(&ch->mu);
        wait_end(depth);
        pthread_mutex_lock(&ch->mu);
    }
    if (!ch->len) { // closed and empty
        pthread_mutex_unlock(&ch->mu);
        return 0;
    }
    memcpy(out, ch->buf + ch->head * size, (size_t)size); // the count moves out
    ch->head = (ch->head + 1) % ch->cap;
    --ch->len;
    pthread_mutex_unlock(&ch->mu);
    return 1;
}

void alder_channel_close(AlderChannel* ch) {
    pthread_mutex_lock(&ch->mu);
    ch->closed = 1;
    pthread_cond_broadcast(&ch->cv);
    pthread_mutex_unlock(&ch->mu);
}

void rt_channel_free_contents(AlderChannel* ch) {
    const AlderTypeInfo* elem = ch->header.type->elem;
    int64_t size = ch->header.type->elem_size;
    for (int64_t i = 0; i < ch->len; ++i) {
        char* value = ch->buf + ((ch->head + i) % ch->cap) * size;
        for (int64_t k = 0; k < rt_ref_count(elem); ++k) rt_release(*rt_ref_at(elem, value, k));
    }
    free(ch->buf);
    pthread_mutex_destroy(&ch->mu);
    pthread_cond_destroy(&ch->cv);
}
