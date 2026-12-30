# Binary trees: see binary_trees.adr. Nodes with `None` children.
MAX_DEPTH = 16
MIN_DEPTH = 4


class Node:
    __slots__ = ("left", "right")

    def __init__(self, left, right):
        self.left = left
        self.right = right

    def check(self):
        if self.left is None:
            return 1
        return 1 + self.left.check() + self.right.check()


def make(depth):
    if depth == 0:
        return Node(None, None)
    return Node(make(depth - 1), make(depth - 1))


def main():
    print("stretch", MAX_DEPTH + 1, make(MAX_DEPTH + 1).check())
    long_lived = make(MAX_DEPTH)
    for depth in range(MIN_DEPTH, MAX_DEPTH + 1, 2):
        iterations = 1 << (MAX_DEPTH - depth + MIN_DEPTH)
        total = 0
        for _ in range(iterations):
            total += make(depth).check()
        print(iterations, depth, total)
    print("long lived", MAX_DEPTH, long_lived.check())


main()
