/* Horizon layer: the thread placement table (PS3_HZ_CORES) and the thread classes of the 10 s CPU line.
 *
 * Pure C, no libnx: the parser and the report formatter are unit-tested on the host (fp3/hzcore/tests).
 *
 * PS3_HZ_CORES = "<key>:<place>,<key>:<place>,..."   (read once; unset, empty, "0" or "off" = today's placement)
 *   key    a role: main rsx vkrec spu ppu other        (host_place.h roles; vkrec = the renderer's recording worker)
 *          an alias: audio  (the audio SPU group "CellSpursKernelGroup/1"), ak ("AK::EventManager"),
 *                    mixer  (the cellAudio mixer thread), kicker (guest threads whose name holds "Kicker")
 *          or the exact name of a guest thread / SPU group, e.g. "RADG5" or "AK::EventManager" (the place follows the LAST ':')
 *   place  "*"          leave the thread where the round-robin put it (same as no entry)
 *          "<n>"        preferred core n (0..3), affinity = every core this process may use (an idle core is still used)
 *          "<n>/<set>"  preferred core n, affinity = the cores named by the digits of <set>, e.g. "1/123"; n must be in the set
 *   Example: PS3_HZ_CORES=main:0,rsx:1,vkrec:2,spu:*,audio:3
 * Any malformed entry rejects the whole table (one warning, today's placement stays). A core this process may not use is skipped
 * at run time with a warning. A role entry applies at the thread's own ps3_host_place_self(role); a name or alias entry applies
 * when the engine names the thread (hz_ppu_thread_named) and wins over the role entry. */
#ifndef HZ_PLACE_TABLE_H
#define HZ_PLACE_TABLE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Same numbers as PS3_PLACE_* in engine/runtime/platform/host_place.h (a host test checks it). */
enum { HZ_ROLE_MAIN = 0, HZ_ROLE_RSX = 1, HZ_ROLE_SPU = 2, HZ_ROLE_PPU = 3, HZ_ROLE_OTHER = 4, HZ_ROLE_VKREC = 5, HZ_ROLE_COUNT = 6 };
enum { HZ_ALIAS_NONE = 0, HZ_ALIAS_AUDIO = 1, HZ_ALIAS_AK = 2, HZ_ALIAS_MIXER = 3, HZ_ALIAS_KICKER = 4 };
enum { HZ_PLACE_MAX_ENTRIES = 16, HZ_PLACE_NAME_MAX = 48 };

typedef struct hz_place_entry {
    char key[HZ_PLACE_NAME_MAX];   /* as written; keywords lower-cased */
    int role;                      /* HZ_ROLE_*, or -1 */
    int alias;                     /* HZ_ALIAS_*, or 0 */
    int core;                      /* 0..3, or -1 for "*" (no change) */
    uint32_t mask;                 /* affinity: bit n = core n; 0 = the default wide mask */
} hz_place_entry;

typedef struct hz_place_table {
    int count;
    hz_place_entry e[HZ_PLACE_MAX_ENTRIES];
} hz_place_table;

/* 0 = parsed (count 0 for an empty/"0"/"off" spec); -1 = malformed, *out is empty and err says why. */
int hz_place_parse(const char *spec, hz_place_table *out, char *err, size_t err_size);
const hz_place_entry *hz_place_find_role(const hz_place_table *t, int role);
const hz_place_entry *hz_place_find_alias(const hz_place_table *t, int alias);
/* The entry that names this thread: an exact-name entry first, then an alias that matches the name. NULL if none. */
const hz_place_entry *hz_place_find_name(const hz_place_table *t, const char *name);
/* "rsx -> core 1, affinity wide" style text; returns the length that would be written. */
size_t hz_place_describe(const hz_place_entry *e, char *out, size_t cap);

/* Thread classes of the 10 s CPU line. */
enum { HZ_CLS_OTHER = 0, HZ_CLS_MAIN, HZ_CLS_RSX, HZ_CLS_VKREC, HZ_CLS_SPUW, HZ_CLS_AUDIO, HZ_CLS_AK, HZ_CLS_MIXER, HZ_CLS_KICKER, HZ_CLS_COUNT };
int hz_class_of_role(int role);                /* HZ_CLS_* of a placement role */
int hz_class_of_name(const char *name);        /* HZ_CLS_*, or -1 when the name says nothing (keep the class the thread has) */
const char *hz_class_label(int cls);

/* One line of the report: threads' CPU time over the window, summed per class, and the cores' busy figures.
 * delta_ticks[i] = CPU ticks of thread i in the window, cls[i] its class, busy[c] = percent busy of core c (negative = unknown).
 * Returns the length written (always NUL terminated, truncated to cap). */
size_t hz_cpu_format(char *out, size_t cap, unsigned seconds, uint64_t window_ticks, uint64_t tick_hz,
                     const uint64_t *delta_ticks, const uint8_t *cls, int count, const int busy[4]);

#ifdef __cplusplus
}
#endif
#endif
