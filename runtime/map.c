// Maps and sets (§8b).
//
// One object type serves `map[K, V]`, `set[T]` and their `{ordered}` forms. A set is a map
// whose values take no space. Keys and values are stored inline: a key in an 8-byte slot
// (`key_size` bytes of it used), a value in `elem_size` bytes rounded up to 8.
//
// Unordered (the default): a hash table like CPython's dict. Entries `{hash, key, value}` sit
// in an array in insertion order; an open-addressing index (linear probing, a power of two in
// size, grown at 7/8 full) maps a hash to its entry. Removing an entry leaves a tombstone (hash
// 0) until the next resize compacts the array. Iteration walks the entries, so it's in
// insertion order, though the language doesn't promise that.
//
// Ordered: a B-tree (CLRS, minimum degree 8: 7 to 15 keys a node) sorted by key. Removal uses
// the single-pass algorithm that fixes up a child before descending into it. A loop remembers
// the last key it gave and finds the next one from the root (O(log n) a step), which stays
// correct as long as the map doesn't change, and loops check that.
//
// Every key and value a map holds is counted once: string keys and counted values are taken
// over or retained on insert, and released on removal, replacement and free.
#include "internal.h"

#include <stdlib.h>
#include <string.h>

// ============================================================================
// Keys
// ============================================================================

typedef const AlderTypeInfo Type;

// The lookups below are written for a type known when they're inlined: generated code calls
// the `_t` entry points with the map's type info, a constant, so every choice made on the type
// (key kind and size, entry layout, value size) folds away, giving code specialised to the key
// and value types, as a C++ template would. The other entry points pass `m->header.type`.
#define HOT static inline __attribute__((always_inline))

HOT int is_set(Type* t) { return t->kind == ALDER_KIND_SET; }
HOT int is_ordered(Type* t) { return (t->flags & ALDER_TYPE_ORDERED) != 0; }
HOT int64_t value_stride(Type* t) { return (t->elem_size + 7) & ~(int64_t)7; }

/// An integer, unsigned or bool key as a 64-bit number (sign-extended for signed keys).
HOT uint64_t load_bits(Type* t, const void* p) {
    switch (t->key_size) {
    case 1: {
        uint8_t v;
        memcpy(&v, p, 1);
        return t->key_kind == ALDER_KEY_INT ? (uint64_t)(int64_t)(int8_t)v : v;
    }
    case 2: {
        uint16_t v;
        memcpy(&v, p, 2);
        return t->key_kind == ALDER_KEY_INT ? (uint64_t)(int64_t)(int16_t)v : v;
    }
    case 4: {
        uint32_t v;
        memcpy(&v, p, 4);
        return t->key_kind == ALDER_KEY_INT ? (uint64_t)(int64_t)(int32_t)v : v;
    }
    default: {
        uint64_t v;
        memcpy(&v, p, 8);
        return v;
    }
    }
}

HOT double load_float(Type* t, const void* p) {
    if (t->key_size == 4) {
        float f;
        memcpy(&f, p, 4);
        return f;
    }
    double d;
    memcpy(&d, p, 8);
    return d;
}

HOT const AlderString* load_string(const void* p) {
    const AlderString* s;
    memcpy(&s, p, sizeof s);
    return s;
}

/// Whether `n` bytes at `a` and `b` are the same. Short ones are compared with two loads each
/// that may overlap (inside the `n` bytes), rather than a call to memcmp.
HOT int bytes_eq(const char* a, const char* b, int64_t n) {
    if (n >= 8 && n <= 16) {
        uint64_t a0, a1, b0, b1;
        memcpy(&a0, a, 8);
        memcpy(&b0, b, 8);
        memcpy(&a1, a + n - 8, 8);
        memcpy(&b1, b + n - 8, 8);
        return ((a0 ^ b0) | (a1 ^ b1)) == 0;
    }
    if (n >= 4 && n < 8) {
        uint32_t a0, a1, b0, b1;
        memcpy(&a0, a, 4);
        memcpy(&b0, b, 4);
        memcpy(&a1, a + n - 4, 4);
        memcpy(&b1, b + n - 4, 4);
        return ((a0 ^ b0) | (a1 ^ b1)) == 0;
    }
    if (n < 4) {
        for (int64_t i = 0; i < n; ++i)
            if (a[i] != b[i]) return 0;
        return 1;
    }
    return memcmp(a, b, (size_t)n) == 0;
}

HOT int key_eq(Type* t, const void* a, const void* b) {
    switch (t->key_kind) {
    case ALDER_KEY_STRING: {
        const AlderString* x = load_string(a);
        const AlderString* y = load_string(b);
        return x == y || (x->len == y->len && bytes_eq(x->data, y->data, x->len));
    }
    case ALDER_KEY_FLOAT: return load_float(t, a) == load_float(t, b);
    default: return load_bits(t, a) == load_bits(t, b);
    }
}

static int key_cmp(Type* t, const void* a, const void* b) {
    switch (t->key_kind) {
    case ALDER_KEY_STRING: {
        int64_t c = alder_str_cmp(load_string(a), load_string(b));
        return (c > 0) - (c < 0);
    }
    case ALDER_KEY_FLOAT: {
        double x = load_float(t, a), y = load_float(t, b);
        if (x < y) return -1;
        if (x > y) return 1;
        if (x == y) return 0;
        // NaN sorts after everything, and equal to itself, so the tree stays consistent.
        return (x != x) - (y != y);
    }
    case ALDER_KEY_INT: {
        int64_t x = (int64_t)load_bits(t, a), y = (int64_t)load_bits(t, b);
        return (x > y) - (x < y);
    }
    default: {
        uint64_t x = load_bits(t, a), y = load_bits(t, b);
        return (x > y) - (x < y);
    }
    }
}

HOT uint64_t mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

