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
};

/// Describes one heap type. Every object points at its type's info. Generated code emits one
/// for each list type it uses; strings share `alder_string_type`.
typedef struct AlderTypeInfo {
    const char* name;                  // as written in Alder: "list[int]"
    uint32_t kind;                     // ALDER_KIND_*
    uint32_t reserved;
    int64_t elem_size;                 // lists: bytes per element
    const struct AlderTypeInfo* elem;  // lists: the element type when elements are heap objects, else NULL
} AlderTypeInfo;

// ---- objects ----

enum {
    ALDER_OBJ_ARENA = 1u << 0,    // allocated in a region (§20)
    ALDER_OBJ_SHARED = 1u << 1,   // reachable from more than one thread: atomic counts (§22)
    ALDER_OBJ_FROZEN = 1u << 2,   // deeply unmodifiable (§8)
    ALDER_OBJ_IMMORTAL = 1u << 3, // static data (literals, constants): never counted or freed
};

/// The header at the start of every heap object (40 bytes).
typedef struct AlderObject {
    int64_t rc;                  // reference count (§8)
    struct AlderObject* gc_prev; // cycle collector's list of possibly-cyclic objects (§15)
    struct AlderObject* gc_next;
    const AlderTypeInfo* type;
    uint32_t flags; // ALDER_OBJ_*
    uint32_t reserved;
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

/// Where a panic happened. Generated code emits one constant per call site that can panic.
typedef struct AlderLoc {
    const char* fn;
    const char* file;
    int32_t line;
} AlderLoc;

/// Text being formatted for `print` or `str()`. Generated code keeps it on the stack.
typedef struct AlderBuf {
    char* data;
    int64_t len;
    int64_t cap;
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
int8_t alder_str_eq(const AlderString* a, const AlderString* b);
int64_t alder_str_cmp(const AlderString* a, const AlderString* b);
AlderString* alder_str_index(const AlderString* s, int64_t index, const AlderLoc* loc);
AlderString* alder_str_substr(const AlderString* s, int64_t start, int64_t count);
AlderString* alder_input(const AlderString* prompt);

// ---- lists ----
AlderList* alder_list_new(const AlderTypeInfo* type, int64_t cap);
void alder_list_grow(AlderList* list, int64_t min_cap);
AlderList* alder_list_copy_range(const AlderList* list, int64_t start, int64_t count);
AlderList* alder_list_concat(const AlderList* a, const AlderList* b);
void alder_list_extend(AlderList* dst, const AlderList* src, int64_t start, int64_t count);
void alder_list_remove(AlderList* list, int64_t index);

// ---- formatting (print and str) ----
void alder_buf_init(AlderBuf* buf);
void alder_buf_lit(AlderBuf* buf, const char* s, int64_t len);
void alder_buf_i64(AlderBuf* buf, int64_t v);
void alder_buf_u64(AlderBuf* buf, uint64_t v);
void alder_buf_f64(AlderBuf* buf, double v);
void alder_buf_f32(AlderBuf* buf, float v);
void alder_buf_bool(AlderBuf* buf, int8_t v);
void alder_buf_str(AlderBuf* buf, const AlderString* s);
void alder_buf_str_repr(AlderBuf* buf, const AlderString* s);
void alder_buf_print_line(AlderBuf* buf);
AlderString* alder_buf_to_string(AlderBuf* buf);

// ---- statistics ----
int64_t alder_alloc_count(void);

#endif
