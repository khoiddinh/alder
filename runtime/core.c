// The Alder runtime: the small C library every compiled Alder program links against.
//
// Until the standard library is written in Alder (§19), this holds what generated code calls
// directly: heap objects (strings and lists), formatting for `print` and `str()`, `input`, and
// panics, and reference counting.
#include "internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Per-thread state and allocation
// ============================================================================

_Thread_local RtThread rt_thread;

_Noreturn void rt_out_of_memory(void) {
    fflush(stdout);
    fputs("panic: out of memory\n", stderr);
    exit(101);
}

void* rt_malloc(size_t size) {
    void* p = malloc(size ? size : 1);
    if (!p) rt_out_of_memory();
    return p;
}

void* rt_calloc(size_t count, size_t size) {
    void* p = calloc(count ? count : 1, size ? size : 1);
    if (!p) rt_out_of_memory();
    return p;
}

void* rt_realloc(void* old, size_t size) {
    void* p = realloc(old, size ? size : 1);
    if (!p) rt_out_of_memory();
    return p;
}

void rt_count_free(void) { ++rt_thread.frees; }

void* rt_alloc_object(const AlderTypeInfo* type, size_t size) {
    RtThread* t = &rt_thread;
    if (rt_arena) { // in a region: never counted, never tracked, freed with the arena
        // Strings, and objects whose fields are all plain values, have nothing to take apart.
        int keep = type->kind != ALDER_KIND_STRING &&
                   !(type->kind == ALDER_KIND_CLASS && ((const AlderClassInfo*)type)->ref_count == 0);
        AlderObject* obj = rt_arena_alloc(size, keep);
        obj->rc = 1;
        obj->gc_prev = NULL;
        obj->gc_next = NULL;
        obj->type = type;
        obj->flags = ALDER_OBJ_ARENA | ALDER_OBJ_IMMORTAL;
        obj->reserved = 0;
        return obj;
    }
    int gc_tracked = type->flags & ALDER_TYPE_GC;
    if (gc_tracked) rt_gc_before_alloc(t);
    AlderObject* obj = rt_obj_alloc(size);
    obj->rc = 1;
    obj->gc_prev = NULL;
    obj->gc_next = NULL;
    obj->type = type;
    obj->flags = 0;
    obj->reserved = 0;
    if (gc_tracked) rt_gc_track(t, obj);
    ++t->allocs;
    return obj;
}

int64_t alder_alloc_count(void) { return rt_thread.allocs; }
int64_t alder_free_count(void) { return rt_thread.frees; }

void alder_rc_stats(void) {
    alder_gc_collect(); // cycles left at exit aren't leaks
    fflush(stdout);
    int64_t allocs, frees; // this thread's, and those of threads that have ended
    rt_thread_totals(&allocs, &frees);
    allocs += rt_thread.allocs;
    frees += rt_thread.frees;
    fprintf(stderr, "rc-stats: %lld allocated, %lld freed, %lld live\n", (long long)allocs, (long long)frees,
            (long long)(allocs - frees));
}

// ============================================================================
// Reference counting
// ============================================================================

void alder_retain_slow(AlderObject* obj) {
    if (obj->flags & ALDER_OBJ_IMMORTAL) return;
    __atomic_fetch_add(&obj->rc, 1, __ATOMIC_RELAXED); // SHARED
}

void alder_release_slow(AlderObject* obj) {
    if (obj->flags & ALDER_OBJ_IMMORTAL) return;
    // SHARED: freed once no other thread can be reading it (rt_retire).
    if (__atomic_fetch_sub(&obj->rc, 1, __ATOMIC_ACQ_REL) == 1) rt_retire(obj);
}

#define retain rt_retain
#define release rt_release
#define checked_malloc rt_malloc
#define checked_realloc rt_realloc
#define out_of_memory rt_out_of_memory
#define alder_alloc rt_alloc_object

/// Element `i` of a list.
static inline char* element_at(const AlderList* list, int64_t i) {
    return (char*)list->data + i * list->header.type->elem_size;
}

/// Retain the references held by `count` elements starting at `start` (after they've been
/// copied into another list).
static void retain_elements(const AlderList* list, int64_t start, int64_t count) {
    const AlderTypeInfo* elem = list->header.type->elem;
    int64_t refs = rt_ref_count(elem);
    for (int64_t i = start; i < start + count; ++i)
        for (int64_t k = 0; k < refs; ++k) retain(*rt_ref_at(elem, element_at(list, i), k));
}

void alder_free(AlderObject* obj) {
    if (obj->flags & ALDER_OBJ_STACK) { // its memory is the frame's
        rt_free_contents(obj);
        return;
    }
    RtThread* t = &rt_thread;
    ++t->frees;
    if (obj->gc_next) rt_gc_untrack(t, obj);
    rt_free_contents(obj);
    rt_obj_free(obj);
}