static uint64_t hash_bytes(const char* data, int64_t len) {
    const uint64_t k = 0x9E3779B97F4A7C15ull;
    uint64_t h = (uint64_t)len * k;
    int64_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t chunk;
        memcpy(&chunk, data + i, 8);
        h = (h ^ chunk) * k;
        h = (h << 29) | (h >> 35);
    }
    uint64_t tail = 0;
    memcpy(&tail, data + i, (size_t)(len - i));
    return mix(h ^ tail);
}

/// A key's hash, with the top bit set so it's never 0 (the tombstone mark).
HOT uint64_t key_hash(Type* t, const void* p) {
    uint64_t h;
    switch (t->key_kind) {
    case ALDER_KEY_STRING: {
        const AlderString* s = load_string(p);
        h = hash_bytes(s->data, s->len);
        break;
    }
    case ALDER_KEY_FLOAT: {
        double d = load_float(t, p);
        if (d == 0) d = 0; // -0.0 == 0.0
        uint64_t bits;
        memcpy(&bits, &d, 8);
        h = mix(bits);
        break;
    }
    default: h = mix(load_bits(t, p)); break;
    }
    return h | (1ull << 63);
}

HOT void store_key(Type* t, char* slot, const void* key) {
    memset(slot, 0, 8);
    memcpy(slot, key, t->key_size);
}

HOT void retain_key(Type* t, const char* slot) {
    if (t->key_kind == ALDER_KEY_STRING) rt_retain((AlderObject*)load_string(slot));
}

HOT void release_key(Type* t, const char* slot) {
    if (t->key_kind == ALDER_KEY_STRING) rt_release((AlderObject*)load_string(slot));
}

/// The `k`th reference a value holds (see rt_ref_count).
HOT AlderObject* value_object(Type* t, const char* slot, int64_t k) {
    AlderObject* obj;
    memcpy(&obj, rt_ref_at(t->elem, slot, k), sizeof obj); // values may be unaligned in a slot
    return obj;
}

HOT void release_value(Type* t, const char* slot) {
    for (int64_t k = 0; k < rt_ref_count(t->elem); ++k) rt_release(value_object(t, slot, k));
}

static void format_key(AlderBuf* buf, Type* t, const void* key) {
    switch (t->key_kind) {
    case ALDER_KEY_STRING: alder_buf_str_repr(buf, load_string(key)); break;
    case ALDER_KEY_FLOAT:
        if (t->key_size == 4)
            alder_buf_f32(buf, (float)load_float(t, key));
        else
            alder_buf_f64(buf, load_float(t, key));
        break;
    case ALDER_KEY_BOOL: alder_buf_bool(buf, (int8_t)load_bits(t, key)); break;
    case ALDER_KEY_INT: alder_buf_i64(buf, (int64_t)load_bits(t, key)); break;
    default: alder_buf_u64(buf, load_bits(t, key)); break;
    }
}

static _Noreturn void panic_key(Type* t, const void* key, const char* before, const char* after, const AlderLoc* loc) {
    AlderBuf buf;
    alder_buf_init(&buf);
    alder_buf_lit(&buf, before, (int64_t)strlen(before));
    format_key(&buf, t, key);
    alder_buf_lit(&buf, after, (int64_t)strlen(after));
    rt_panic_buf(&buf, loc);
}

static _Noreturn void panic_missing(Type* t, const void* key, const AlderLoc* loc) {
    if (is_set(t)) panic_key(t, key, "", " is not in the set", loc);
    panic_key(t, key, "key ", " is not in the map", loc);
}

// ============================================================================
// Hash table
// ============================================================================

// An entry is its key's hash, the key, for a string key the key's summary (string_prefix: a
// short key is compared without reading its string, a cache miss), and the value.
enum { ENTRY_KEY = 8, ENTRY_SUMMARY = 16 };

HOT uint64_t string_prefix(const AlderString* s);

HOT int64_t entry_value(Type* t) { return t->key_kind == ALDER_KEY_STRING ? 24 : 16; }

HOT int64_t entry_size(Type* t) { return entry_value(t) + value_stride(t); }

HOT char* entry_in(const AlderMap* m, Type* t, int64_t e) { return m->entries + e * entry_size(t); }
static char* entry_at(const AlderMap* m, int64_t e) { return entry_in(m, m->header.type, e); }

HOT uint64_t entry_hash(const char* entry) {
    uint64_t h;
    memcpy(&h, entry, 8);
    return h;
}

// An index slot holds an entry's number and some bits of its hash (from above the ones that
// choose the slot), so a probe that lands on another key's slot rarely reads the entry (a
// cache miss).
enum { INDEX_ENTRY_BITS = 40 };
static const uint64_t INDEX_ENTRY_MASK = ((uint64_t)1 << INDEX_ENTRY_BITS) - 1;
HOT uint64_t index_tag(uint64_t h) { return (h << 1 >> (INDEX_ENTRY_BITS + 1)) << INDEX_ENTRY_BITS; }

/// The entry holding `key`, or -1. `summary` is the key's, for a string key.
HOT int64_t hash_find(const AlderMap* m, Type* t, const void* key, uint64_t h, uint64_t summary) {
    if (!m->index_cap) return -1;
    uint64_t mask = (uint64_t)m->index_cap - 1;
    uint64_t tag = index_tag(h);
    int strings = t->key_kind == ALDER_KEY_STRING;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        int64_t slot = m->index[i];
        if (slot < 0) return -1;
        if (((uint64_t)slot & ~INDEX_ENTRY_MASK) != tag) continue;
        int64_t e = (int64_t)((uint64_t)slot & INDEX_ENTRY_MASK);
        const char* entry = entry_in(m, t, e);
        if (entry_hash(entry) != h) continue;
        if (strings) {
            uint64_t other;
            memcpy(&other, entry + ENTRY_SUMMARY, 8);
            if (other != summary) continue;
            if ((summary & 0xff) < 8) return e; // the whole string is in the summary
        }
        if (key_eq(t, entry + ENTRY_KEY, key)) return e;
    }
}

