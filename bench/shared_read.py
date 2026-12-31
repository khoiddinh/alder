# Shared reads: see shared_read.adr.
import threading

THREADS = 8
N = 100000
REPS = 50


def total(xs, results, t):
    s = 0
    for _ in range(REPS):
        for i in range(len(xs)):
            s += xs[i]
    results[t] = s


def main():
    xs = [i % 1000 for i in range(N)]
    results = [0] * THREADS
    threads = [threading.Thread(target=total, args=(xs, results, t)) for t in range(THREADS)]
    for th in threads:
        th.start()
    for th in threads:
        th.join()
    print(sum(results))


main()
