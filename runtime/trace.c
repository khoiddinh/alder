// Stack traces for panics in programs built with -g.
//
// The compiler defines `alder_debug_traces` (1) in a program built with -g; the runtime's weak
// definition (0) is used otherwise. A panic then walks the stack with backtrace() and turns the
// addresses into functions and lines with the platform's symboliser, which reads the program's
// debug information: `atos` on macOS (it finds the .dSYM next to the binary), `addr2line` on
// Linux. The frames of the program's own code below the panic's line are printed as
// "called from". Nothing here runs unless a panic does, and if the symboliser isn't there the
// trace is just left out.

#include "internal.h"

#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#else
#include <link.h>
#include <unistd.h>
#endif

__attribute__((weak)) const char alder_debug_traces = 0;

enum { MAX_FRAMES = 128, MAX_LINES = 512 };

typedef struct {
    char fn[160];
    char file[160];
    int line;
} Frame;

static const char* base_name(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/// Functions are named `alder.<name>` (and `alder.<Class>.<method>`) in the binary.
static void set_fn(Frame* f, const char* name, size_t len) {
    if (len > 6 && strncmp(name, "alder.", 6) == 0) {
        name += 6;
        len -= 6;
    }
    if (len >= sizeof f->fn) len = sizeof f->fn - 1;
    memcpy(f->fn, name, len);
    f->fn[len] = 0;
}

/// `file:line` (or `file:line:column`) into a frame; only the program's own `.adr` files count.
static int set_place(Frame* f, const char* text, size_t len) {
    char place[512];
    if (len >= sizeof place) len = sizeof place - 1;
    memcpy(place, text, len);
    place[len] = 0;
    char* colon = strchr(place, ':');
    if (!colon) return 0;
    *colon = 0;
    const char* file = base_name(place);
    size_t n = strlen(file);
    if (n < 4 || strcmp(file + n - 4, ".adr") != 0) return 0;
    snprintf(f->file, sizeof f->file, "%s", file);
    f->line = atoi(colon + 1);
    return f->line > 0;
}

static int executable_path(char* out, size_t size) {
#ifdef __APPLE__
    uint32_t n = (uint32_t)size;
    return _NSGetExecutablePath(out, &n) == 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, size - 1);
    if (n <= 0) return 0;
    out[n] = 0;
    return 1;
#endif
}

#ifndef __APPLE__
static int first_object(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    *(uintptr_t*)data = info->dlpi_addr; // the executable comes first
    return 1;
}
#endif

/// Symbolise `addrs` into `frames` (inlined calls each get a frame of their own, innermost
/// first); the number found.
static int symbolise(void* const* addrs, int count, Frame* frames, int max) {
    char exe[1024];
    if (!executable_path(exe, sizeof exe) || strchr(exe, '\'')) return 0;
    // The command: the tool, the binary and where it's loaded, then one address per frame.
    // A return address is just after its call, which can be the next line: look one byte back.
    size_t cap = 2048 + (size_t)count * 24;
    char* cmd = malloc(cap);
    if (!cmd) return 0;
#ifdef __APPLE__
    uintptr_t base = (uintptr_t)_dyld_get_image_header(0);
    int len = snprintf(cmd, cap, "atos -i -o '%s' -l 0x%lx", exe, (unsigned long)base);
    uintptr_t relative_to = 0; // atos takes absolute addresses, with the load address
#else
    uintptr_t base = 0;
    dl_iterate_phdr(first_object, &base);
    int len = snprintf(cmd, cap, "addr2line -f -i -e '%s'", exe);
    uintptr_t relative_to = base; // addr2line takes offsets into the file
#endif
    for (int i = 0; i < count && len > 0 && (size_t)len < cap - 24; ++i)
        len += snprintf(cmd + len, cap - (size_t)len, " 0x%lx", (unsigned long)((uintptr_t)addrs[i] - 1 - relative_to));
    strncat(cmd, " 2>/dev/null", cap - strlen(cmd) - 1);
    FILE* out = popen(cmd, "r");
    free(cmd);
    if (!out) return 0;
    int found = 0;
    char line[1024];
#ifdef __APPLE__
    // "alder.total (in prog) (prog.adr:16)"; a runtime function has no file: "alder_panic (in prog) + 40".
    while (found < max && fgets(line, sizeof line, out)) {
        char* in = strstr(line, " (in ");
        char* open = strrchr(line, '(');
        char* close = open ? strchr(open, ')') : NULL;
        if (!in || !open || !close || open == in + 1) continue;
        Frame* f = &frames[found];
        if (!set_place(f, open + 1, (size_t)(close - open - 1))) continue;
        set_fn(f, line, (size_t)(in - line));
        ++found;
    }
#else
    // Two lines per frame: the function, then "file:line" ("??:0" when unknown).
    char name[1024];
    while (found < max && fgets(name, sizeof name, out) && fgets(line, sizeof line, out)) {
        Frame* f = &frames[found];
        if (!set_place(f, line, strcspn(line, " \n"))) continue;
        set_fn(f, name, strcspn(name, "\n"));
        ++found;
    }
#endif
    pclose(out);
    return found;
}

void rt_print_trace(const AlderLoc* at) {
    if (!alder_debug_traces) return;
    void* addrs[MAX_FRAMES];
    int count = backtrace(addrs, MAX_FRAMES);
    static Frame frames[MAX_LINES]; // a panic is the last thing the program does
    int n = symbolise(addrs, count, frames, MAX_LINES);
    // The panic's own line was printed already: start below the frame it's in. Frames above it
    // are the standard library's, when the panic happened there.
    int start = 0;
    for (int i = 0; i < n; ++i)
        if (frames[i].line == at->line && strcmp(frames[i].file, base_name(at->file)) == 0) {
            start = i + 1;
            break;
        }
    for (int i = start; i < n; ++i) {
        // The C entry point, described as the program's `main`, adds nothing below it.
        if (strcmp(frames[i].fn, "main") == 0 && i > start && strcmp(frames[i - 1].fn, "main") == 0) continue;
        // The symbolisers give a file's name; one the panic's line is in is shown as that is.
        const char* file = strcmp(frames[i].file, base_name(at->file)) == 0 ? at->file : frames[i].file;
        fprintf(stderr, "  called from %s (%s:%d)\n", frames[i].fn, file, frames[i].line);
    }
}