HOT void index_insert(AlderMap* m, uint64_t h, int64_t e) {
    uint64_t mask = (uint64_t)m->index_cap - 1;
    uint64_t i = h & mask;
    while (m->index[i] >= 0) i = (i + 1) & mask;
    m->index[i] = (int64_t)(index_tag(h) | (uint64_t)e);
}

/// Rebuild with room to grow, dropping removed entries.
__attribute__((noinline)) static void hash_resize(AlderMap* m) {
    int64_t cap = 8;
    while (cap * 7 / 8 < (m->len + 1) * 2) cap *= 2;
    int64_t entry_cap = cap * 7 / 8;
    int64_t size = entry_size(m->header.type);
    char* entries = rt_malloc((size_t)(entry_cap * size));
    int64_t used = 0;
    for (int64_t e = 0; e < m->used; ++e) {
        const char* entry = entry_at(m, e);
        if (entry_hash(entry)) memcpy(entries + (used++) * size, entry, (size_t)size);
    }
    free(m->entries);
    free(m->index);
    m->entries = entries;
    m->entry_cap = entry_cap;
    m->used = used;
    m->index_cap = cap;
    m->index = rt_malloc((size_t)cap * sizeof(int64_t));
    memset(m->index, 0xff, (size_t)cap * sizeof(int64_t)); // all -1
    for (int64_t e = 0; e < used; ++e) index_insert(m, entry_hash(entry_at(m, e)), e);
}

/// Add an entry for a key known to be absent; returns it.
HOT char* hash_add(AlderMap* m, Type* t, const void* key, uint64_t h) {
    if ((m->used + 1) * 8 > m->index_cap * 7) hash_resize(m);
    int64_t e = m->used++;
    char* entry = entry_in(m, t, e);
    memcpy(entry, &h, 8);
    store_key(t, entry + ENTRY_KEY, key);
    if (t->key_kind == ALDER_KEY_STRING) {
        uint64_t summary = string_prefix(load_string(key));
        memcpy(entry + ENTRY_SUMMARY, &summary, 8);
    }
    index_insert(m, h, e);
    return entry;
}

// ============================================================================
// B-tree
// ============================================================================

enum { BT_T = 8, BT_MAX = 2 * BT_T - 1 };

typedef struct AlderBNode {
    int32_t n;
    int32_t leaf;
    struct AlderBNode* child[2 * BT_T];
    uint64_t keys[BT_MAX];
    // For string keys, a summary of each (string_prefix) that decides most comparisons in a
    // search without reading the strings, which would be a cache miss each. Unused for other
    // keys.
    uint64_t prefix[BT_MAX];
    char values[]; // BT_MAX values, value_stride bytes each
} AlderBNode;

/// A string's first 7 bytes (big-endian, padded with zeros), then its length capped at 8 in
/// the low byte. Two strings whose prefixes differ compare as the prefixes do (a string whose
/// first bytes equal another's and that's shorter is a prefix of it, so it comes first); equal
/// prefixes with a length under 8 mean equal strings. Only longer strings that agree in their
/// first 7 bytes need their text compared.
HOT uint64_t string_prefix(const AlderString* s) {
    uint64_t p = 0;
    int64_t n = s->len < 7 ? s->len : 7;
    for (int64_t i = 0; i < n; ++i) p |= (uint64_t)(unsigned char)s->data[i] << (56 - 8 * i);
    return p | (uint64_t)(s->len < 8 ? s->len : 8);
}

/// A key being searched for, with what its comparisons need worked out once.
typedef struct {
    const void* key;
    uint64_t prefix; // string keys
} Probe;

static Probe probe_of(Type* t, const void* key) {
    Probe p = {key, 0};
    if (t->key_kind == ALDER_KEY_STRING) p.prefix = string_prefix(load_string(key));
    return p;
}

/// Key `i` of `x` compared with the probe's key.
static inline int bt_cmp(Type* t, const struct AlderBNode* x, int i, const Probe* p);

static char* bt_key(AlderBNode* x, int i) { return (char*)&x->keys[i]; }
static char* bt_value(Type* t, AlderBNode* x, int i) { return x->values + i * value_stride(t); }

static AlderBNode* bt_node(Type* t, int leaf) {
    AlderBNode* x = rt_calloc(1, sizeof(AlderBNode) + (size_t)(BT_MAX * value_stride(t)));
    x->leaf = leaf;
    return x;
}

/// Move `count` keys and values within or between nodes.
static void bt_move(Type* t, AlderBNode* to, int at, AlderBNode* from, int start, int count) {
    if (count <= 0) return;
    memmove(&to->keys[at], &from->keys[start], (size_t)count * 8);
    memmove(&to->prefix[at], &from->prefix[start], (size_t)count * 8);
    int64_t vs = value_stride(t);
    if (vs) memmove(bt_value(t, to, at), bt_value(t, from, start), (size_t)(count * vs));
}

static void bt_move_children(AlderBNode* to, int at, AlderBNode* from, int start, int count) {
    if (count > 0) memmove(&to->child[at], &from->child[start], (size_t)count * sizeof(AlderBNode*));
}

static inline int bt_cmp(Type* t, const AlderBNode* x, int i, const Probe* p) {
    if (t->key_kind == ALDER_KEY_STRING) {
        if (x->prefix[i] != p->prefix) return x->prefix[i] < p->prefix ? -1 : 1;
        if ((p->prefix & 0xff) < 8) return 0; // the whole of both strings, and equal
    }
    return key_cmp(t, &x->keys[i], p->key);
}