void rt_free_contents(AlderObject* obj) {
    if (obj->type->kind == ALDER_KIND_THREAD) {
        rt_thread_free_contents((AlderThread*)obj);
    } else if (obj->type->kind == ALDER_KIND_CHANNEL) {
        rt_channel_free_contents((AlderChannel*)obj);
    } else if (rt_is_object(obj)) {
        rt_object_free_fields(obj);
    } else if (obj->type->kind == ALDER_KIND_MAP || obj->type->kind == ALDER_KIND_SET) {
        rt_map_free_contents((AlderMap*)obj);
    } else if (obj->type->kind == ALDER_KIND_LIST) {
        AlderList* list = (AlderList*)obj;
        const AlderTypeInfo* elem = obj->type->elem;
        int64_t refs = rt_ref_count(elem);
        for (int64_t i = 0; i < list->len; ++i)
            for (int64_t k = 0; k < refs; ++k) release(*rt_ref_at(elem, element_at(list, i), k));
        if (!(obj->flags & ALDER_OBJ_ARENA_DATA)) free(list->data);
        if (obj->flags & ALDER_OBJ_SHARED) // old buffers kept for lock-free readers
            for (void** node = (void**)obj->gc_prev; node;) {
                void** next = node[0];
                free(node[1]);
                free(node);
                node = next;
            }
    }
}

// ---- deep copy ----

/// Maps objects already copied to their copies, so shared structure stays shared.
struct CopyMemo {
    AlderObject** keys;
    AlderObject** values;
    size_t cap; // a power of two; 0 until first used
    size_t count;
};

static size_t memo_slot(const CopyMemo* memo, const AlderObject* key) {
    size_t h = ((uintptr_t)key >> 4) * 0x9E3779B97F4A7C15ull;
    size_t i = h & (memo->cap - 1);
    while (memo->keys[i] && memo->keys[i] != key) i = (i + 1) & (memo->cap - 1);
    return i;
}

static AlderObject* memo_get(const CopyMemo* memo, const AlderObject* key) {
    if (!memo->cap) return NULL;
    size_t i = memo_slot(memo, key);
    return memo->keys[i] ? memo->values[i] : NULL;
}

void rt_memo_put(CopyMemo* memo, AlderObject* key, AlderObject* value) {
    if ((memo->count + 1) * 2 > memo->cap) {
        CopyMemo bigger = {NULL, NULL, memo->cap ? memo->cap * 2 : 16, 0};
        bigger.keys = calloc(bigger.cap, sizeof(AlderObject*));
        bigger.values = calloc(bigger.cap, sizeof(AlderObject*));
        if (!bigger.keys || !bigger.values) out_of_memory();
        for (size_t i = 0; i < memo->cap; ++i)
            if (memo->keys[i]) rt_memo_put(&bigger, memo->keys[i], memo->values[i]);
        free(memo->keys);
        free(memo->values);
        *memo = bigger;
    }
    size_t i = memo_slot(memo, key);
    memo->keys[i] = key;
    memo->values[i] = value;
    ++memo->count;
}

/// `nested` is set for objects reached through another one: those may be reached twice, so
/// they go in the memo. (A flat list copied on its own doesn't need it.)
AlderObject* rt_deep_copy(AlderObject* obj, CopyMemo* memo, int nested) {
    if (!obj) return NULL;                                          // `none`
    if (obj->type->kind == ALDER_KIND_STRING) return rt_share(obj); // immutable: shared
    if (obj->type->kind == ALDER_KIND_THREAD || obj->type->kind == ALDER_KIND_CHANNEL) {
        retain(obj); // a thread or a channel is one thing: a copy refers to the same one
        return obj;
    }
    AlderObject* seen = memo_get(memo, obj);
    if (seen) {
        retain(seen);
        return seen;
    }
    if (rt_is_object(obj)) return rt_object_deep_copy(obj, memo);
    if (obj->type->kind == ALDER_KIND_MAP || obj->type->kind == ALDER_KIND_SET)
        return rt_map_deep_copy((AlderMap*)obj, memo, nested);
    AlderList* list = (AlderList*)obj;
    const AlderTypeInfo* elem = obj->type->elem;
    int64_t size = obj->type->elem_size;
    AlderList* copy = alder_list_new(obj->type, list->len);
    memcpy(copy->data, list->data, (size_t)(list->len * size));
    copy->len = list->len;
    int has_lists = rt_holds_modifiable(elem);
    // Remember this copy before copying what it holds, so a list reached twice is copied once.
    if (nested || has_lists) rt_memo_put(memo, obj, &copy->header);
    if (has_lists) {
        int64_t refs = rt_ref_count(elem);
        for (int64_t i = 0; i < list->len; ++i) {
            for (int64_t k = 0; k < refs; ++k) {
                AlderObject** slot = rt_ref_at(elem, (char*)copy->data + i * size, k);
                *slot = rt_deep_copy(*slot, memo, 1); // a view's start and length are kept as they are
            }
        }
    } else if (rt_copying_out) { // strings, out of a region
        int64_t refs = rt_ref_count(elem);
        for (int64_t i = 0; i < copy->len; ++i)
            for (int64_t k = 0; k < refs; ++k) {
                AlderObject** slot = rt_ref_at(elem, (char*)copy->data + i * size, k);
                *slot = rt_share(*slot);
            }
    } else {
        retain_elements(copy, 0, copy->len);
    }
    return &copy->header;
}

