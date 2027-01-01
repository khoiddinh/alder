// The Alder runtime's data layout and entry points.
//
// Generated code builds and reads these structures directly (IRGen declares matching LLVM
// types), so a change here must be mirrored in src/codegen/IRGenHeap.cpp.
#ifndef ALDER_RT_H
#define ALDER_RT_H

#include <stdint.h>

// ---- types ----

enum {
    ALDER_KIND_STRING = 1,
    ALDER_KIND_LIST = 2,
    ALDER_KIND_VIEW = 3, // only as a list's element type: {list*, start, len}
    ALDER_KIND_MAP = 4,
    ALDER_KIND_SET = 5,
    ALDER_KIND_CLASS = 6,     // a class instance; its type info is an AlderClassInfo
    ALDER_KIND_INTERFACE = 7, // only as an element type: {object*, itable*}, the object's own type says the rest
    ALDER_KIND_STRUCT = 8,    // only as an element type: a value holding several references; an AlderClassInfo
    ALDER_KIND_THREAD = 9,    // a thread handle: `elem_size`/`elem` describe its result (§22)
    ALDER_KIND_CHANNEL = 10,  // a channel: `elem_size`/`elem` describe its values (§22)
};

/// How a map's keys (or a set's elements) are hashed, compared and printed.
enum {
    ALDER_KEY_INT = 1,  // signed, key_size bytes
    ALDER_KEY_UINT = 2, // unsigned, key_size bytes
    ALDER_KEY_FLOAT = 3,
    ALDER_KEY_BOOL = 4,
    ALDER_KEY_STRING = 5, // an AlderString*, counted
};

enum {
    ALDER_TYPE_ORDERED = 1u << 0, // maps and sets: a B-tree sorted by key, not a hash table
    ALDER_TYPE_GC = 1u << 1,      // objects of this type can be part of a cycle: the cycle collector tracks them (§15)
};

/// Describes one heap type. Every object points at its type's info. Generated code emits one
/// for each list type it uses; strings share `alder_string_type`.
typedef struct AlderTypeInfo {
    const char* name; // as written in Alder: "list[int]"
    uint32_t kind;    // ALDER_KIND_*
    uint32_t flags;   // ALDER_TYPE_*
    int64_t elem_size; // lists: bytes per element; maps: bytes per value; sets: 0
    // Lists: the element type when elements hold a counted reference, else NULL (maps: the same
    // for values). Such an element starts with its object pointer (a string, a list, a map or set,
    // or a view's list), or for ALDER_KIND_STRUCT holds them at the info's `ref_offsets`. A null
    // reference is `none`.
    const struct AlderTypeInfo* elem;
    uint32_t key_kind; // maps and sets: ALDER_KEY_*
    uint32_t key_size; // maps and sets: bytes per key (1 to 8)
} AlderTypeInfo;

// ---- objects ----

struct AlderObject;
struct AlderString;

/// The type info of a class (ALDER_KIND_CLASS). Generated code emits one per class, followed
/// by the class's vtable: the address of each instance method, base class methods first.
/// A struct element (ALDER_KIND_STRUCT) uses the same layout, with the hooks NULL and offsets
/// relative to the element.
typedef struct AlderClassInfo {
    AlderTypeInfo base;          // `elem_size` is the object's size, header included
    int64_t ref_count;           // fields holding a counted reference (an interface field's object counts)
    const int64_t* ref_offsets;  // their byte offsets in the object
    struct AlderObject* (*copy)(struct AlderObject*);  // `__copy__`, or NULL for the default deep copy
    struct AlderString* (*str)(struct AlderObject*);   // `__str__`, or NULL to print `<Name object>`
    void (*drop)(struct AlderObject*); // runs `__del__` (the class's, then its bases'), or NULL if none has one
} AlderClassInfo;

enum {
    ALDER_OBJ_ARENA = 1u << 0,    // allocated in a region (§20)
    ALDER_OBJ_SHARED = 1u << 1,   // reachable from more than one thread: atomic counts (§22)
    ALDER_OBJ_FROZEN = 1u << 2,   // deeply unmodifiable (§8)
    ALDER_OBJ_IMMORTAL = 1u << 3, // static data (literals, constants): never counted or freed
    ALDER_OBJ_ARENA_DATA = 1u << 4, // a list in a region whose elements are in its arena too
    // 1u << 5 is a temporary mark of the thread handover walk (thread.c)
    ALDER_OBJ_DROPPED = 1u << 6, // its `__del__` has run
    ALDER_OBJ_STACK = 1u << 7,   // in a function's stack frame (§23): taken apart, not freed, at a count of zero
};