/// The first position in `x` whose key is >= the probe's.
static int bt_lower_bound(Type* t, AlderBNode* x, const Probe* p) {
    int lo = 0, hi = x->n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (bt_cmp(t, x, mid, p) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static AlderBNode* bt_find(const AlderMap* m, const void* key, int* at) {
    Type* t = m->header.type;
    Probe p = probe_of(t, key);
    for (AlderBNode* x = m->root; x; x = x->child[*at]) {
        *at = bt_lower_bound(t, x, &p);
        if (*at < x->n && bt_cmp(t, x, *at, &p) == 0) return x;
        if (x->leaf) return NULL;
    }
    return NULL;
}

/// Split the full child `i` of `x` around its middle key, which moves up into `x`.
static void bt_split_child(Type* t, AlderBNode* x, int i) {
    AlderBNode* y = x->child[i];
    AlderBNode* z = bt_node(t, y->leaf);
    z->n = BT_T - 1;
    bt_move(t, z, 0, y, BT_T, BT_T - 1);
    if (!y->leaf) bt_move_children(z, 0, y, BT_T, BT_T);
    y->n = BT_T - 1;
    bt_move_children(x, i + 2, x, i + 1, x->n - i);
    x->child[i + 1] = z;
    bt_move(t, x, i + 1, x, i, x->n - i);
    bt_move(t, x, i, y, BT_T - 1, 1);
    ++x->n;
}

/// Insert a key known to be absent; returns its node, and its position in `at`.
static AlderBNode* bt_add(AlderMap* m, const void* key, int* at) {
    Type* t = m->header.type;
    if (!m->root) m->root = bt_node(t, 1);
    if (m->root->n == BT_MAX) {
        AlderBNode* s = bt_node(t, 0);
        s->child[0] = m->root;
        m->root = s;
        bt_split_child(t, s, 0);
    }
    AlderBNode* x = m->root;
    Probe p = probe_of(t, key);
    for (;;) {
        int i = bt_lower_bound(t, x, &p);
        if (x->leaf) {
            bt_move(t, x, i + 1, x, i, x->n - i);
            store_key(t, bt_key(x, i), key);
            x->prefix[i] = p.prefix;
            ++x->n;
            *at = i;
            return x;
        }
        if (x->child[i]->n == BT_MAX) {
            bt_split_child(t, x, i);
            if (bt_cmp(t, x, i, &p) < 0) ++i;
        }
        x = x->child[i];
    }
}

/// Merge child `i + 1` of `x` and the key between them into child `i`.
static void bt_merge(Type* t, AlderBNode* x, int i) {
    AlderBNode* y = x->child[i];
    AlderBNode* z = x->child[i + 1];
    int ny = y->n;
    bt_move(t, y, ny, x, i, 1);
    bt_move(t, y, ny + 1, z, 0, z->n);
    if (!y->leaf) bt_move_children(y, ny + 1, z, 0, z->n + 1);
    y->n = ny + 1 + z->n;
    bt_move(t, x, i, x, i + 1, x->n - i - 1);
    bt_move_children(x, i + 1, x, i + 2, x->n - i - 1);
    --x->n;
    free(z);
}

/// Give child `i` of `x` one more key, taken through `x` from its left sibling.
static void bt_rotate_right(Type* t, AlderBNode* x, int i) {
    AlderBNode* c = x->child[i];
    AlderBNode* l = x->child[i - 1];
    bt_move(t, c, 1, c, 0, c->n);
    if (!c->leaf) bt_move_children(c, 1, c, 0, c->n + 1);
    bt_move(t, c, 0, x, i - 1, 1);
    if (!c->leaf) c->child[0] = l->child[l->n];
    bt_move(t, x, i - 1, l, l->n - 1, 1);
    --l->n;
    ++c->n;
}

/// Give child `i` of `x` one more key, taken through `x` from its right sibling.
static void bt_rotate_left(Type* t, AlderBNode* x, int i) {
    AlderBNode* c = x->child[i];
    AlderBNode* r = x->child[i + 1];
    bt_move(t, c, c->n, x, i, 1);
    if (!c->leaf) c->child[c->n + 1] = r->child[0];
    bt_move(t, x, i, r, 0, 1);
    bt_move(t, r, 0, r, 1, r->n - 1);
    if (!r->leaf) bt_move_children(r, 0, r, 1, r->n);
    --r->n;
    ++c->n;
}

/// Remove `key` (present) from the tree, without releasing anything: the caller has already
/// taken over its key and value.
static void bt_remove(AlderMap* m, const void* key) {
    Type* t = m->header.type;
    uint64_t moved; // a predecessor or successor's key, copied up over the removed one
    AlderBNode* x = m->root;
    Probe probe = probe_of(t, key);
    for (;;) {
        int i = bt_lower_bound(t, x, &probe);
        if (i < x->n && bt_cmp(t, x, i, &probe) == 0) {
            if (x->leaf) {
                bt_move(t, x, i, x, i + 1, x->n - i - 1);
                --x->n;
                break;
            }
            AlderBNode* y = x->child[i];
            AlderBNode* z = x->child[i + 1];
            if (y->n >= BT_T) { // replace it with its predecessor, then remove that from y
                AlderBNode* p = y;
                while (!p->leaf) p = p->child[p->n];
                bt_move(t, x, i, p, p->n - 1, 1);
                memcpy(&moved, bt_key(x, i), 8);
                probe = probe_of(t, &moved);
                x = y;
            } else if (z->n >= BT_T) { // or its successor, from z
                AlderBNode* p = z;
                while (!p->leaf) p = p->child[0];
                bt_move(t, x, i, p, 0, 1);
                memcpy(&moved, bt_key(x, i), 8);
                probe = probe_of(t, &moved);
                x = z;
            } else { // both minimal: merge them around the key and remove it from there
                bt_merge(t, x, i);
                x = y;
            }
            continue;
        }
        if (x->leaf) break; // not found (can't happen: the caller found it)
        AlderBNode* c = x->child[i];
        if (c->n == BT_T - 1) { // make sure the child can lose a key
            if (i > 0 && x->child[i - 1]->n >= BT_T) {
                bt_rotate_right(t, x, i);
            } else if (i < x->n && x->child[i + 1]->n >= BT_T) {
                bt_rotate_left(t, x, i);
            } else if (i < x->n) {
                bt_merge(t, x, i);
            } else {
                bt_merge(t, x, i - 1);
                c = x->child[i - 1];
            }
        }
        x = c;
    }
    AlderBNode* root = m->root;
    if (root->n == 0) {
        m->root = root->leaf ? NULL : root->child[0];
        free(root);
    }
}

static void bt_free(Type* t, AlderBNode* x) {
    if (!x) return;
    for (int i = 0; i < x->n; ++i) {
        release_key(t, bt_key(x, i));
        release_value(t, bt_value(t, x, i));
    }
    if (!x->leaf)
        for (int i = 0; i <= x->n; ++i) bt_free(t, x->child[i]);
    free(x);
}

/// The smallest key greater than `key`, or NULL.
static AlderBNode* bt_next(const AlderMap* m, const void* key, int* at) {
    Type* t = m->header.type;
    AlderBNode* best = NULL;
    for (AlderBNode* x = m->root; x;) {
        int lo = 0, hi = x->n; // the first position whose key is > `key`
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (key_cmp(t, bt_key(x, mid), key) <= 0)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < x->n) {
            best = x;
            *at = lo;
        }
        if (x->leaf) break;
        x = x->child[lo];
    }
    return best;
}

static AlderBNode* bt_end(const AlderMap* m, int last, int* at) {
    AlderBNode* x = m->root;
    if (!x) return NULL;
    while (!x->leaf) x = x->child[last ? x->n : 0];
    *at = last ? x->n - 1 : 0;
    return x;
}

// ============================================================================
// Visiting every entry
// ============================================================================

typedef void (*Visit)(void* ctx, char* key, char* value);

static void bt_each(Type* t, AlderBNode* x, Visit visit, void* ctx) {
    if (!x) return;
    for (int i = 0; i < x->n; ++i) {
        if (!x->leaf) bt_each(t, x->child[i], visit, ctx);
        visit(ctx, bt_key(x, i), bt_value(t, x, i));
    }
    if (!x->leaf) bt_each(t, x->child[x->n], visit, ctx);
}

/// Visit every key and value in iteration order. `visit` must not change the map.
static void map_each(const AlderMap* m, Visit visit, void* ctx) {
    Type* t = m->header.type;
    if (is_ordered(t)) {
        bt_each(t, m->root, visit, ctx);
        return;
    }
    for (int64_t e = 0; e < m->used; ++e) {
        char* entry = entry_at(m, e);
        if (entry_hash(entry)) visit(ctx, entry + ENTRY_KEY, entry + entry_value(t));
    }
}

// ============================================================================
// Operations
// ============================================================================

AlderMap* alder_map_new(const AlderTypeInfo* type) {
    AlderMap* m = rt_alloc_object(type, sizeof(AlderMap));
    m->len = 0;
    m->version = 0;
    m->used = 0;
    m->entry_cap = 0;
    m->index_cap = 0;
    m->index = NULL;
    m->entries = NULL;
    m->root = NULL;
    m->cached_version = 0;
    m->cached_key = NULL;
    m->cached_slot = NULL;
    return m;
}

/// The value slot for `key` (for a set, the key slot: just a sign it's there), or NULL.
HOT char* search_slot(const AlderMap* m, Type* t, const void* key, uint64_t summary, char** key_slot) {
    if (is_ordered(t)) {
        int i;
        AlderBNode* x = bt_find(m, key, &i);
        if (!x) return NULL;
        *key_slot = bt_key(x, i);
        return is_set(t) ? bt_key(x, i) : bt_value(t, x, i);
    }
    int64_t e = hash_find(m, t, key, key_hash(t, key), summary);
    if (e < 0) return NULL;
    char* entry = entry_in(m, t, e);
    *key_slot = entry + ENTRY_KEY;
    return is_set(t) ? entry + ENTRY_KEY : entry + entry_value(t);
}

/// The slot of `key`'s value (its key, for a set), or NULL; `key_slot`, if given, gets the
/// key's slot. Remembers what it found, for a following lookup of the same key.
HOT char* find_slot_t(AlderMap* m, Type* t, const void* key, char** key_slot) {
    int strings = t->key_kind == ALDER_KEY_STRING;
    uint64_t summary = strings ? string_prefix(load_string(key)) : 0;
    if (m->cached_key && m->cached_version == m->version &&
        (strings ? summary == m->cached_summary && ((summary & 0xff) < 8 || key_eq(t, m->cached_key, key))
                 : key_eq(t, m->cached_key, key))) {
        if (key_slot) *key_slot = m->cached_key;
        return m->cached_slot;
    }
    char* found_key;
    char* slot = search_slot(m, t, key, summary, &found_key);
    if (!slot) return NULL;
    if (key_slot) *key_slot = found_key;
    // A map shared between threads is only read there (§22), and reads mustn't write.
    if (!(m->header.flags & ALDER_OBJ_SHARED)) {
        m->cached_version = m->version;
        m->cached_key = found_key;
        m->cached_slot = slot;
        m->cached_summary = summary;
    }
    return slot;
}

static char* find_slot(AlderMap* m, const void* key, char** key_slot) {
    return find_slot_t(m, m->header.type, key, key_slot);
}

__attribute__((always_inline)) void* alder_map_find_t(AlderMap* m, const void* key, const AlderTypeInfo* t) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return find_slot_t(m, t, key, NULL);
}

