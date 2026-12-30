# Merge sort: see merge_sort.adr.
N = 1000000


def sort(xs, tmp, lo, hi):
    if hi - lo < 2:
        return
    mid = (lo + hi) // 2
    sort(xs, tmp, lo, mid)
    sort(xs, tmp, mid, hi)
    i = lo
    j = mid
    k = lo
    while i < mid and j < hi:
        if xs[j] < xs[i]:
            tmp[k] = xs[j]
            j += 1
        else:
            tmp[k] = xs[i]
            i += 1
        k += 1
    while i < mid:
        tmp[k] = xs[i]
        i += 1
        k += 1
    while j < hi:
        tmp[k] = xs[j]
        j += 1
        k += 1
    for t in range(lo, hi):
        xs[t] = tmp[t]


def main():
    xs = []
    tmp = []
    seed = 42
    for _ in range(N):
        seed = (seed * 1103515245 + 12345) % 2147483648
        xs.append(seed)
        tmp.append(0)
    sort(xs, tmp, 0, N)
    check = 0
    for i in range(N):
        if i > 0 and xs[i - 1] > xs[i]:
            raise SystemExit("not sorted")
        check = (check * 31 + xs[i]) % 1000000007
    print(xs[0], xs[N // 2], xs[N - 1], check)


main()