/// The header at the start of every heap object (40 bytes).
typedef struct AlderObject {
    int64_t rc;                  // reference count (§8)
    struct AlderObject* gc_prev; // cycle collector's list of possibly-cyclic objects (§15)
    struct AlderObject* gc_next;
    const AlderTypeInfo* type;
    uint32_t flags;    // ALDER_OBJ_*
    uint32_t reserved; // a tracked object's generation (gc.c); a string's capacity
} AlderObject;

/// Immutable UTF-8 text, in one allocation. `data` is followed by a NUL for C interop.
typedef struct AlderString {
    AlderObject header;
    int64_t len;   // bytes
    int64_t chars; // code points; equal to len for ASCII text, which makes indexing O(1)
    char data[];
} AlderString;

/// A growable list. Elements are stored inline, `elem_size` bytes each.
typedef struct AlderList {
    AlderObject header;
    int64_t len;
    int64_t cap;
    void* data;
} AlderList;

/// A map or set. Unordered ones are a hash table: entries in insertion order, found through an
/// open-addressing index. Ordered ones are a B-tree. Keys and values are stored inline.
typedef struct AlderMap {
    AlderObject header;
    int64_t len;
    int64_t version; // changes when a key is added or removed: loops check it at each step
    // Hash table
    int64_t used;      // entries used, removed ones included
    int64_t entry_cap; // entries allocated
    int64_t index_cap; // index slots: a power of two, or 0 before the first insert
    int64_t* index;    // entry numbers (low 40 bits) and 23 bits of their hash; -1 for an empty slot
    char* entries;     // {hash, key, value} each; a hash of 0 marks a removed entry
    // B-tree
    struct AlderBNode* root;
    // The last key found, so `m[k] = m.get(k, 0) + 1` and `m[k] += 1` search once: valid
    // while `version` is `cached_version` (no key added or removed since, so nothing moved).
    int64_t cached_version;
    char* cached_key; // the key's slot in the map, or NULL
    char* cached_slot; // what find_slot returned for it
    uint64_t cached_summary; // for a string key, its summary: a short key is matched without reading it
} AlderMap;

/// A loop's position in a map or set. Generated code keeps it on the stack.
typedef struct AlderMapIter {
    int64_t version;
    int64_t pos;   // hash table: the next entry to look at
    uint64_t last; // B-tree: the key last given (its bytes), once `pos` is 1
} AlderMapIter;

/// Where a panic happened. Generated code emits one constant per call site that can panic.
typedef struct AlderLoc {
    const char* fn;
    const char* file;
    int32_t line;
    int32_t std; // in the standard library: reported at `alder_std_caller`
} AlderLoc;

/// Where the program last called into the standard library (set by generated code), so a
/// panic inside it is reported at the program's line.
extern _Thread_local const AlderLoc* alder_std_caller;

/// Text being formatted for `print` or `str()`. Generated code keeps it on the stack.
typedef struct AlderBuf {
    char* data; // `small` until the text outgrows it
    int64_t len;
    int64_t cap;
    char small[64];
} AlderBuf;

extern const AlderTypeInfo alder_string_type;

// ---- panics ----
_Noreturn void alder_panic(const char* msg, int64_t len, const AlderLoc* loc);
_Noreturn void alder_panic_index(int64_t index, int64_t len, const char* what, const AlderLoc* loc);
_Noreturn void alder_panic_view(int64_t index, int64_t view_len, int64_t list_len, const AlderLoc* loc);

// ---- numbers ----
int64_t alder_pow_i64(int64_t base, int64_t exp, const AlderLoc* loc);

// ---- strings ----
AlderString* alder_str_new(const char* data, int64_t len);
AlderString* alder_str_concat(const AlderString* a, const AlderString* b);
/// `a + b` for `a += b`: takes over the caller's reference to `a`, and appends in place when
/// that is the only one. Returns a reference the caller owns.
AlderString* alder_str_append(AlderString* a, const AlderString* b);
int8_t alder_str_eq(const AlderString* a, const AlderString* b);
int64_t alder_str_cmp(const AlderString* a, const AlderString* b);
/// `needle in haystack`: whether `needle` occurs in `haystack` (the empty string always does).
int8_t alder_str_contains(const AlderString* needle, const AlderString* haystack);
AlderString* alder_str_index(const AlderString* s, int64_t index, const AlderLoc* loc);
/// `ord(c)`: the code point of a one-character string (panics otherwise).
int64_t alder_str_ord(const AlderString* s, const AlderLoc* loc);
/// `chr(n)`: the one-character string with code point `n` (panics if there's none).
AlderString* alder_str_chr(int64_t code, const AlderLoc* loc);
AlderString* alder_str_substr(const AlderString* s, int64_t start, int64_t count);
AlderString* alder_input(const AlderString* prompt);

