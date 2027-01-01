// Integer keys: see int_map.adr.
#include <cstdio>
#include <unordered_map>

int main() {
    const long N = 5000000, KEYS = 200000;
    std::unordered_map<long, long> counts;
    long seed = 1;
    for (long i = 0; i < N; ++i) {
        seed = (seed * 1103515245 + 12345) % 2147483648;
        ++counts[seed % KEYS];
    }
    long total = 0;
    for (long k = 0; k < KEYS; ++k) {
        auto it = counts.find(k);
        if (it != counts.end()) total += it->second;
    }
    long removed = 0;
    for (long k = 0; k < KEYS; k += 2) {
        auto it = counts.find(k);
        if (it != counts.end()) {
            removed += it->second;
            counts.erase(it);
        }
    }
    std::printf("%zu %ld %ld\n", counts.size(), total, removed);
}
