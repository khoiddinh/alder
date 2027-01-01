// Randomised test of the map runtime (runtime/map.c) against a plain array, for both the hash
// table and the B-tree: inserts, overwrites, removals and lookups, with the B-tree's invariants
// (key order, node sizes, equal leaf depth) checked as it goes; then loops, `range`, string
// keys, deep copies and `==`, ending with every object freed.
//
// It includes map.c to reach its internals; the rest comes from the alder_rt library.
#undef NDEBUG
#include "map.c"

#include <assert.h>
#include <stdio.h>

static int check_node(Type* t, AlderBNode* x, const void* lo, const void* hi, int depth, int* leafDepth, int isRoot) {
    if (!isRoot) assert(x->n >= BT_T - 1);
    assert(x->n <= BT_MAX);
    for (int i = 0; i < x->n; ++i) {
        if (i) assert(key_cmp(t, bt_key(x, i - 1), bt_key(x, i)) < 0);
        if (t->key_kind == ALDER_KEY_STRING) assert(x->prefix[i] == string_prefix(load_string(bt_key(x, i))));
        if (lo) assert(key_cmp(t, lo, bt_key(x, i)) < 0);
        if (hi) assert(key_cmp(t, bt_key(x, i), hi) < 0);
    }
    int count = x->n;
    if (x->leaf) {
        if (*leafDepth < 0) *leafDepth = depth;
        assert(*leafDepth == depth);
        return count;
    }
    for (int i = 0; i <= x->n; ++i)
        count += check_node(t, x->child[i], i ? bt_key(x, i - 1) : lo, i < x->n ? bt_key(x, i) : hi, depth + 1, leafDepth, 0);
    return count;
}

static void check(AlderMap* m) {
    if (!is_ordered(m->header.type)) return;
    if (!m->root) { assert(m->len == 0); return; }
    int ld = -1;
    assert(check_node(m->header.type, m->root, NULL, NULL, 0, &ld, 1) == m->len);
}

static AlderTypeInfo intMap(int ordered) {
    AlderTypeInfo t = {"map[int, int]", ALDER_KIND_MAP, ordered ? ALDER_TYPE_ORDERED : 0, 8, NULL, ALDER_KEY_INT, 8};
    return t;
}

static unsigned long long rng = 88172645463325252ull;
static unsigned long long next_random(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

enum { N = 3000 };

static void run_ints(int ordered) {
    AlderTypeInfo t = intMap(ordered);
    AlderMap* m = alder_map_new(&t);
    static int64_t ref[N];
    static int present[N];
    memset(present, 0, sizeof present);
    int64_t len = 0;
    for (int step = 0; step < 200000; ++step) {
        int64_t k = (int64_t)(next_random() % N) - N / 2;
        int idx = (int)(k + N / 2);
        int op = (int)(next_random() % 10);
        if (op < 5) {
            int64_t v = (int64_t)next_random();
            alder_map_set(m, &k, &v);
            if (!present[idx]) ++len;
            present[idx] = 1;
            ref[idx] = v;
        } else if (op < 8) {
            int64_t out = 0;
            int8_t had = alder_map_delete(m, &k, &out);
            assert(had == present[idx]);
            if (had) { assert(out == ref[idx]); --len; }
            present[idx] = 0;
        } else {
            int64_t* v = alder_map_find(m, &k);
            assert((v != NULL) == present[idx]);
            if (v) assert(*v == ref[idx]);
        }
        assert(m->len == len);
        if (step % 997 == 0) check(m);
    }
    // iteration covers everything once, sorted when ordered
    AlderMapIter it;
    alder_map_iter_init(m, &it);
    void* kp; void* vp;
    int64_t count = 0, prev = INT64_MIN;
    AlderLoc loc = {"f", "f", 1, 0};
    while (alder_map_next(m, &it, &kp, &vp, &loc)) {
        int64_t k = *(int64_t*)kp;
        assert(present[k + N / 2]);
        assert(*(int64_t*)vp == ref[k + N / 2]);
        if (ordered) assert(k > prev);
        prev = k;
        ++count;
    }
    assert(count == len);
    // range
    if (ordered) {
        AlderTypeInfo lt = {"list[int]", ALDER_KIND_LIST, 0, 8, NULL, 0, 0};
        int64_t lo = -100, hi = 250;
        AlderList* r = alder_map_range(m, &lo, &hi, &lt);
        int64_t expect = 0;
        for (int64_t k = lo; k < hi; ++k) if (present[k + N / 2]) ++expect;
        assert(r->len == expect);
        for (int64_t i = 1; i < r->len; ++i) assert(((int64_t*)r->data)[i - 1] < ((int64_t*)r->data)[i]);
        rt_release(&r->header);
    }
    // delete everything
    for (int64_t k = -N / 2; k < N / 2; ++k) alder_map_delete(m, &k, NULL);
    assert(m->len == 0);
    check(m);
    rt_release(&m->header);
    printf("ints ordered=%d ok\n", ordered);
}

static void run_strings(int ordered) {
    AlderTypeInfo t = {"map[string, string]", ALDER_KIND_MAP, ordered ? ALDER_TYPE_ORDERED : 0, 8, &alder_string_type, ALDER_KEY_STRING, 8};
    AlderMap* m = alder_map_new(&t);
    for (int i = 0; i < 5000; ++i) {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "key%d", (i * 7919) % 5000);
        AlderString* k = alder_str_new(buf, n);
        AlderString* v = alder_str_new(buf, n);
        alder_map_set(m, &k, &v); // takes v
        rt_release(&k->header);
    }
    assert(m->len == 5000);
    for (int i = 0; i < 5000; i += 2) {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "key%d", i);
        AlderString* k = alder_str_new(buf, n);
        assert(alder_map_delete(m, &k, NULL));
        rt_release(&k->header);
    }
    check(m);
    AlderMap* c = (AlderMap*)alder_deep_copy(&m->header);
    assert(alder_map_eq(m, c, NULL, NULL));
    rt_release(&m->header);
    rt_release(&c->header);
    printf("strings ordered=%d ok\n", ordered);
}

