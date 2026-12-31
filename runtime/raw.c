// Raw memory for `unsafe` code (§18): `alloc[T](n)` and `free(p)`.
//
// In an optimised build these are calloc and free. In a debug build (-O0) the compiler calls
// the `_checked` versions instead, which keep a record of every allocation, sorted by
// address, and check each `p[i]` against it:
//
// - each allocation gets 16 bytes of padding on both sides, so a pointer that has wandered
//   just off either end still lands in its record and is caught;
// - freed memory isn't given back to the system at once: its record stays (marked freed)
//   so that a use of it is caught, until 64 MiB of it is waiting;
// - an address in no record is someone else's memory (from C, say) and isn't checked.
//
// The memory is zeroed, so a value read before it's written is 0, in both builds.

#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Noreturn void raw_panic(const AlderLoc* loc, const char* format, long long a, long long b) {
    char msg[200];
    int n = snprintf(msg, sizeof msg, format, a, b);
    alder_panic(msg, n < (int)sizeof msg ? n : (int)sizeof msg - 1, loc);
}

static size_t raw_bytes(int64_t n, int64_t size, const AlderLoc* loc) {
    if (n < 0) raw_panic(loc, "alloc of a negative number of elements (%lld)", (long long)n, 0);
    if (size > 0 && (uint64_t)n > (uint64_t)INT64_MAX / (uint64_t)size)
        raw_panic(loc, "alloc of %lld elements of %lld bytes is too large", (long long)n, (long long)size);
    return (size_t)(n * size);
}

void* alder_raw_alloc(int64_t n, int64_t size, const AlderLoc* loc) {
    size_t bytes = raw_bytes(n, size, loc);
    void* p = calloc(bytes ? bytes : 1, 1);
    if (!p) raw_panic(loc, "out of memory allocating %lld bytes", (long long)bytes, 0);
    return p;
}

void alder_raw_free(void* p) { free(p); }

// ============================================================================
// Debug builds: the record of allocations
// ============================================================================

enum { PAD = 16 };
static const size_t QUARANTINE = (size_t)64 << 20;

typedef struct {
    char* start;  // the padding before the memory
    size_t size;  // memory and padding
    size_t bytes; // the memory asked for
    int live;
} RawBlock;

static RawBlock* blocks;
static size_t block_count, block_cap;
static size_t quarantined;

/// The last block starting at or before `p`, or block_count.
static size_t find_block(const char* p) {
    size_t lo = 0, hi = block_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (blocks[mid].start <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo == 0 ? block_count : lo - 1;
}

static void release_quarantine(void) {
    size_t kept = 0;
    for (size_t i = 0; i < block_count; ++i) {
        if (blocks[i].live)
            blocks[kept++] = blocks[i];
        else
            free(blocks[i].start);
    }
    block_count = kept;
    quarantined = 0;
}

void* alder_raw_alloc_checked(int64_t n, int64_t size, const AlderLoc* loc) {
    size_t bytes = raw_bytes(n, size, loc);
    char* start = calloc(bytes + 2 * PAD, 1);
    if (!start) raw_panic(loc, "out of memory allocating %lld bytes", (long long)bytes, 0);
    if (block_count == block_cap) {
        block_cap = block_cap ? block_cap * 2 : 64;
        blocks = realloc(blocks, block_cap * sizeof *blocks);
        if (!blocks) raw_panic(loc, "out of memory", 0, 0);
    }
    // Sorted by address: usually at the end already.
    size_t at = block_count;
    while (at > 0 && blocks[at - 1].start > start) --at;
    memmove(blocks + at + 1, blocks + at, (block_count - at) * sizeof *blocks);
    blocks[at] = (RawBlock){start, bytes + 2 * PAD, bytes, 1};
    ++block_count;
    return start + PAD;
}

void alder_raw_free_checked(void* p, const AlderLoc* loc) {
    char* c = p;
    size_t i = find_block(c);
    if (i == block_count || c >= blocks[i].start + blocks[i].size)
        raw_panic(loc, "free of a pointer that `alloc` didn't return", 0, 0);
    RawBlock* b = &blocks[i];
    if (c != b->start + PAD)
        raw_panic(loc, "free of a pointer into the middle of an allocation (%lld bytes from its start)",
                  (long long)(c - (b->start + PAD)), 0);
    if (!b->live) raw_panic(loc, "memory freed twice", 0, 0);
    b->live = 0;
    memset(b->start, 0xdd, b->size); // anything still reading it sees garbage, not old values
    quarantined += b->size;
    if (quarantined > QUARANTINE) release_quarantine();
}

void alder_raw_check(void* p, int64_t bytes, const AlderLoc* loc) {
    char* c = p;
    size_t i = find_block(c);
    if (i == block_count || c >= blocks[i].start + blocks[i].size) return; // not ours: can't tell
    RawBlock* b = &blocks[i];
    char* memory = b->start + PAD;
    if (!b->live) raw_panic(loc, "use of memory after it's freed", 0, 0);
    if (c < memory)
        raw_panic(loc, "access %lld bytes before the start of an allocation of %lld bytes", (long long)(memory - c),
                  (long long)b->bytes);
    if (c + bytes > memory + b->bytes)
        raw_panic(loc, "access at byte %lld of an allocation of %lld bytes", (long long)(c - memory),
                  (long long)b->bytes);
}