AlderObject* alder_deep_copy(AlderObject* obj) {
    CopyMemo memo = {NULL, NULL, 0, 0};
    // A copy is made in normal memory, even in a region (that's how a value leaves one).
    RtArena* region = rt_arena;
    int copying_out = rt_copying_out;
    rt_arena = NULL;
    rt_copying_out = copying_out || region != NULL;
    rt_gc_pause(); // a copy holds its original's references, uncounted, until they're copied too
    AlderObject* copy = rt_deep_copy(obj, &memo, 0);
    rt_gc_resume();
    rt_arena = region;
    rt_copying_out = copying_out;
    free(memo.keys);
    free(memo.values);
    return copy;
}

/// Whether nothing but the caller's one reference can reach `obj` or anything it holds that
/// could be modified (strings can't be, so they don't count).
int rt_deeply_unique(const AlderObject* obj) {
    if (!obj) return 1; // `none`
    if (obj->type->kind == ALDER_KIND_STRING) return 1;
    if (obj->type->kind == ALDER_KIND_THREAD || obj->type->kind == ALDER_KIND_CHANNEL) return 0;
    if (obj->rc != 1 || (obj->flags & (RT_SLOW_FLAGS | ALDER_OBJ_FROZEN))) return 0;
    if (rt_is_object(obj)) return rt_object_deeply_unique(obj);
    if (obj->type->kind == ALDER_KIND_MAP || obj->type->kind == ALDER_KIND_SET)
        return rt_map_deeply_unique((const AlderMap*)obj);
    const AlderList* list = (const AlderList*)obj;
    const AlderTypeInfo* elem = obj->type->elem;
    if (rt_holds_modifiable(elem))
        for (int64_t i = 0; i < list->len; ++i)
            for (int64_t k = 0; k < rt_ref_count(elem); ++k)
                if (!rt_deeply_unique(*rt_ref_at(elem, element_at(list, i), k))) return 0;
    return 1;
}

AlderObject* alder_take_or_copy(AlderObject* obj) {
    if (rt_deeply_unique(obj)) return obj;
    AlderObject* copy = alder_deep_copy(obj);
    release(obj);
    return copy;
}

void rt_freeze(AlderObject* obj) {
    if (!obj) return;                                 // `none`
    if (obj->type->kind == ALDER_KIND_STRING) return; // already unmodifiable
    if (obj->type->kind == ALDER_KIND_THREAD || obj->type->kind == ALDER_KIND_CHANNEL) return;
    if (obj->flags & ALDER_OBJ_FROZEN) return; // done already (objects can form cycles)
    obj->flags |= ALDER_OBJ_FROZEN;
    if (rt_is_object(obj)) {
        rt_object_freeze(obj);
        return;
    }
    if (obj->type->kind == ALDER_KIND_MAP || obj->type->kind == ALDER_KIND_SET) {
        rt_map_freeze((AlderMap*)obj);
        return;
    }
    const AlderList* list = (const AlderList*)obj;
    const AlderTypeInfo* elem = obj->type->elem;
    if (rt_holds_modifiable(elem))
        for (int64_t i = 0; i < list->len; ++i)
            for (int64_t k = 0; k < rt_ref_count(elem); ++k) rt_freeze(*rt_ref_at(elem, element_at(list, i), k));
}

AlderObject* alder_freeze(AlderObject* obj) {
    if (!obj || obj->flags & ALDER_OBJ_IMMORTAL) return obj; // `none`, or a constant: never modified
    obj = alder_take_or_copy(obj);
    rt_freeze(obj);
    return obj;
}

// ============================================================================
// Panics
// ============================================================================

/// Stop the program: a bug, not an error that can be handled. Exit code 101.
_Thread_local const AlderLoc* alder_std_caller;

_Noreturn void alder_panic(const char* msg, int64_t len, const AlderLoc* loc) {
    fflush(stdout);
    if (!loc) { // found by the runtime, away from any line of the program
        fprintf(stderr, "panic: %.*s\n", (int)len, msg);
        exit(101);
    }
    const AlderLoc* at = loc->std && alder_std_caller ? alder_std_caller : loc;
    fprintf(stderr, "panic: %.*s\n  at %s (%s:%d)\n", (int)len, msg, at->fn, at->file, at->line);
    if (at != loc) fprintf(stderr, "  in the standard library's %s (%s:%d)\n", loc->fn, loc->file, loc->line);
    rt_print_trace(at);
    exit(101);
}

