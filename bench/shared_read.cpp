// Shared reads: see shared_read.adr. C++ reads the vector with no lock at all, as a C++
// program does with data nobody writes.
#include <cstdio>
#include <thread>
#include <vector>

constexpr long THREADS = 8;
constexpr long N = 100000;
constexpr long REPS = 50;

int main() {
    std::vector<long> xs;
    for (long i = 0; i < N; ++i) xs.push_back(i % 1000);
    std::vector<long> results(THREADS);
    std::vector<std::thread> threads;
    for (long t = 0; t < THREADS; ++t)
        threads.emplace_back([&, t] {
            long s = 0;
            for (long r = 0; r < REPS; ++r)
                for (long i = 0; i < (long)xs.size(); ++i) {
                    s += xs[i];
                    asm volatile("" : "+r"(s)); // keep each step, as Alder does (no vectorising the sum)
                }
            results[t] = s;
        });
    long check = 0;
    for (long t = 0; t < THREADS; ++t) {
        threads[t].join();
        check += results[t];
    }
    std::printf("%ld\n", check);
}
