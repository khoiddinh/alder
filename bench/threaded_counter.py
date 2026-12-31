# Threaded counter: see threaded_counter.adr. A lock around each increment.
import threading

THREADS = 8
N = 200000


def work(counts, lock, seed, results, t):
    x = seed
    for _ in range(N):
        with lock:
            counts[0] += 1
        for _ in range(20):
            x = (x * 1103515245 + 12345) % 2147483648
    results[t] = x


def main():
    counts = [0]
    lock = threading.Lock()
    results = [0] * THREADS
    threads = [threading.Thread(target=work, args=(counts, lock, t, results, t)) for t in range(THREADS)]
    for th in threads:
        th.start()
    check = 0
    for t, th in enumerate(threads):
        th.join()
        check = (check + results[t]) % 1000000007
    print(counts[0], check)


main()