static _Noreturn void panicf(const AlderLoc* loc, const char* format, int64_t a, int64_t b, int64_t c) {
    char msg[160];
    int n = snprintf(msg, sizeof msg, format, (long long)a, (long long)b, (long long)c);
    alder_panic(msg, n < (int)sizeof msg ? n : (int)sizeof msg - 1, loc);
}

_Noreturn void alder_panic_index(int64_t index, int64_t len, const char* what, const AlderLoc* loc) {
    char format[96];
    snprintf(format, sizeof format, "index %%lld out of range for %s of length %%lld", what);
    panicf(loc, format, index, len, 0);
}

_Noreturn void alder_panic_view(int64_t index, int64_t view_len, int64_t list_len, const AlderLoc* loc) {
    if (index < 0 || index >= view_len) alder_panic_index(index, view_len, "view", loc);
    panicf(loc, "index %lld of a view is past the end of its list, which has shrunk to length %lld", index, list_len,
           0);
}

// ============================================================================
// Numbers
// ============================================================================

int64_t alder_pow_i64(int64_t base, int64_t exp, const AlderLoc* loc) {
    if (exp < 0) {
        static const char msg[] = "pow on integers needs a non-negative exponent";
        alder_panic(msg, sizeof msg - 1, loc);
    }
    uint64_t result = 1, b = (uint64_t)base; // wraps on overflow, like the other operators (§17)
    for (uint64_t e = (uint64_t)exp; e; e >>= 1) {
        if (e & 1) result *= b;
        b *= b;
    }
    return (int64_t)result;
}

// ============================================================================
// Strings
// ============================================================================

const AlderTypeInfo alder_string_type = {"string", ALDER_KIND_STRING, 0, 0, NULL, 0, 0};

static int is_continuation(unsigned char c) { return (c & 0xC0) == 0x80; }

static int64_t count_chars(const char* data, int64_t len) {
    int64_t chars = 0;
    for (int64_t i = 0; i < len; ++i) chars += !is_continuation((unsigned char)data[i]);
    return chars;
}

static AlderString* str_alloc(int64_t len) {
    AlderString* s = alder_alloc(&alder_string_type, sizeof(AlderString) + (size_t)len + 1);
    s->len = len;
    s->data[len] = '\0';
    return s;
}

AlderString* alder_str_new(const char* data, int64_t len) {
    AlderString* s = str_alloc(len);
    memcpy(s->data, data, (size_t)len);
    s->chars = count_chars(data, len);
    return s;
}

AlderString* alder_str_concat(const AlderString* a, const AlderString* b) {
    AlderString* s = str_alloc(a->len + b->len);
    memcpy(s->data, a->data, (size_t)a->len);
    memcpy(s->data + a->len, b->data, (size_t)b->len);
    s->chars = a->chars + b->chars;
    return s;
}

/// `a` followed by `len` bytes at `data` (`chars` characters), which aren't in `a`. Only the
/// caller can see `a`, so it may change in place: strings are values, and nothing can tell. A
/// string grown this way keeps room to spare (log2 of its capacity, in bytes after the fields
/// and including the NUL, is in the header's `reserved`), so building a string by repeated
/// `+=` takes linear time, as in CPython.
static AlderString* str_append_bytes(AlderString* a, const char* data, int64_t len, int64_t chars) {
    if (len == 0) return a;
    int64_t a_len = a->len;
    if (a->header.rc != 1 || (a->header.flags & (RT_SLOW_FLAGS | ALDER_OBJ_FROZEN))) {
        AlderString* s = str_alloc(a_len + len);
        memcpy(s->data, a->data, (size_t)a_len);
        memcpy(s->data + a_len, data, (size_t)len);
        s->chars = a->chars + chars;
        rt_release(&a->header);
        return s;
    }
    uint64_t capacity = a->header.reserved ? (uint64_t)1 << a->header.reserved : (uint64_t)a_len + 1;
    uint64_t needed = (uint64_t)(a_len + len) + 1;
    if (needed > capacity) {
        unsigned shift = 4;
        while (((uint64_t)1 << shift) < needed) ++shift;
        a = rt_obj_realloc(a, sizeof(AlderString) + ((size_t)1 << shift));
        a->header.reserved = shift;
    }
    memcpy(a->data + a_len, data, (size_t)len);
    a->len = a_len + len;
    a->chars += chars;
    a->data[a->len] = '\0';
    return a;
}

AlderString* alder_str_append(AlderString* a, const AlderString* b) {
    // `s += s` can't reach here with one reference to `s`, but stay safe: b's text moves if
    // `a` is reallocated.
    if (a == b) {
        AlderString* s = alder_str_concat(a, b);
        rt_release(&a->header);
        return s;
    }
    return str_append_bytes(a, b->data, b->len, b->chars);
}

