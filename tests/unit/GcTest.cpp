// The cycle collector (runtime/gc.c) on object graphs built by hand: what it frees, what it
// keeps, and that the counts it leaves are right.
extern "C" {
#include "alder_rt.h"
}

#include <gtest/gtest.h>

#include <cstddef>
#include <random>
#include <vector>

namespace {

constexpr uint32_t kGc = ALDER_TYPE_GC;

/// A class with two reference fields: `struct Node { a: Node?; b: Node? }`.
struct NodeObj {
    AlderObject header;
    AlderObject* a;
    AlderObject* b;
};
const int64_t nodeRefs[] = {offsetof(NodeObj, a), offsetof(NodeObj, b)};
AlderClassInfo nodeInfo = {
    {"Node", ALDER_KIND_CLASS, kGc, sizeof(NodeObj), nullptr, 0, 0}, 2, nodeRefs, nullptr, nullptr, nullptr};
/// The same, but not marked: the compiler found it can't be part of a cycle.
AlderClassInfo plainInfo = {
    {"Plain", ALDER_KIND_CLASS, 0, sizeof(NodeObj), nullptr, 0, 0}, 2, nodeRefs, nullptr, nullptr, nullptr};
/// `list[Node]`.
AlderTypeInfo listInfo = {"list[Node]", ALDER_KIND_LIST, kGc, sizeof(void*), &nodeInfo.base, 0, 0};

NodeObj* node(const AlderClassInfo& info = nodeInfo) {
    return reinterpret_cast<NodeObj*>(alder_object_new(&info.base));
}

AlderObject* obj(NodeObj* n) { return &n->header; }

/// Store a counted reference in a field.
void set(AlderObject*& field, AlderObject* to) {
    if (to) ++to->rc;
    field = to;
}

void release(AlderObject* o) {
    if (o && --o->rc == 0) alder_free(o);
}

AlderList* list(std::vector<AlderObject*> items) {
    AlderList* l = alder_list_new(&listInfo, static_cast<int64_t>(items.size()));
    for (AlderObject* item : items) {
        ++item->rc;
        static_cast<AlderObject**>(l->data)[l->len++] = item;
    }
    return l;
}

class GcTest : public ::testing::Test {
protected:
    void SetUp() override { alder_gc_collect(); } // start from nothing left over
    int64_t live() const { return alder_alloc_count() - alder_free_count(); }
};

TEST_F(GcTest, FreesTwoNodeCycle) {
    int64_t before = live();
    NodeObj* x = node();
    NodeObj* y = node();
    set(x->a, obj(y));
    set(y->a, obj(x));
    release(obj(x));
    release(obj(y));
    EXPECT_EQ(live(), before + 2); // counting alone can't free them
    EXPECT_EQ(alder_gc_collect(), 2);
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, FreesSelfLoop) {
    int64_t before = live();
    NodeObj* x = node();
    set(x->a, obj(x));
    release(obj(x));
    EXPECT_EQ(alder_gc_collect(), 1);
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, KeepsCycleReachableFromOutside) {
    int64_t before = live();
    NodeObj* x = node();
    NodeObj* y = node();
    set(x->a, obj(y));
    set(y->a, obj(x));
    release(obj(y)); // `x` is still held
    EXPECT_EQ(alder_gc_collect(), 0);
    EXPECT_EQ(x->header.rc, 2);
    EXPECT_EQ(y->header.rc, 1);
    EXPECT_EQ(x->a, obj(y)); // untouched
    release(obj(x));
    EXPECT_EQ(alder_gc_collect(), 2);
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, KeepsWhatAnUntrackedObjectHolds) {
    // An untracked object's references count as outside ones.
    int64_t before = live();
    NodeObj* holder = node(plainInfo);
    NodeObj* x = node();
    set(x->a, obj(x));
    set(holder->a, obj(x));
    release(obj(x));
    EXPECT_EQ(alder_gc_collect(), 0);
    release(obj(holder)); // frees the holder, leaving the loop
    EXPECT_EQ(alder_gc_collect(), 1);
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, FreesRingOfManyNodes) {
    int64_t before = live();
    constexpr int n = 5000;
    std::vector<NodeObj*> nodes;
    for (int i = 0; i < n; ++i) nodes.push_back(node());
    for (int i = 0; i < n; ++i) set(nodes[i]->a, obj(nodes[(i + 1) % n]));
    for (NodeObj* x : nodes) release(obj(x));
    EXPECT_EQ(alder_gc_collect(), n);
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, FreesCycleThroughList) {
    int64_t before = live();
    NodeObj* x = node();
    NodeObj* other = node();
    AlderList* l = list({obj(x), obj(other)});
    set(x->a, &l->header);
    release(&l->header);
    release(obj(other));
    release(obj(x));
    EXPECT_EQ(alder_gc_collect(), 3); // `other` too: only the garbage reached it
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, FreesWhatOnlyGarbageReaches) {
    int64_t before = live();
    NodeObj* x = node();
    NodeObj* tail = node(plainInfo); // untracked: freed by counting once the cycle lets go
    set(x->a, obj(x));
    set(x->b, obj(tail));
    release(obj(tail));
    release(obj(x));
    EXPECT_EQ(alder_gc_collect(), 1);
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, UntrackedTypesAreNotTracked) {
    int64_t tracked = alder_gc_tracked();
    NodeObj* x = node(plainInfo);
    EXPECT_EQ(alder_gc_tracked(), tracked);
    NodeObj* y = node();
    EXPECT_EQ(alder_gc_tracked(), tracked + 1);
    release(obj(x));
    release(obj(y));
    EXPECT_EQ(alder_gc_tracked(), tracked);
}

TEST_F(GcTest, CollectsAutomatically) {
    // Garbage cycles made without calling gc_collect() don't pile up.
    int64_t before = live();
    for (int i = 0; i < 200000; ++i) {
        NodeObj* x = node();
        NodeObj* y = node();
        set(x->a, obj(y));
        set(y->a, obj(x));
        release(obj(x));
        release(obj(y));
    }
    EXPECT_LT(live() - before, 100000);
    alder_gc_collect();
    EXPECT_EQ(live(), before);
}

TEST_F(GcTest, RandomGraphsKeepExactlyWhatRootsReach) {
    std::mt19937 rng(42);
    for (int round = 0; round < 20; ++round) {
        int64_t before = live();
        constexpr int n = 300;
        std::vector<NodeObj*> nodes;
        for (int i = 0; i < n; ++i) nodes.push_back(node(rng() % 4 ? nodeInfo : plainInfo));
        for (NodeObj* x : nodes) {
            // An untracked type can't lead back to itself, so an untracked node here is a leaf.
            if (x->header.type == &plainInfo.base) continue;
            if (rng() % 3) set(x->a, obj(nodes[rng() % n]));
            if (rng() % 3) set(x->b, obj(nodes[rng() % n]));
        }
        std::vector<NodeObj*> roots;
        for (NodeObj* x : nodes)
            if (rng() % 20 == 0)
                roots.push_back(x);
            else
                release(obj(x));
        // The roots and what they reach (`nodes` may hold dangling pointers now).
        std::vector<NodeObj*> reached(roots), work(roots);
        auto seen = [&](NodeObj* x) { return std::find(reached.begin(), reached.end(), x) != reached.end(); };
        while (!work.empty()) {
            NodeObj* x = work.back();
            work.pop_back();
            for (AlderObject* c : {x->a, x->b}) {
                auto* child = reinterpret_cast<NodeObj*>(c);
                if (child && !seen(child)) {
                    reached.push_back(child);
                    work.push_back(child);
                }
            }
        }
        alder_gc_collect();
        EXPECT_EQ(live(), before + static_cast<int64_t>(reached.size())) << "round " << round;
        for (NodeObj* x : reached) EXPECT_GT(x->header.rc, 0);
        for (NodeObj* x : roots) release(obj(x));
        alder_gc_collect();
        EXPECT_EQ(live(), before) << "round " << round;
    }
}

} // namespace