__attribute__((always_inline)) void* alder_map_get_t(AlderMap* m, const void* key, const AlderLoc* loc,
                                                     const AlderTypeInfo* t) {
    rt_lock_if_shared((AlderObject*)m, 0);
    char* slot = find_slot_t(m, t, key, NULL);
    if (!slot) panic_missing(t, key, loc);
    return slot;
}

__attribute__((always_inline)) int8_t alder_map_contains_t(AlderMap* m, const void* key, const AlderTypeInfo* t) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return find_slot_t(m, t, key, NULL) != NULL;
}

void* alder_map_find(AlderMap* m, const void* key) { return alder_map_find_t(m, key, m->header.type); }

void* alder_map_get(AlderMap* m, const void* key, const AlderLoc* loc) {
    return alder_map_get_t(m, key, loc, m->header.type);
}

int8_t alder_map_contains(AlderMap* m, const void* key) { return alder_map_contains_t(m, key, m->header.type); }

/// What a shared map is given is shared too (§22).
__attribute__((noinline)) static void share_entry(Type* t, const void* key, void* value) {
    if (t->key_kind == ALDER_KEY_STRING) alder_share(*(AlderObject* const*)key);
    if (value)
        for (int64_t k = 0; k < rt_ref_count(t->elem); ++k) alder_share(*rt_ref_at(t->elem, value, k));
}