// ---- lists ----
AlderList* alder_list_new(const AlderTypeInfo* type, int64_t cap);
void alder_list_grow(AlderList* list, int64_t min_cap);
AlderList* alder_list_copy_range(const AlderList* list, int64_t start, int64_t count);
AlderList* alder_list_concat(const AlderList* a, const AlderList* b);
void alder_list_extend(AlderList* dst, const AlderList* src, int64_t start, int64_t count);
/// Shrink a list to `n` elements, releasing the references the dropped ones held (the std's
/// `_list_set_len`, when it shrinks; growing is generated inline).
void alder_list_truncate(AlderList* list, int64_t n);

// ---- maps and sets (§8b) ----
// Keys and values are passed by pointer to their inline bytes. A value passed in is owned: the
// map takes its count. Pointers returned into a map are borrowed, and stay valid until the map
// next changes.
AlderMap* alder_map_new(const AlderTypeInfo* type);
/// The value stored for `key`; panics if there is none.
void* alder_map_get(AlderMap* m, const void* key, const AlderLoc* loc);
/// The value stored for `key`, or NULL.
void* alder_map_find(AlderMap* m, const void* key);
int8_t alder_map_contains(AlderMap* m, const void* key);
/// Store `value` (owned) for `key`, releasing any value it replaces. Sets pass NULL.
void alder_map_set(AlderMap* m, const void* key, void* value);
// The same four with the map's type info (which must be `m->header.type`) as the last argument:
// generated code passes a constant, and once inlined the lookup is specialised to the type.
void* alder_map_get_t(AlderMap* m, const void* key, const AlderLoc* loc, const AlderTypeInfo* type);
void* alder_map_find_t(AlderMap* m, const void* key, const AlderTypeInfo* type);
int8_t alder_map_contains_t(AlderMap* m, const void* key, const AlderTypeInfo* type);
void alder_map_set_t(AlderMap* m, const void* key, void* value, const AlderTypeInfo* type);
/// Remove `key`; its value moves to `value_out` (owned), or is released if that's NULL. Returns
/// whether it was there.
int8_t alder_map_delete(AlderMap* m, const void* key, void* value_out);
/// `alder_map_delete`, panicking if `key` isn't there (`m.pop(k)`, `s.remove(x)`).
void alder_map_pop(AlderMap* m, const void* key, void* value_out, const AlderLoc* loc);
/// New lists of the keys or the values, in iteration order.
AlderList* alder_map_keys(AlderMap* m, const AlderTypeInfo* list_type);
AlderList* alder_map_values(AlderMap* m, const AlderTypeInfo* list_type);
/// A new list of (key, value) tuples: the key at offset 0, the value at `value_offset`.
AlderList* alder_map_items(AlderMap* m, const AlderTypeInfo* list_type, int64_t value_offset);
/// New sets: `a | b`, `a & b` and `a - b`, of `a`'s type.
AlderMap* alder_set_union(AlderMap* a, AlderMap* b);
AlderMap* alder_set_intersection(AlderMap* a, AlderMap* b);
AlderMap* alder_set_difference(AlderMap* a, AlderMap* b);
/// Ordered only: the smallest or largest key (panics when empty), and a new list of the keys
/// in [lo, hi).
void* alder_map_first(AlderMap* m, const AlderLoc* loc);
void* alder_map_last(AlderMap* m, const AlderLoc* loc);
AlderList* alder_map_range(AlderMap* m, const void* lo, const void* hi, const AlderTypeInfo* list_type);
void alder_map_iter_init(AlderMap* m, AlderMapIter* it);
/// The next key (and value, for maps) in a loop, or 0 at the end. Panics if the map changed.
int8_t alder_map_next(AlderMap* m, AlderMapIter* it, void** key_out, void** value_out, const AlderLoc* loc);
/// `a == b` by contents; `value_eq` compares two values (NULL for sets). `loc` is passed on to it.
int8_t alder_map_eq(AlderMap* a, AlderMap* b, int8_t (*value_eq)(const void*, const void*, const AlderLoc*),
                    const AlderLoc* loc);

