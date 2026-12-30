# Word counting: see word_count.adr. Python has no sorted map, so the second count goes in a
# dict that is sorted at the end, the usual Python idiom.
N = 1000000
VOCABULARY = 50000


def words():
    out = []
    seed = 7
    for _ in range(N):
        seed = (seed * 1103515245 + 12345) % 2147483648
        out.append("w" + str(seed % VOCABULARY))
    return out


def main():
    ws = words()
    counts = {}
    for w in ws:
        counts[w] = counts.get(w, 0) + 1
    sorted_counts = {}
    for w in ws:
        sorted_counts[w] = sorted_counts.get(w, 0) + 1
    sorted_counts = dict(sorted(sorted_counts.items()))
    most = 0
    for _, c in counts.items():
        if c > most:
            most = c
    keys = list(sorted_counts)
    print(len(counts), len(sorted_counts), most, keys[0], keys[-1], str(counts == sorted_counts).lower())


main()
