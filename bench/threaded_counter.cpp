// Threaded counter: see threaded_counter.adr. A mutex around each increment, as Alder's
// per-statement lock.
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

constexpr long THREADS = 8;
constexpr long N = 200000;

int main() {
    long count = 0;
    std::mutex mu;
    std::vector<long> results(THREADS);
    std::vector<std::thread> threads;
    for (long t = 0; t < THREADS; ++t) {
        threads.emplace_back([&, t] {
            long x = t;
            for (long i = 0; i < N; ++i) {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    count += 1;
                }
                for (int j = 0; j < 20; ++j) x = (x * 1103515245 + 12345) % 2147483648;
            }
            results[t] = x;
        });
    }
    long check = 0;
    for (long t = 0; t < THREADS; ++t) {
        threads[t].join();
        check = (check + results[t]) % 1000000007;
    }
    std::printf("%ld %ld\n", count, check);
}