int8_t alder_str_eq(const AlderString* a, const AlderString* b) {
    return a == b || (a->len == b->len && memcmp(a->data, b->data, (size_t)a->len) == 0);
}

/// Byte order, which for UTF-8 is also code point order (as Python compares).
int64_t alder_str_cmp(const AlderString* a, const AlderString* b) {
    int64_t n = a->len < b->len ? a->len : b->len;
    int c = memcmp(a->data, b->data, (size_t)n);
    if (c != 0) return c < 0 ? -1 : 1;
    return a->len < b->len ? -1 : a->len > b->len ? 1 : 0;
}

int8_t alder_str_contains(const AlderString* needle, const AlderString* haystack) {
    if (needle->len == 0) return 1;
    if (needle->len > haystack->len) return 0;
    const char* end = haystack->data + (haystack->len - needle->len);
    for (const char* p = haystack->data; p <= end; ++p) {
        p = memchr(p, needle->data[0], (size_t)(end - p + 1));
        if (!p) return 0;
        if (memcmp(p, needle->data, (size_t)needle->len) == 0) return 1;
    }
    return 0;
}

/// The byte offset of code point `index` (0 <= index <= chars).
static int64_t byte_offset(const AlderString* s, int64_t index) {
    if (s->len == s->chars) return index; // ASCII
    int64_t seen = -1;
    for (int64_t i = 0; i < s->len; ++i) {
        if (!is_continuation((unsigned char)s->data[i]) && ++seen == index) return i;
    }
    return s->len;
}

/// One-character strings for ASCII, made once at startup, so `s[i]` on ASCII text allocates
/// nothing. (Same layout as AlderString, with the text's size fixed.)
typedef struct {
    AlderObject header;
    int64_t len;
    int64_t chars;
    char data[2];
} AlderChar;

// Not `static`: an optimised program inlines `alder_str_index` and reads it directly.
AlderChar alder_ascii_chars[128];

__attribute__((constructor)) static void init_ascii_chars(void) {
    for (int c = 0; c < 128; ++c) {
        AlderChar* s = &alder_ascii_chars[c];
        s->header.rc = 1;
        s->header.type = &alder_string_type;
        s->header.flags = ALDER_OBJ_IMMORTAL;
        s->len = 1;
        s->chars = 1;
        s->data[0] = (char)c;
        s->data[1] = '\0';
    }
}

static AlderString* ascii_char(unsigned char c) { return (AlderString*)&alder_ascii_chars[c]; }

__attribute__((noinline)) static AlderString* str_index_slow(const AlderString* s, int64_t index, const AlderLoc* loc) {
    int64_t i = index < 0 ? index + s->chars : index;
    if (i < 0 || i >= s->chars) alder_panic_index(index, s->chars, "string", loc);
    int64_t begin = byte_offset(s, i);
    if ((unsigned char)s->data[begin] < 128) return ascii_char((unsigned char)s->data[begin]);
    int64_t end = begin + 1;
    while (end < s->len && is_continuation((unsigned char)s->data[end])) ++end;
    return alder_str_new(s->data + begin, end - begin);
}

AlderString* alder_str_index(const AlderString* s, int64_t index, const AlderLoc* loc) {
    // ASCII text (every byte a character) at a valid, non-negative index: small enough to be
    // inlined into an optimised program.
    if (__builtin_expect(s->len == s->chars && (uint64_t)index < (uint64_t)s->len, 1))
        return ascii_char((unsigned char)s->data[index]);
    return str_index_slow(s, index, loc);
}

int64_t alder_str_ord(const AlderString* s, const AlderLoc* loc) {
    if (s->chars != 1) {
        char msg[96];
        int n = snprintf(msg, sizeof msg, "`ord` needs a string of one character, but this one has %lld",
                         (long long)s->chars);
        alder_panic(msg, n, loc);
    }
    unsigned char lead = (unsigned char)s->data[0];
    if (lead < 0x80) return lead;
    int width = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    int64_t code = lead & (0xFF >> (width + 1));
    for (int k = 1; k < width; ++k) code = (code << 6) | ((unsigned char)s->data[k] & 0x3F);
    return code;
}