// ---- timing (§9) ----

/// The totals for one `perftime("label")`. Generated code emits one
/// zero-initialised (apart from `name`) static per site.
typedef struct AlderPerfSite {
    const char* name;
    int64_t calls;
    uint64_t total_ns;
    uint64_t min_ns;
    uint64_t max_ns;
    struct AlderPerfSite* next; // the runtime's list of sites used
    int64_t registered;
} AlderPerfSite;

/// A monotonic clock, in nanoseconds.
uint64_t alder_perf_now(void);
/// Add one timing that started at `start` (from `alder_perf_now`).
void alder_perf_record(AlderPerfSite* site, uint64_t start);
/// Print the table to stderr (registered to run at exit once anything was timed).
void alder_perf_report(void);

// ---- reference counting (§8) ----
// Generated code counts plain objects inline (see IRGen::retainFunction) and calls these for
// the rest: shared or immortal objects, and objects whose count reaches zero.
void alder_retain_slow(AlderObject* obj);
void alder_release_slow(AlderObject* obj);
/// Free an object whose count reached zero, releasing everything it holds.
void alder_free(AlderObject* obj);
/// A deep copy (+1), preserving sharing inside the copied structure. Strings are immutable,
/// so they're shared rather than copied. These three take NULL (`none`) and return it.
AlderObject* alder_deep_copy(AlderObject* obj);

// ---- regions (§20) ----
/// Start a `region:`: until the matching exit, objects are made in its arena.
void alder_region_enter(void);
/// End the innermost region: everything made in it is freed.
void alder_region_exit(void);
/// An error leaving a region: copied out of the arena if it was made there.
AlderObject* alder_region_rescue(AlderObject* obj);
/// Takes one count on `obj`. Returns it if nothing else can see it or anything inside it,
/// else a deep copy (releasing `obj`). This is how `copy` hands an object over for free.
AlderObject* alder_take_or_copy(AlderObject* obj);
/// Takes one count on `obj` and returns it frozen: in place if nothing else can see it, else
/// a frozen deep copy.
AlderObject* alder_freeze(AlderObject* obj);
/// `--rc-stats`: print the allocation and free counts to stderr (after collecting cycles).
void alder_rc_stats(void);

// ---- threads (§22) ----

typedef struct AlderThread AlderThread;
typedef struct AlderChannel AlderChannel;
typedef struct AlderSpawn AlderSpawn;
typedef struct AlderGroup AlderGroup;

/// `spawn f(args)`: begin, store the arguments in the closure (`alder_spawn_env`), hand over
/// `copy` arguments, then start. `run(env, result)` calls the function, stores its result and
/// releases the arguments. The handle comes back with a count of its own.
AlderSpawn* alder_spawn_begin(int64_t env_size);
char* alder_spawn_env(AlderSpawn* s);
void alder_spawn_copy_arg(AlderSpawn* s, struct AlderObject* obj);
/// `run(env, result)` makes the call; it returns the error the function raised, or null.
AlderThread* alder_spawn_start(AlderSpawn* s, AlderObject* (*run)(char*, char*), const AlderTypeInfo* type,
                               int32_t daemon);
/// Wait for the thread; its result, which stays the handle's (the caller counts it if it keeps it).
char* alder_thread_join(AlderThread* t);
/// After `alder_thread_join`: the error the thread's function raised (a new reference), or null.
AlderObject* alder_thread_error(AlderThread* t);
int32_t alder_thread_done(AlderThread* t);
AlderGroup* alder_group_enter(void);
void alder_group_exit(AlderGroup* g);
/// At the end of `main`: wait for every thread spawned outside a `with threads:` block.
void alder_threads_join_program(void);
/// Mark `obj` and everything it holds shared (atomic counts; locked access).
void alder_share(struct AlderObject* obj);
/// Before storing `value` in `container`: shared too if the container is.
void alder_share_into(struct AlderObject* container, struct AlderObject* value);
/// Lock a shared object that isn't frozen, for writing or reading, until the statement's end
/// (generated code checks the flags first). `alder_lock_depth` (thread-local) is the mark.
void alder_lock(struct AlderObject* obj, int32_t write);
/// The same for the globals and static fields (one lock for all of them).
void alder_lock_globals(int32_t write);
/// `lock a, b:`: the shared ones among `objs`, for writing, until the block's end.
void alder_lock_block(struct AlderObject** objs, int64_t n, int32_t write);
/// A lock-free read found the object's version odd: 1 if the caller may now read directly
/// (it holds a lock on it), 0 to try again.
int32_t alder_read_wait(uint32_t* word);
/// A quiescent point, every so often (see "Freeing shared objects" in thread.c).
void alder_quiescent(void);
extern uint32_t alder_globals_lock;
/// Give back the locks taken since `mark`.
void alder_lock_release_to(int64_t mark);
AlderChannel* alder_channel_new(const AlderTypeInfo* type);
/// The value's count moves into the channel.
void alder_channel_send(AlderChannel* ch, const void* value, const AlderLoc* loc);
/// 0 once the channel is closed and empty; else 1, with the value (and its count) in `out`.
int32_t alder_channel_recv(AlderChannel* ch, void* out);
void alder_channel_close(AlderChannel* ch);

