# Benchmark results

Each benchmark is written three times: `name.adr`, `name.cpp` and `name.py`. `make bench` (or `python3 bench/run.py`) builds Alder and C++ at `-O2`, checks that all three print the same checksums, and times them. Compiled programs report the best of 5 runs and Python a single run. `BENCH_ARGS=--no-python` skips Python, which takes about 20 s.

The target (Alder.md, "Benchmarks") is within about 1.5× of C++ and 50–100× faster than Python.

`threaded_counter` and `shared_read` (added in §22) and `int_map` (added in §23) are in the history table below.

## Baseline: end of §9

Apple M3 Pro, Homebrew clang 23.1.7 (`-O2 -ffp-contract=off` for C++), Python 3.13.

| benchmark | Alder | C++ | Alder / C++ | Python | Python / Alder |
|---|--:|--:|--:|--:|--:|
| merge_sort | 132 ms | 79 ms | 1.66× | 3514 ms | 27× |
| nbody | 143 ms | 120 ms | 1.19× | 8850 ms | 62× |
| spectral_norm | 41 ms | 39 ms | 1.06× | 6544 ms | 160× |
| string_building | 150 ms | 31 ms | 4.79× | 378 ms | 3× |
| word_count | 615 ms | 234 ms | 2.63× | 493 ms | 1× |

What the slow ones spend their time on, found with `with perftime(...)` blocks:

- **string_building**: building takes about 110 ms and scanning about 45 ms.
  - `str(i)` writes into a buffer and then copies it into a new string, so it allocates twice. C++'s `to_string` allocates nothing for short strings.
  - `for c in s` compares one-character strings through a runtime call.
  - Before §9, `s += t` copied the whole string each time, so this benchmark took minutes. Now it appends in place when nothing else holds the string.
- **word_count**: the B-tree count takes 350 ms, the words 120 ms and the hash count 55 ms; the whole C++ program takes 234 ms.
  - Every comparison inside a B-tree node follows a pointer to the string.
  - `m[w] = m.get(w, 0) + 1` looks the key up twice. A cache of the last key found makes the second lookup cheap (it brought the B-tree count down from 515 ms).
  - Making the words has the same two allocations as `str(i)`.
- **merge_sort**: every `xs[i]` is bounds-checked; not yet profiled further.

Inline, type-specialised maps, bounds-check elimination and a faster allocator are planned in §23 (plan.md).

## History

Re-run at the end of each section. Add a row when a number moves by more than about 10%, and say why.

