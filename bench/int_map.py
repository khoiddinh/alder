# Integer keys: see int_map.adr.
N = 5000000
KEYS = 200000


def main():
    counts = {}
    seed = 1
    for _ in range(N):
        seed = (seed * 1103515245 + 12345) % 2147483648
        k = seed % KEYS
        counts[k] = counts.get(k, 0) + 1
    total = 0
    for k in range(KEYS):
        if k in counts:
            total += counts[k]
    removed = 0
    for k in range(0, KEYS, 2):
        if k in counts:
            removed += counts.pop(k)
    print(len(counts), total, removed)


main()
