#pragma once
#include <stdio.h>
#include <stdlib.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <sys/resource.h>
#endif

/* Whole native fixture high-water mark up to this checkpoint. This is
 * neither the target heap high-water mark nor a per-operation delta. */
static inline void t6_evidence(const char *name, unsigned cases, size_t metric)
{
    size_t rss = 0;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters = {0};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        abort();
    rss = counters.PeakWorkingSetSize;
#elif defined(__linux__)
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage))
        abort();
    rss = (size_t)usage.ru_maxrss * 1024u;
    /* Very short Linux processes can finish before RSS accounting updates. */
    if (!rss) {
        FILE *status = fopen("/proc/self/status", "r");
        if (status) {
            char line[128];
            size_t kib;
            while (fgets(line, sizeof(line), status)) {
                if (sscanf(line, "VmHWM: %zu kB", &kib) == 1) {
                    rss = kib * 1024u;
                    break;
                }
            }
            fclose(status);
        }
    }
#endif
    if (!cases || !metric)
        abort();
    printf("RP2_T6_HOST_ONLY %s %u %zu %zu\n", name, cases, metric, rss);
}