| after | benchmark | Alder / C++ | note |
|---|---|--:|---|
| §9 | all | see above | baseline |
| §10 | binary_trees | 1.85× | added (Alder 537 ms, C++ 290 ms, Python 3727 ms: 7× slower than Alder). Until optionals (§11), the Alder version is an interface with `Leaf` and `Branch` classes, so each `check` is an interface call; the C++ and Python versions test for null children. Every node is a separate allocation and free in all three; not profiled further yet. The other benchmarks are unchanged. |
| §11 | binary_trees | 1.82× | rewritten with `Node?` children, like the C++ and Python versions (Alder 539 ms, C++ 295 ms). About the same as the `Leaf`/`Branch` version: the direct `check` calls save the interface calls, while each `case l:` binding counts its node up and down (borrowing such bindings is a §23 item). |
| §13 | nbody | 1.09× | rewritten as a list of `Body` structs in all three languages (C++ `std::vector<Body>`, Python a `__slots__` class), updated in place with `bodies[i].vx -= …` and `for ref` (Alder 100 ms, C++ 92 ms, Python 8217 ms). Three compiler changes got it there from 2.2×: TBAA tags on struct fields and list headers, so a store to a field doesn't make the optimiser reload the list's data pointer; panics marked `nounwind` and as only reading memory; and the loop and SLP vectorisers turned on at `-O2`. The bounds checks still keep LICM from hoisting the list loads (§23). The other benchmarks are unchanged within noise. |
| §14 | all | unchanged | generics add no run-time cost (each use is compiled as ordinary code); the numbers moved within noise. |
| §15 | binary_trees | 2.04× | `Node` has fields of its own type, so every node is tracked by the cycle collector (Alder 592 ms, C++ 290 ms; was 542 ms). Linking each node into the collector's list costs little; the first version scanned the long-lived tree at every collection and took 853 ms. Two generations and a young-collection interval that doubles while collections find nothing (trees have no cycles) brought it down. The other benchmarks have no cyclic types and are unchanged. |
| §20 | binary_trees | 2.08× (1.24× with a region) | unchanged; the benchmark doesn't use `region:`. With `make(depth).check()` wrapped in a `region:` (each tree dies at the end of its iteration), Alder takes 360 ms instead of 600 ms against C++'s 290 ms: nodes become pointer bumps in a reused arena, with no counting, no cycle-collector tracking and no frees. |
| §21 | binary_trees | 2.08× (1.17× with a region and `@nogc`) | unchanged as written. Marking `check` `@nogc` removes the counting of each `case l:` binding: 560 ms instead of 590 ms on its own, and 340 ms with the region as well (C++ 290 ms). `@nogc` was removed again with attributes on 2026-12-31 (plan.md, last TODO). |
| §22 | threaded_counter | 1.26× | added: 8 threads each add 1 to one shared counter 200,000 times, with private arithmetic between (Alder 220 ms, C++ 175 ms with a `std::mutex` around each increment, Python 3975 ms with a `threading.Lock`: 18× slower than Alder). Each `counts[0] += 1` checks the list's flags, takes the shared-access lock and gives it back at the statement's end. Programs that don't spawn compile as before; the other benchmarks are unchanged (spectral_norm measures 46 ms both before and after this section). |
| §22 | threaded_counter | 1.03–1.19× | per-object reader-writer locks replace the global lock, and lock waits back off exponentially (Alder 181–208 ms over four runs, C++ 175 ms; without the backoff it was 280–390 ms). |
| §22 | shared_read | 15× | added: 8 threads each sum one shared 100,000-int list 50 times (Alder 107 ms, C++ 7 ms reading with no lock, Python 1244 ms: 12× slower than Alder). Each element read takes and gives back the list's read lock; readers don't wait for each other (8 threads: 0.25 s vs 1 thread 0.77 s on the same work per thread; with the old global lock 8 threads took 1.28 s). A `copy` or `final` list reads with no lock. |
| §22 | shared_read | 1.9–2.3× | reads of numbers take no lock: the version is checked before and after each read (Alder 16–17 ms, C++ 7–8 ms; was 99–107 ms). `threaded_counter` 0.95× (166 ms; writes still lock). |
| §22 | shared_read | 2.2–2.4× | references read without locks too, with deferred freeing of shared objects: each loop step stores the thread's epoch (Alder 18–19 ms, C++ 8 ms); check-ins are a countdown with a runtime call every 128. `threaded_counter` 1.15–1.2× in most runs, 0.93× in some (very noisy: a contended lock); check-ins cost about 4% of it. |
| §23 | string_building | 1.52× | the runtime's bitcode is linked into optimised programs, so small runtime functions are inlined: string `==` and ASCII `s[i]` (scan 45 → 7.5 ms). Formatting starts in a 64-byte buffer inside `AlderBuf` and formats integers by hand instead of with `snprintf` (build 111 → 43 ms). Alder 48 ms, C++ 31 ms. |
| §23 | word_count | 1.40× | a per-thread size-class allocator for objects (`runtime/pool.c`), B-tree nodes that keep a summary of each string key so comparisons rarely read the strings, and hash bits in the hash index (Alder 326 ms, C++ 233 ms; was 651 ms). By phase, against C++: words 50 vs 29 ms, hash count 72 vs 35 ms, B-tree count 201 vs 189 ms. |
| §23 | binary_trees | 1.12× | the allocator and runtime inlining (Alder 326 ms, C++ 290 ms; was 525–616 ms). |
| §23 | string_building | 1.19× | `s += str(i)` formats `i` straight onto the end of `s` (no string made for it); joins of strings and `str(x)` build one string through a buffer (Alder 37 ms, C++ 32 ms; was 48 ms). `word_count` 1.01× (235 ms) with it: `"w" + str(n)` makes one string, not two. |
| §23 | word_count | 1.08× | hash entries keep a summary of their string key (as the B-tree does), and the map remembers the summary of the key it last found, so short keys match without reading the map's copy (a cache miss); short compares are inline, not `memcmp` (Alder 246 ms, C++ 228 ms; was 320 ms). |
| §23 | merge_sort | 1.47× | a list index is checked with one unsigned compare, the negative case worked out only when it fails; borrowed object parameters are marked dereferenceable, so their length and data load before loops (Alder 118 ms, C++ 80 ms). The others moved within noise: nbody 1.09–1.13×, spectral_norm 1.17–1.2×, shared_read 2.3×, threaded_counter 1.08×. |
| §23 | int_map | 1.72× | added: five million pseudo-random int keys from 200,000 counted with `m[k] = m.get(k, 0) + 1`, then looked up and half popped (Alder 80 ms, C++ 46 ms with `++counts[k]`, Python 2150 ms: 27× slower than Alder). Map lookups are specialised to their types: generated code calls the runtime's `_t` entry points with the map's constant type info, and once inlined every choice made on the key kind and entry layout folds away, so an int key is hashed and compared inline. On the counting loop alone this took 243 ms to 69 ms (C++ 36 ms); the rest of the gap is the second lookup that Python's idiom makes, which the last-found cache makes cheap but not free. `word_count` 0.96× (Alder 237 ms, C++ 246 ms). |
