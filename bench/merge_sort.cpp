// Merge sort: see merge_sort.adr.
#include <cstdio>
#include <cstdlib>
#include <vector>

constexpr long N = 1000000;

static void sort(std::vector<long>& xs, std::vector<long>& tmp, long lo, long hi) {
    if (hi - lo < 2) return;
    long mid = (lo + hi) / 2;
    sort(xs, tmp, lo, mid);
    sort(xs, tmp, mid, hi);
    long i = lo, j = mid, k = lo;
    while (i < mid && j < hi) tmp[k++] = xs[j] < xs[i] ? xs[j++] : xs[i++];
    while (i < mid) tmp[k++] = xs[i++];
    while (j < hi) tmp[k++] = xs[j++];
    for (long t = lo; t < hi; ++t) xs[t] = tmp[t];
}

int main() {
    std::vector<long> xs, tmp;
    long seed = 42;
    for (long i = 0; i < N; ++i) {
        seed = (seed * 1103515245 + 12345) % 2147483648;
        xs.push_back(seed);
        tmp.push_back(0);
    }
    sort(xs, tmp, 0, N);
    long check = 0;
    for (long i = 0; i < N; ++i) {
        if (i > 0 && xs[i - 1] > xs[i]) std::abort();
        check = (check * 31 + xs[i]) % 1000000007;
    }
    std::printf("%ld %ld %ld %ld\n", xs[0], xs[N / 2], xs[N - 1], check);
}
