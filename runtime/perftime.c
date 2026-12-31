// `with perftime("label"):` (§9).
//
// Generated code keeps one AlderPerfSite per timed function or label (a static global),
// reads the clock at the start, and calls alder_perf_record at the end. The first record
// registers the site and, once per program, an exit handler that prints the table to stderr:
// at the end of `main`, and after a panic too, since panics leave through exit().
//
// Any thread can record: a lock keeps the totals whole (timing a block costs far more).
#include "alder_rt.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static AlderPerfSite* sites; // in order of first use
static int registered_report;
static pthread_mutex_t perf_mu = PTHREAD_MUTEX_INITIALIZER;

uint64_t alder_perf_now(void) {
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); // the cheapest monotonic clock there
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

void alder_perf_record(AlderPerfSite* site, uint64_t start) {
    uint64_t elapsed = alder_perf_now() - start;
    pthread_mutex_lock(&perf_mu);
    if (site->calls == 0) {
        site->min_ns = elapsed;
        if (!site->registered) {
            site->registered = 1;
            AlderPerfSite** end = &sites;
            while (*end) end = &(*end)->next;
            *end = site;
        }
        if (!registered_report) {
            registered_report = 1;
            atexit(alder_perf_report);
        }
    }
    ++site->calls;
    site->total_ns += elapsed;
    if (elapsed < site->min_ns) site->min_ns = elapsed;
    if (elapsed > site->max_ns) site->max_ns = elapsed;
    pthread_mutex_unlock(&perf_mu);
}

/// A duration with a unit chosen to keep 3–4 significant digits: "812.4 ms", "6.77 ms".
static void format_duration(char* out, size_t size, double ns) {
    static const char* const units[] = {"ns", "us", "ms", "s"};
    int unit = 0;
    while (unit < 3 && ns >= 1000) {
        ns /= 1000;
        ++unit;
    }
    int decimals = unit == 0 ? 0 : ns >= 100 ? 1 : 2;
    snprintf(out, size, "%.*f %s", decimals, ns, units[unit]);
}

void alder_perf_report(void) {
    size_t count = 0;
    int width = (int)strlen("perftime");
    for (AlderPerfSite* s = sites; s; s = s->next) {
        ++count;
        int len = (int)strlen(s->name);
        if (len > width) width = len;
    }
    if (count == 0) return;
    AlderPerfSite** sorted = malloc(count * sizeof *sorted);
    if (!sorted) return;
    // Largest total first; an insertion sort, so equal totals keep the order of first use.
    size_t i = 0;
    for (AlderPerfSite* s = sites; s; s = s->next) {
        size_t j = i++;
        for (; j > 0 && sorted[j - 1]->total_ns < s->total_ns; --j) sorted[j] = sorted[j - 1];
        sorted[j] = s;
    }

    fflush(stdout);
    fprintf(stderr, "%-*s %10s %11s %11s %11s %11s\n", width, "perftime", "calls", "total", "mean", "min", "max");
    for (i = 0; i < count; ++i) {
        AlderPerfSite* s = sorted[i];
        char total[32], mean[32], min[32], max[32];
        format_duration(total, sizeof total, (double)s->total_ns);
        format_duration(mean, sizeof mean, (double)s->total_ns / (double)s->calls);
        format_duration(min, sizeof min, (double)s->min_ns);
        format_duration(max, sizeof max, (double)s->max_ns);
        fprintf(stderr, "%-*s %10lld %11s %11s %11s %11s\n", width, s->name, (long long)s->calls, total, mean, min,
                max);
    }
    free(sorted);
}