/// A key seen for the first time: its entry (or B-tree slot), with the key stored and counted.
__attribute__((noinline)) static char* add_key(AlderMap* m, Type* t, const void* key) {
    char* key_slot;
    char* slot;
    if (is_ordered(t)) {
        int at;
        AlderBNode* x = bt_add(m, key, &at);
        key_slot = bt_key(x, at);
        slot = bt_value(t, x, at);
    } else {
        char* entry = hash_add(m, t, key, key_hash(t, key));
        key_slot = entry + ENTRY_KEY;
        slot = entry + entry_value(t);
    }
    retain_key(t, key_slot);
    ++m->len;
    ++m->version;
    return slot;
}

__attribute__((always_inline)) void alder_map_set_t(AlderMap* m, const void* key, void* value, const AlderTypeInfo* t) {
    rt_lock_if_shared((AlderObject*)m, 1);
    size_t size = (size_t)t->elem_size;
    if (m->header.flags & ALDER_OBJ_SHARED) share_entry(t, key, value);
    char* slot = find_slot_t(m, t, key, NULL);
    if (slot) {
        if (!is_set(t)) {
            release_value(t, slot);
            memcpy(slot, value, size);
        }
        return;
    }
    slot = add_key(m, t, key);
    if (size) memcpy(slot, value, size);
}

void alder_map_set(AlderMap* m, const void* key, void* value) { alder_map_set_t(m, key, value, m->header.type); }

int8_t alder_map_delete(AlderMap* m, const void* key, void* value_out) {
    rt_lock_if_shared((AlderObject*)m, 1);
    Type* t = m->header.type;
    char* key_slot;
    char* slot = find_slot(m, key, &key_slot);
    if (!slot) return 0;
    if (!is_set(t)) {
        if (value_out)
            memcpy(value_out, slot, (size_t)t->elem_size);
        else
            release_value(t, slot);
    }
    uint64_t stored; // the map's own key, released once it's out of the structure
    memcpy(&stored, key_slot, 8);
    if (is_ordered(t)) {
        bt_remove(m, key);
    } else {
        memset(key_slot - ENTRY_KEY, 0, 8); // a tombstone
    }
    release_key(t, (const char*)&stored);
    --m->len;
    ++m->version;
    return 1;
}

void alder_map_pop(AlderMap* m, const void* key, void* value_out, const AlderLoc* loc) {
    rt_lock_if_shared((AlderObject*)m, 1);
    if (!alder_map_delete(m, key, value_out)) panic_missing(m->header.type, key, loc);
}

// ---- lists of keys and values ----

typedef struct {
    Type* type;
    AlderList* list;
    int values;           // 0: keys, 1: values, 2: (key, value) tuples
    int64_t value_offset; // for tuples: where the value goes in the element
} ListCtx;

static void append_to_list(void* ctx, char* key, char* value) {
    ListCtx* c = ctx;
    AlderList* list = c->list;
    if (list->len == list->cap) alder_list_grow(list, list->len + 1); // `range` doesn't know its length
    int64_t size = list->header.type->elem_size;
    char* at = (char*)list->data + list->len * size;
    if (c->values == 2) {
        memset(at, 0, (size_t)size);
        memcpy(at, key, (size_t)c->type->key_size);
        retain_key(c->type, key);
        memcpy(at + c->value_offset, value, (size_t)c->type->elem_size);
        for (int64_t k = 0; k < rt_ref_count(c->type->elem); ++k) rt_retain(value_object(c->type, value, k));
    } else if (c->values) {
        memcpy(at, value, (size_t)size);
        for (int64_t k = 0; k < rt_ref_count(c->type->elem); ++k) rt_retain(value_object(c->type, value, k));
    } else {
        memcpy(at, key, (size_t)size);
        retain_key(c->type, key);
    }
    ++list->len;
}

static AlderList* to_list(AlderMap* m, const AlderTypeInfo* list_type, int values, int64_t value_offset) {
    ListCtx ctx = {m->header.type, alder_list_new(list_type, m->len), values, value_offset};
    map_each(m, append_to_list, &ctx);
    return ctx.list;
}

AlderList* alder_map_keys(AlderMap* m, const AlderTypeInfo* list_type) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return to_list(m, list_type, 0, 0);
}
AlderList* alder_map_values(AlderMap* m, const AlderTypeInfo* list_type) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return to_list(m, list_type, 1, 0);
}
AlderList* alder_map_items(AlderMap* m, const AlderTypeInfo* list_type, int64_t value_offset) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return to_list(m, list_type, 2, value_offset);
}

// ---- set operations ----

typedef struct {
    AlderMap* other;
    AlderMap* out;
    int keep_if_in_other; // -1: always
} SetOpCtx;

