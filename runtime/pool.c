// Memory for objects (§23): small ones come from per-thread free lists of fixed-size blocks,
// which is several times faster than malloc for the many short-lived objects a program makes.
//
// - Sizes up to RT_POOL_MAX bytes are rounded up to a multiple of 16: one class per size.
// - Blocks are cut from chunks of RT_POOL_CHUNK bytes, each of one class (written at its
//   start). All chunks are in one range of address space reserved at the first allocation, so
//   whether a pointer is a block, and its class, take a compare and a load: nothing is stored
//   per block.
// - Each thread has, per class, a free list and one full spare list. A block is freed onto
//   the list of the thread that frees it, wherever it was made. When the list reaches
//   RT_POOL_LIST_LIMIT blocks it becomes the spare, and the spare before it goes to a shared
//   stack of full lists ("batches"); an empty list takes the spare, then a batch, then cuts a
//   new chunk. Lists move whole, so nothing walks them, and a thread that only frees (a queue's
//   consumer) passes its blocks to one that only allocates. The spare means a thread going
//   back and forth around the limit doesn't touch the shared stack each time.
// - Larger objects, and all of them when the range can't be reserved or in a program built
//   with a sanitizer (which must see each allocation), use malloc.
//
// Memory is never given back to the system; it's reused.

#include "internal.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { CLASSES = RT_POOL_CLASSES };
static const size_t CHUNK = RT_POOL_CHUNK;
static const size_t RESERVE = (size_t)64 << 30;
static int pool_off; // no range: every object from malloc

// Not `static`: the fast paths in internal.h are inlined into optimised programs, which read
// these.
char* rt_pool_base;
char* rt_pool_end;
_Thread_local RtPool rt_pool;

// A sanitized program defines this as 1 (Backend::emit), overriding this weak 0.
__attribute__((weak)) const char alder_plain_malloc = 0;

typedef struct {
    PoolBlock* head;
    int64_t len;
} Batch;

static char* next_chunk; // the reserved range's next unused chunk
static pthread_mutex_t shared_mu = PTHREAD_MUTEX_INITIALIZER;
static Batch* batches[CLASSES]; // a stack of lists per class
static int64_t batch_count[CLASSES], batch_cap[CLASSES];

static int reserve_range(void) {
#ifdef ALDER_NO_POOL // the ThreadSanitizer build of the runtime
    int plain = 1;
#else
    int plain = alder_plain_malloc;
#endif
    void* p = plain ? MAP_FAILED : mmap(NULL, RESERVE, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        __atomic_store_n(&pool_off, 1, __ATOMIC_RELAXED);
        return 0;
    }
    rt_pool_base = next_chunk = p;
    rt_pool_end = rt_pool_base + RESERVE;
    return 1;
}

/// With `shared_mu` held.
static void push_batch(size_t c, PoolBlock* head, int64_t len) {
    if (!head) return;
    if (batch_count[c] == batch_cap[c]) {
        batch_cap[c] = batch_cap[c] ? batch_cap[c] * 2 : 16;
        batches[c] = rt_realloc(batches[c], (size_t)batch_cap[c] * sizeof(Batch));
    }
    batches[c][batch_count[c]++] = (Batch){head, len};
}

/// This thread's list for class `c` is empty: refill it and take a block, or NULL for malloc.
__attribute__((noinline)) void* rt_pool_refill(size_t c) {
    RtPool* pool = &rt_pool;
    if (pool->spare[c]) {
        pool->free[c] = pool->spare[c];
        pool->len[c] = pool->spare_len[c];
        pool->spare[c] = NULL;
    } else {
        if (__atomic_load_n(&pool_off, __ATOMIC_RELAXED)) return NULL;
        pthread_mutex_lock(&shared_mu);
        if (!rt_pool_base && !reserve_range()) {
            pthread_mutex_unlock(&shared_mu);
            return NULL;
        }
        if (batch_count[c]) {
            Batch b = batches[c][--batch_count[c]];
            pthread_mutex_unlock(&shared_mu);
            pool->free[c] = b.head;
            pool->len[c] = b.len;
        } else {
            if (next_chunk + CHUNK > rt_pool_end) {
                pthread_mutex_unlock(&shared_mu);
                return NULL; // 64 GiB of objects: malloc from here on
            }
            char* chunk = next_chunk;
            next_chunk += CHUNK;
            pthread_mutex_unlock(&shared_mu);
            if (mprotect(chunk, CHUNK, PROT_READ | PROT_WRITE) != 0) rt_out_of_memory();
            *(size_t*)chunk = c;
            size_t size = c * 16;
            PoolBlock* list = NULL;
            int64_t n = 0;
            // The chunk's first 16 bytes are its header; blocks fill the rest, handed out in
            // address order.
            for (char* b = chunk + CHUNK - size; b >= chunk + 16; b -= size) {
                ((PoolBlock*)b)->next = list;
                list = (PoolBlock*)b;
                ++n;
            }
            pool->free[c] = list;
            pool->len[c] = n;
        }
    }
    PoolBlock* b = pool->free[c];
    pool->free[c] = b->next;
    --pool->len[c];
    return b;
}

/// This thread's list for class `c` is full: it becomes the spare, and the old spare is
/// shared.
__attribute__((noinline)) void rt_pool_spill(size_t c) {
    RtPool* pool = &rt_pool;
    if (pool->spare[c]) {
        pthread_mutex_lock(&shared_mu);
        push_batch(c, pool->spare[c], pool->spare_len[c]);
        pthread_mutex_unlock(&shared_mu);
    }
    pool->spare[c] = pool->free[c];
    pool->spare_len[c] = pool->len[c];
    pool->free[c] = NULL;
    pool->len[c] = 0;
}

/// At a thread's end: its lists to the shared stack.
void rt_pool_thread_exit(void) {
    RtPool* pool = &rt_pool;
    pthread_mutex_lock(&shared_mu);
    for (size_t c = 1; c < CLASSES; ++c) {
        push_batch(c, pool->free[c], pool->len[c]);
        push_batch(c, pool->spare[c], pool->spare_len[c]);
        pool->free[c] = pool->spare[c] = NULL;
        pool->len[c] = pool->spare_len[c] = 0;
    }
    pthread_mutex_unlock(&shared_mu);
}

void* rt_obj_realloc(void* old, size_t size) {
    if (!rt_pool_owns(old)) {
        void* p = realloc(old, size);
        if (!p) rt_out_of_memory();
        return p;
    }
    size_t old_size = rt_pool_class(old) * 16;
    if (size <= old_size) return old;
    void* p = rt_obj_alloc(size);
    memcpy(p, old, old_size);
    rt_obj_free(old);
    return p;
}