AlderString* alder_str_chr(int64_t c, const AlderLoc* loc) {
    if (c >= 0 && c < 128) return ascii_char((unsigned char)c);
    char buf[4];
    int64_t n;
    if (c < 0 || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) {
        char msg[96];
        int len = snprintf(msg, sizeof msg, "`chr(%lld)`: there's no character with that code", (long long)c);
        alder_panic(msg, len, loc);
    } else if (c < 0x800) {
        buf[0] = (char)(0xC0 | (c >> 6));
        buf[1] = (char)(0x80 | (c & 0x3F));
        n = 2;
    } else if (c < 0x10000) {
        buf[0] = (char)(0xE0 | (c >> 12));
        buf[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (c & 0x3F));
        n = 3;
    } else {
        buf[0] = (char)(0xF0 | (c >> 18));
        buf[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((c >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (c & 0x3F));
        n = 4;
    }
    return alder_str_new(buf, n);
}

/// `count` code points from `start`; the caller has already clamped both to the string.
AlderString* alder_str_substr(const AlderString* s, int64_t start, int64_t count) {
    int64_t begin = byte_offset(s, start);
    int64_t end = byte_offset(s, start + count);
    return alder_str_new(s->data + begin, end - begin);
}

AlderString* alder_input(const AlderString* prompt) {
    if (prompt) fwrite(prompt->data, 1, (size_t)prompt->len, stdout);
    fflush(stdout);
    AlderBuf line;
    alder_buf_init(&line);
    int c;
    while ((c = getchar()) != EOF && c != '\n') {
        char ch = (char)c;
        alder_buf_lit(&line, &ch, 1);
    }
    if (line.len > 0 && line.data[line.len - 1] == '\r') --line.len; // Windows line endings
    return alder_buf_to_string(&line);
}

// ============================================================================
// Lists
// ============================================================================

/// Room for a list's elements: in the arena for a list in the only running region (a list of
/// an outer region could otherwise grow into an inner one's arena, freed too soon).
static void* list_buffer(AlderList* list, size_t bytes) {
    if ((list->header.flags & ALDER_OBJ_ARENA) && rt_arena_single()) {
        list->header.flags |= ALDER_OBJ_ARENA_DATA;
        return rt_arena_alloc(bytes, 0);
    }
    list->header.flags &= ~(uint32_t)ALDER_OBJ_ARENA_DATA;
    return checked_malloc(bytes);
}

AlderList* alder_list_new(const AlderTypeInfo* type, int64_t cap) {
    AlderList* list = alder_alloc(type, sizeof(AlderList));
    list->len = 0;
    list->cap = cap;
    list->data = list_buffer(list, (size_t)(cap * type->elem_size));
    return list;
}

void alder_list_init_stack(AlderList* list, const AlderTypeInfo* type, int64_t cap) {
    AlderObject* obj = &list->header;
    obj->rc = 1;
    obj->gc_prev = NULL;
    obj->gc_next = NULL;
    obj->type = type;
    obj->flags = ALDER_OBJ_STACK;
    obj->reserved = 0;
    list->len = 0;
    list->cap = cap;
    list->data = checked_malloc((size_t)(cap * type->elem_size));
}

/// Make room for at least `min_cap` elements (generated code calls this when a list is full).
void alder_list_grow(AlderList* list, int64_t min_cap) {
    rt_lock_if_shared((AlderObject*)list, 1);
    if (list->cap >= min_cap) return;
    int64_t cap = list->cap < 4 ? 4 : list->cap * 2;
    if (cap < min_cap) cap = min_cap;
    size_t size = (size_t)list->header.type->elem_size;
    if (list->header.flags & ALDER_OBJ_ARENA) { // in a region: a new buffer, the old one left to the arena
        void* old = list->data;
        int old_in_arena = list->header.flags & ALDER_OBJ_ARENA_DATA;
        void* fresh = list_buffer(list, (size_t)cap * size);
        memcpy(fresh, old, (size_t)list->len * size);
        if (!old_in_arena) free(old);
        list->data = fresh;
    } else if ((list->header.flags & ALDER_OBJ_SHARED) && list->data) {
        // Lock-free readers may still be reading the old buffer (they'll see the version change
        // and read again): it's kept, in a chain on the list (`gc_prev`, which a shared object
        // doesn't use), until the list goes.
        void* fresh = checked_malloc((size_t)cap * size);
        memcpy(fresh, list->data, (size_t)list->len * size);
        void** node = checked_malloc(2 * sizeof(void*));
        node[0] = list->header.gc_prev;
        node[1] = list->data;
        list->header.gc_prev = (AlderObject*)node;
        list->data = fresh;
        __atomic_thread_fence(__ATOMIC_RELEASE); // the new buffer before the length that needs it
    } else {
        list->data = checked_realloc(list->data, (size_t)cap * size);
    }
    list->cap = cap;
}

AlderList* alder_list_copy_range(const AlderList* list, int64_t start, int64_t count) {
    rt_lock_if_shared((AlderObject*)list, 0);
    int64_t size = list->header.type->elem_size;
    AlderList* copy = alder_list_new(list->header.type, count);
    memcpy(copy->data, (const char*)list->data + start * size, (size_t)(count * size));
    copy->len = count;
    retain_elements(copy, 0, count);
    return copy;
}

AlderList* alder_list_concat(const AlderList* a, const AlderList* b) {
    rt_lock_if_shared((AlderObject*)a, 0);
    rt_lock_if_shared((AlderObject*)b, 0);
    int64_t size = a->header.type->elem_size;
    AlderList* list = alder_list_new(a->header.type, a->len + b->len);
    memcpy(list->data, a->data, (size_t)(a->len * size));
    memcpy((char*)list->data + a->len * size, b->data, (size_t)(b->len * size));
    list->len = a->len + b->len;
    retain_elements(list, 0, list->len);
    return list;
}

/// Append `count` elements of `src` starting at `start` (`xs += ys`). `src` may be `dst`.
void alder_list_extend(AlderList* dst, const AlderList* src, int64_t start, int64_t count) {
    rt_lock_if_shared((AlderObject*)dst, 1);
    rt_lock_if_shared((AlderObject*)src, 0);
    int64_t size = dst->header.type->elem_size;
    alder_list_grow(dst, dst->len + count); // may move src's data when src == dst, so read it after
    memmove((char*)dst->data + dst->len * size, (const char*)src->data + start * size, (size_t)(count * size));
    retain_elements(dst, dst->len, count);
    if (dst->header.flags & ALDER_OBJ_SHARED) { // what a shared list holds is shared too
        const AlderTypeInfo* elem = dst->header.type->elem;
        for (int64_t i = dst->len; i < dst->len + count; ++i)
            for (int64_t k = 0; k < rt_ref_count(elem); ++k)
                alder_share(*rt_ref_at(elem, (char*)dst->data + i * size, k));
    }
    dst->len += count;
}

/// Remove the element at `index` (already checked), moving the rest down. The caller takes over
/// the removed element's reference.
void alder_list_truncate(AlderList* list, int64_t n) {
    rt_lock_if_shared((AlderObject*)list, 1);
    const AlderTypeInfo* elem = list->header.type->elem;
    int64_t refs = rt_ref_count(elem);
    int64_t len = list->len;
    list->len = n; // first, so a release that runs a `__del__`-like path sees a consistent list
    for (int64_t i = n; i < len; ++i)
        for (int64_t k = 0; k < refs; ++k) release(*rt_ref_at(elem, element_at(list, i), k));
}

// ============================================================================
// Formatting
// ============================================================================

void alder_buf_init(AlderBuf* buf) {
    buf->data = buf->small; // short text (most of it) needs no allocation
    buf->len = 0;
    buf->cap = (int64_t)sizeof buf->small;
}

static void buf_free(AlderBuf* buf) {
    if (buf->data != buf->small) free(buf->data);
}

__attribute__((noinline)) static void buf_grow(AlderBuf* buf, int64_t extra) {
    int64_t cap = buf->cap * 2;
    while (cap < buf->len + extra) cap *= 2;
    if (buf->data == buf->small) {
        char* data = checked_realloc(NULL, (size_t)cap);
        memcpy(data, buf->small, (size_t)buf->len);
        buf->data = data;
    } else {
        buf->data = checked_realloc(buf->data, (size_t)cap);
    }
    buf->cap = cap;
}

static inline void buf_reserve(AlderBuf* buf, int64_t extra) {
    if (__builtin_expect(buf->len + extra > buf->cap, 0)) buf_grow(buf, extra);
}

void alder_buf_lit(AlderBuf* buf, const char* s, int64_t len) {
    buf_reserve(buf, len);
    memcpy(buf->data + buf->len, s, (size_t)len);
    buf->len += len;
}

static void buf_cstr(AlderBuf* buf, const char* s) { alder_buf_lit(buf, s, (int64_t)strlen(s)); }

/// The decimal digits of `v`, written backwards from `end`; returns where they start.
static char* format_u64(uint64_t v, char* end) {
    static const char pairs[] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
                                "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
                                "8081828384858687888990919293949596979899";
    char* p = end;
    while (v >= 100) {
        unsigned k = (unsigned)(v % 100) * 2;
        v /= 100;
        *--p = pairs[k + 1];
        *--p = pairs[k];
    }
    if (v >= 10) {
        *--p = pairs[v * 2 + 1];
        *--p = pairs[v * 2];
    } else {
        *--p = (char)('0' + v);
    }
    return p;
}

void alder_buf_i64(AlderBuf* buf, int64_t v) {
    char text[24];
    char* end = text + sizeof text;
    uint64_t magnitude = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    char* p = format_u64(magnitude, end);
    if (v < 0) *--p = '-';
    alder_buf_lit(buf, p, end - p);
}

void alder_buf_u64(AlderBuf* buf, uint64_t v) {
    char text[24];
    char* end = text + sizeof text;
    char* p = format_u64(v, end);
    alder_buf_lit(buf, p, end - p);
}

void alder_buf_bool(AlderBuf* buf, int8_t v) { buf_cstr(buf, v ? "true" : "false"); }

/// Format a float the way Python's repr does: the shortest digits that read back as the same
/// value, written positionally when the exponent is in [-4, 16) and in scientific notation
/// otherwise; whole numbers keep a ".0".
static void format_float(double v, int single, char* out, size_t size) {
    if (isnan(v)) {
        snprintf(out, size, "nan");
        return;
    }
    if (isinf(v)) {
        snprintf(out, size, v < 0 ? "-inf" : "inf");
        return;
    }
    if (v == 0) {
        snprintf(out, size, signbit(v) ? "-0.0" : "0.0");
        return;
    }
    char buf[40];
    int maxDigits = single ? 9 : 17;
    for (int p = 1; p <= maxDigits; ++p) {
        snprintf(buf, sizeof buf, "%.*e", p - 1, v);
        double back = strtod(buf, NULL);
        if (single ? (float)back == (float)v : back == v) break;
    }
    // buf is "-d.ddde+XX": split it into sign, digits and exponent.
    const char* s = buf;
    int negative = *s == '-';
    if (negative) ++s;
    char digits[40];
    int n = 0;
    for (; *s && *s != 'e'; ++s)
        if (*s != '.') digits[n++] = *s;
    while (n > 1 && digits[n - 1] == '0') --n; // trailing zeros
    digits[n] = '\0';
    int exp = atoi(s + 1);

    char* o = out;
    char* end = out + size - 1;
#define PUT(c)                   \
    do {                         \
        if (o < end) *o++ = (c); \
    } while (0)
    if (negative) PUT('-');
    if (exp >= -4 && exp < 16) {
        if (exp >= 0) {
            for (int i = 0; i <= exp; ++i) PUT(i < n ? digits[i] : '0');
            PUT('.');
            if (n > exp + 1)
                for (int i = exp + 1; i < n; ++i) PUT(digits[i]);
            else
                PUT('0');
        } else {
            PUT('0');
            PUT('.');
            for (int i = 0; i < -exp - 1; ++i) PUT('0');
            for (int i = 0; i < n; ++i) PUT(digits[i]);
        }
    } else {
        PUT(digits[0]);
        if (n > 1) {
            PUT('.');
            for (int i = 1; i < n; ++i) PUT(digits[i]);
        }
        char e[8];
        snprintf(e, sizeof e, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        for (char* c = e; *c; ++c) PUT(*c);
    }
#undef PUT
    *o = '\0';
}

void alder_buf_f64(AlderBuf* buf, double v) {
    char text[64];
    format_float(v, 0, text, sizeof text);
    buf_cstr(buf, text);
}

void alder_buf_f32(AlderBuf* buf, float v) {
    char text[64];
    format_float(v, 1, text, sizeof text);
    buf_cstr(buf, text);
}

void alder_buf_str(AlderBuf* buf, const AlderString* s) { alder_buf_lit(buf, s->data, s->len); }

/// A string as Python's repr shows it inside a list: quoted, with escapes.
void alder_buf_str_repr(AlderBuf* buf, const AlderString* s) {
    int hasSingle = memchr(s->data, '\'', (size_t)s->len) != NULL;
    int hasDouble = memchr(s->data, '"', (size_t)s->len) != NULL;
    char quote = hasSingle && !hasDouble ? '"' : '\'';
    alder_buf_lit(buf, &quote, 1);
    for (int64_t i = 0; i < s->len; ++i) {
        unsigned char c = (unsigned char)s->data[i];
        if (c == '\\' || c == (unsigned char)quote) {
            char esc[2] = {'\\', (char)c};
            alder_buf_lit(buf, esc, 2);
        } else if (c == '\n') {
            buf_cstr(buf, "\\n");
        } else if (c == '\r') {
            buf_cstr(buf, "\\r");
        } else if (c == '\t') {
            buf_cstr(buf, "\\t");
        } else if (c < 0x20 || c == 0x7F) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\x%02x", c);
            buf_cstr(buf, esc);
        } else {
            alder_buf_lit(buf, (const char*)&c, 1);
        }
    }
    alder_buf_lit(buf, &quote, 1);
}

/// Write the text and a newline to stdout, and free the buffer.
void alder_buf_print_line(AlderBuf* buf) {
    alder_buf_lit(buf, "\n", 1);
    fwrite(buf->data, 1, (size_t)buf->len, stdout);
    buf_free(buf);
    alder_buf_init(buf);
}

/// Panic with the buffer's text as the message.
_Noreturn void rt_panic_buf(AlderBuf* buf, const AlderLoc* loc) { alder_panic(buf->data, buf->len, loc); }

/// The text as a new string, and free the buffer.
AlderString* alder_buf_to_string(AlderBuf* buf) {
    AlderString* s = alder_str_new(buf->data, buf->len);
    buf_free(buf);
    alder_buf_init(buf);
    return s;
}

/// `s += <text built in buf>`: `a` followed by the buffer's text; frees the buffer.
AlderString* alder_str_append_buf(AlderString* a, AlderBuf* buf) {
    AlderString* s = str_append_bytes(a, buf->data, buf->len, count_chars(buf->data, buf->len));
    buf_free(buf);
    alder_buf_init(buf);
    return s;
}