static void set_op_visit(void* ctx, char* key, char* value) {
    (void)value;
    SetOpCtx* c = ctx;
    if (c->keep_if_in_other < 0 || (find_slot(c->other, key, NULL) != NULL) == c->keep_if_in_other)
        alder_map_set(c->out, key, NULL);
}

static AlderMap* set_op(AlderMap* a, AlderMap* b, int keep) {
    SetOpCtx ctx = {b, alder_map_new(a->header.type), keep};
    map_each(a, set_op_visit, &ctx);
    if (keep < 0) { // union: then b's elements
        ctx.other = a;
        map_each(b, set_op_visit, &ctx);
    }
    return ctx.out;
}

static void lock_both(AlderMap* a, AlderMap* b) {
    rt_lock_if_shared((AlderObject*)a, 0);
    rt_lock_if_shared((AlderObject*)b, 0);
}

AlderMap* alder_set_union(AlderMap* a, AlderMap* b) {
    lock_both(a, b);
    return set_op(a, b, -1);
}
AlderMap* alder_set_intersection(AlderMap* a, AlderMap* b) {
    lock_both(a, b);
    return set_op(a, b, 1);
}
AlderMap* alder_set_difference(AlderMap* a, AlderMap* b) {
    lock_both(a, b);
    return set_op(a, b, 0);
}

// ---- ordered only ----

static void* end_key(AlderMap* m, int last, const AlderLoc* loc) {
    int at;
    AlderBNode* x = bt_end(m, last, &at);
    if (!x) {
        const char* msg = is_set(m->header.type) ? (last ? "last() of an empty set" : "first() of an empty set")
                                                 : (last ? "last() of an empty map" : "first() of an empty map");
        alder_panic(msg, (int64_t)strlen(msg), loc);
    }
    return bt_key(x, at);
}

void* alder_map_first(AlderMap* m, const AlderLoc* loc) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return end_key(m, 0, loc);
}
void* alder_map_last(AlderMap* m, const AlderLoc* loc) {
    rt_lock_if_shared((AlderObject*)m, 0);
    return end_key(m, 1, loc);
}

/// Append the keys of `x`'s subtree in [lo, hi); returns 0 once past `hi`.
static int bt_range(Type* t, AlderBNode* x, const void* lo, const void* hi, ListCtx* ctx) {
    if (!x) return 1;
    Probe p = probe_of(t, lo);
    for (int i = bt_lower_bound(t, x, &p); i <= x->n; ++i) {
        if (!x->leaf && !bt_range(t, x->child[i], lo, hi, ctx)) return 0;
        if (i == x->n) break;
        if (key_cmp(t, bt_key(x, i), hi) >= 0) return 0;
        append_to_list(ctx, bt_key(x, i), NULL);
    }
    return 1;
}

AlderList* alder_map_range(AlderMap* m, const void* lo, const void* hi, const AlderTypeInfo* list_type) {
    rt_lock_if_shared((AlderObject*)m, 0);
    ListCtx ctx = {m->header.type, alder_list_new(list_type, 0), 0, 0};
    bt_range(m->header.type, m->root, lo, hi, &ctx);
    return ctx.list;
}

// ---- loops ----

void alder_map_iter_init(AlderMap* m, AlderMapIter* it) {
    rt_lock_if_shared((AlderObject*)m, 0);
    it->version = m->version;
    it->pos = 0;
    it->last = 0;
}

int8_t alder_map_next(AlderMap* m, AlderMapIter* it, void** key_out, void** value_out, const AlderLoc* loc) {
    rt_lock_if_shared((AlderObject*)m, 0);
    Type* t = m->header.type;
    if (it->version != m->version) {
        const char* msg =
            is_set(t) ? "the set was changed while looping over it" : "the map was changed while looping over it";
        alder_panic(msg, (int64_t)strlen(msg), loc);
    }
    if (is_ordered(t)) {
        int at;
        AlderBNode* x = it->pos ? bt_next(m, &it->last, &at) : bt_end(m, 0, &at);
        if (!x) return 0;
        it->pos = 1;
        memcpy(&it->last, bt_key(x, at), 8);
        *key_out = bt_key(x, at);
        if (value_out) *value_out = bt_value(t, x, at);
        return 1;
    }
    while (it->pos < m->used) {
        char* entry = entry_at(m, it->pos++);
        if (!entry_hash(entry)) continue;
        *key_out = entry + ENTRY_KEY;
        if (value_out) *value_out = entry + entry_value(t);
        return 1;
    }
    return 0;
}

// ---- equality and formatting ----

typedef struct {
    AlderMap* other;
    int8_t (*value_eq)(const void*, const void*, const AlderLoc*);
    const AlderLoc* loc;
    int equal;
} EqCtx;

static void eq_visit(void* ctx, char* key, char* value) {
    EqCtx* c = ctx;
    if (!c->equal) return;
    char* slot = find_slot(c->other, key, NULL);
    c->equal = slot && (!c->value_eq || c->value_eq(value, slot, c->loc));
}

int8_t alder_map_eq(AlderMap* a, AlderMap* b, int8_t (*value_eq)(const void*, const void*, const AlderLoc*),
                    const AlderLoc* loc) {
    lock_both(a, b);
    if (a == b) return 1;
    if (a->len != b->len) return 0;
    EqCtx ctx = {b, value_eq, loc, 1};
    map_each(a, eq_visit, &ctx);
    return (int8_t)ctx.equal;
}

typedef struct {
    AlderBuf* buf;
    Type* type;
    void (*format_value)(AlderBuf*, const void*, const AlderLoc*);
    const AlderLoc* loc;
    int first;
} FormatCtx;

static void format_visit(void* ctx, char* key, char* value) {
    FormatCtx* c = ctx;
    if (!c->first) alder_buf_lit(c->buf, ", ", 2);
    c->first = 0;
    format_key(c->buf, c->type, key);
    if (c->format_value) {
        alder_buf_lit(c->buf, ": ", 2);
        c->format_value(c->buf, value, c->loc);
    }
}