// ---- the cycle collector (§15) ----

/// `gc_collect()`: free the objects that only refer to each other. Returns how many there were.
int64_t alder_gc_collect(void);
/// How many objects the cycle collector is tracking.
int64_t alder_gc_tracked(void);

// ---- raw memory (§18): `alloc[T](n)` and `free(p)` in `unsafe` code ----

/// `n` zeroed elements of `size` bytes; panics if `n` is negative or the memory runs out.
void* alder_raw_alloc(int64_t n, int64_t size, const AlderLoc* loc);
void alder_raw_free(void* p);
/// The debug build's: recorded, so that `alder_raw_check` can check each use.
void* alder_raw_alloc_checked(int64_t n, int64_t size, const AlderLoc* loc);
void alder_raw_free_checked(void* p, const AlderLoc* loc);
/// Panics if `bytes` at `p` are in freed memory, or past either end of the allocation `p`
/// points into. Memory `alloc` didn't make (from C) isn't checked.
void alder_raw_check(void* p, int64_t bytes, const AlderLoc* loc);

// ---- classes (§10) ----

/// A new instance of a class (`type` is its AlderClassInfo), fields zeroed, count 1.
AlderObject* alder_object_new(const AlderTypeInfo* type);
/// Make `obj` (`type->elem_size` bytes in a stack frame) a new object of `type`, like
/// `alder_object_new`: counted once, fields zeroed, never tracked by the cycle collector.
void alder_object_init_stack(AlderObject* obj, const AlderTypeInfo* type);
/// The same for a list (its buffer is on the heap), like `alder_list_new`.
void alder_list_init_stack(struct AlderList* list, const AlderTypeInfo* type, int64_t cap);

// ---- formatting (print and str) ----
void alder_buf_init(AlderBuf* buf);
void alder_buf_lit(AlderBuf* buf, const char* s, int64_t len);
void alder_buf_i64(AlderBuf* buf, int64_t v);
void alder_buf_u64(AlderBuf* buf, uint64_t v);
void alder_buf_f64(AlderBuf* buf, double v);
void alder_buf_f32(AlderBuf* buf, float v);
void alder_buf_bool(AlderBuf* buf, int8_t v);
void alder_buf_str(AlderBuf* buf, const AlderString* s);
/// A class instance as `print` shows it: its class's `__str__`, or `<Name object>`.
void alder_buf_object(AlderBuf* buf, AlderObject* obj);
void alder_buf_str_repr(AlderBuf* buf, const AlderString* s);
/// A map like Python's dict (`{'a': 1}`) or a set (`{1, 2}`, `set()`); `format_value` appends
/// one value (NULL for sets).
void alder_buf_map(AlderBuf* buf, AlderMap* m, void (*format_value)(AlderBuf*, const void*, const AlderLoc*),
                   const AlderLoc* loc);
void alder_buf_print_line(AlderBuf* buf);
AlderString* alder_buf_to_string(AlderBuf* buf);
AlderString* alder_str_append_buf(AlderString* a, AlderBuf* buf);

// ---- errors (§12) ----

/// Parse a base-10 integer as `int(s)` does, into a `bits`-wide signed or unsigned value. NULL
/// on success; else the ValueError message (+1).
AlderString* alder_parse_int(const AlderString* s, int32_t bits, int32_t is_signed, int64_t* out);
/// Parse a float as `float(s)` does. NULL on success; else the ValueError message (+1).
AlderString* alder_parse_float(const AlderString* s, double* out);
/// An error escaped `main`: print it to stderr ("error: ValueError: message") and release it.
/// Does nothing for NULL.
void alder_report_error(AlderObject* err);

// ---- statistics ----
int64_t alder_alloc_count(void);
int64_t alder_free_count(void);

#endif