/// Keys made to test the B-tree's string prefixes: short and long, agreeing in their first 7
/// or 8 bytes, with NUL and high bytes, inserted, looked up and removed at random against a
/// plain array.
// Keys of 0 to 19 bytes, mostly sharing a start, in an ordered map (the B-tree's key
// summaries) or a hash map (the entries' summaries, and comparisons of each length).
static void run_tricky_strings(int ordered) {
    AlderTypeInfo t = {ordered ? "map{ordered}[string, int]" : "map[string, int]",
                       ALDER_KIND_MAP,
                       ordered ? ALDER_TYPE_ORDERED : 0,
                       8,
                       NULL,
                       ALDER_KEY_STRING,
                       8};
    AlderMap* m = alder_map_new(&t);
    enum { K = 600, MAX = 20 };
    static char text[K][MAX];
    static int lens[K], present[K];
    static int64_t values[K];
    memset(present, 0, sizeof present);
    static const char alphabet[] = {0, 'a', 'b', (char)0x7f, (char)0x80, (char)0xff};
    int count = 0;
    while (count < K) { // distinct keys, mostly sharing "abcdefg"
        int len = (int)(next_random() % MAX);
        char s[MAX];
        for (int i = 0; i < len; ++i)
            s[i] = next_random() % 4 ? "abcdefghijklmnopqrs"[i] : alphabet[next_random() % sizeof alphabet];
        int dup = 0;
        for (int j = 0; j < count && !dup; ++j) dup = lens[j] == len && memcmp(text[j], s, (size_t)len) == 0;
        if (dup) continue;
        memcpy(text[count], s, (size_t)len);
        lens[count++] = len;
    }
    int64_t len = 0;
    for (int step = 0; step < 100000; ++step) {
        int k = (int)(next_random() % K);
        AlderString* key = alder_str_new(text[k], lens[k]);
        int64_t v = step;
        switch (next_random() % 3) {
        case 0:
            alder_map_set(m, &key, &v);
            if (!present[k]) ++len;
            present[k] = 1;
            values[k] = v;
            break;
        case 1:
            assert(alder_map_delete(m, &key, NULL) == present[k]);
            if (present[k]) --len;
            present[k] = 0;
            break;
        default: {
            int64_t* found = alder_map_find(m, &key);
            assert((found != NULL) == present[k]);
            assert(!found || *found == values[k]);
        }
        }
        rt_release(&key->header);
        assert(m->len == len);
        if (step % 5000 == 0) check(m);
    }
    check(m);
    rt_release(&m->header);
    printf("tricky strings ok (%s)\n", ordered ? "ordered" : "hash");
}

int main(void) {
    run_ints(0); run_ints(1);
    run_strings(0); run_strings(1);
    run_tricky_strings(1);
    run_tricky_strings(0);
    long long live = (long long)(alder_alloc_count() - alder_free_count());
    printf("live objects: %lld\n", live);
    return live != 0;
}