void alder_buf_map(AlderBuf* buf, AlderMap* m, void (*format_value)(AlderBuf*, const void*, const AlderLoc*),
                   const AlderLoc* loc) {
    rt_lock_if_shared((AlderObject*)m, 0);
    if (m->len == 0 && is_set(m->header.type)) {
        alder_buf_lit(buf, "set()", 5);
        return;
    }
    FormatCtx ctx = {buf, m->header.type, format_value, loc, 1};
    alder_buf_lit(buf, "{", 1);
    map_each(m, format_visit, &ctx);
    alder_buf_lit(buf, "}", 1);
}

// ============================================================================
// Freeing, deep copies and freezing (called from core.c)
// ============================================================================

void rt_map_free_contents(AlderMap* m) {
    Type* t = m->header.type;
    if (is_ordered(t)) {
        bt_free(t, m->root);
        return;
    }
    for (int64_t e = 0; e < m->used; ++e) {
        char* entry = entry_at(m, e);
        if (!entry_hash(entry)) continue;
        release_key(t, entry + ENTRY_KEY);
        release_value(t, entry + entry_value(t));
    }
    free(m->entries);
    free(m->index);
}

typedef struct {
    Type* type;
    void (*visit)(AlderObject* child, void* ctx);
    void* ctx;
} RefsCtx;

static void refs_visit(void* ctx, char* key, char* value) {
    (void)key;
    RefsCtx* c = ctx;
    for (int64_t k = 0; k < rt_ref_count(c->type->elem); ++k) {
        AlderObject* obj = value_object(c->type, value, k);
        if (obj) c->visit(obj, c->ctx);
    }
}

static void keys_visit(void* ctx, char* key, char* value) {
    (void)value;
    RefsCtx* c = ctx;
    AlderObject* obj = *(AlderObject**)key;
    if (obj) c->visit(obj, c->ctx);
}

void rt_map_visit_keys(AlderMap* m, void (*visit)(AlderObject* child, void* ctx), void* ctx) {
    Type* t = m->header.type;
    if (t->key_kind != ALDER_KEY_STRING || !m->len) return;
    RefsCtx c = {t, visit, ctx};
    map_each(m, keys_visit, &c);
}

void rt_map_visit_refs(AlderMap* m, void (*visit)(AlderObject* child, void* ctx), void* ctx) {
    Type* t = m->header.type;
    if (!rt_ref_count(t->elem) || !m->len) return;
    RefsCtx c = {t, visit, ctx};
    map_each(m, refs_visit, &c);
}

void rt_map_clear(AlderMap* m) {
    rt_map_free_contents(m);
    m->len = 0;
    ++m->version;
    m->used = 0;
    m->entry_cap = 0;
    m->index_cap = 0;
    m->index = NULL;
    m->entries = NULL;
    m->root = NULL;
    m->cached_key = NULL;
    m->cached_slot = NULL;
}

typedef struct {
    AlderMap* copy;
    CopyMemo* memo;
    char* value; // scratch space for one value
} CopyCtx;

static void copy_visit(void* ctx, char* key, char* value) {
    CopyCtx* c = ctx;
    Type* t = c->copy->header.type;
    if (c->value) {
        memcpy(c->value, value, (size_t)t->elem_size);
        for (int64_t k = 0; k < rt_ref_count(t->elem); ++k) {
            if (rt_holds_modifiable(t->elem)) {
                AlderObject* obj = rt_deep_copy(value_object(t, value, k), c->memo, 1);
                memcpy(rt_ref_at(t->elem, c->value, k), &obj, sizeof obj); // a view keeps its start and length
            } else {
                AlderObject* shared = rt_share(value_object(t, value, k)); // a string
                memcpy(rt_ref_at(t->elem, c->value, k), &shared, sizeof shared);
            }
        }
    }
    if (rt_copying_out && t->key_kind == ALDER_KEY_STRING) { // a key in a region's arena: copied too
        AlderObject* old = (AlderObject*)load_string(key);
        AlderObject* fresh = rt_share(old);
        alder_map_set(c->copy, &fresh, c->value);
        rt_release(fresh); // the map holds it now
        return;
    }
    alder_map_set(c->copy, key, c->value);
}

AlderObject* rt_map_deep_copy(AlderMap* m, CopyMemo* memo, int nested) {
    Type* t = m->header.type;
    AlderMap* copy = alder_map_new(t);
    // Remember this copy before copying what it holds, so an object reached twice is copied once.
    if (nested || rt_holds_modifiable(t->elem)) rt_memo_put(memo, &m->header, &copy->header);
    CopyCtx ctx = {copy, memo, t->elem_size ? rt_malloc((size_t)t->elem_size) : NULL};
    map_each(m, copy_visit, &ctx);
    free(ctx.value);
    return &copy->header;
}

typedef struct {
    int unique;
    Type* type;
} UniqueCtx;

static void unique_visit(void* ctx, char* key, char* value) {
    (void)key;
    UniqueCtx* c = ctx;
    for (int64_t k = 0; k < rt_ref_count(c->type->elem); ++k)
        if (c->unique && !rt_deeply_unique(value_object(c->type, value, k))) c->unique = 0;
}

int rt_map_deeply_unique(const AlderMap* m) {
    if (!rt_holds_modifiable(m->header.type->elem)) return 1;
    UniqueCtx ctx = {1, m->header.type};
    map_each(m, unique_visit, &ctx);
    return ctx.unique;
}

static void freeze_visit(void* ctx, char* key, char* value) {
    (void)key;
    Type* t = ctx;
    for (int64_t k = 0; k < rt_ref_count(t->elem); ++k) rt_freeze(value_object(t, value, k));
}

void rt_map_freeze(AlderMap* m) {
    if (rt_holds_modifiable(m->header.type->elem)) map_each(m, freeze_visit, (void*)m->header.type);
}
