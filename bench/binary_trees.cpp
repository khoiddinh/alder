// Binary trees: see binary_trees.adr. Nodes with null children, allocated one by one with
// `new`, as in the plain C++ versions of the program.
#include <cstdio>

constexpr int MAX_DEPTH = 16;
constexpr int MIN_DEPTH = 4;

struct Node {
    Node* left = nullptr;
    Node* right = nullptr;
    ~Node() {
        delete left;
        delete right;
    }
    long check() const { return 1 + (left ? left->check() + right->check() : 0); }
};

static Node* make(int depth) {
    Node* n = new Node;
    if (depth > 0) {
        n->left = make(depth - 1);
        n->right = make(depth - 1);
    }
    return n;
}

int main() {
    Node* stretch = make(MAX_DEPTH + 1);
    std::printf("stretch %d %ld\n", MAX_DEPTH + 1, stretch->check());
    delete stretch;
    Node* longLived = make(MAX_DEPTH);
    for (int depth = MIN_DEPTH; depth <= MAX_DEPTH; depth += 2) {
        long iterations = 1L << (MAX_DEPTH - depth + MIN_DEPTH);
        long total = 0;
        for (long i = 0; i < iterations; ++i) {
            Node* t = make(depth);
            total += t->check();
            delete t;
        }
        std::printf("%ld %d %ld\n", iterations, depth, total);
    }
    std::printf("long lived %d %ld\n", MAX_DEPTH, longLived->check());
    delete longLived;
}
