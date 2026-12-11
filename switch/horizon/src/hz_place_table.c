/* Horizon layer: the thread placement table (PS3_HZ_CORES) and the thread classes of the 10 s CPU line. See hz_place_table.h.
 * No libnx here: the host tests (fp3/hzcore/tests) compile this file as it is. */
#include "hz_place_table.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void set_err(char *err, size_t size, const char *format, ...)
{
    va_list args;
    if (!err || !size) return;
    va_start(args, format);
    vsnprintf(err, size, format, args);
    va_end(args);
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* Shrinks [*b, *e) to its non-blank part. */
static void trim(const char **b, const char **e)
{
    while (*b < *e && is_space(**b)) ++*b;
    while (*e > *b && is_space((*e)[-1])) --*e;
}

static int equals_nocase(const char *s, size_t n, const char *word)
{
    size_t i;
    for (i = 0; i < n; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!word[i] || c != word[i]) return 0;
    }
    return word[n] == 0;
}

/* "*", "n", or "n/set". 0 = ok. */
static int parse_place(const char *b, const char *e, int *core, uint32_t *mask, char *err, size_t err_size, const char *key)
{
    const size_t n = (size_t)(e - b);
    *core = -1;
    *mask = 0;
    if (n == 1 && b[0] == '*') return 0;
    if (n >= 1 && b[0] >= '0' && b[0] <= '3') {
        *core = b[0] - '0';
        if (n == 1) return 0;
        if (b[1] == '/' && n >= 3) {
            size_t i;
            for (i = 2; i < n; ++i) {
                if (b[i] < '0' || b[i] > '3') { set_err(err, err_size, "\"%s\": the core set after '/' may hold the digits 0-3 only", key); return -1; }
                *mask |= 1u << (b[i] - '0');
            }
            if (!(*mask & (1u << *core))) { set_err(err, err_size, "\"%s\": preferred core %d is not in its core set", key, *core); return -1; }
            return 0;
        }
    }
    set_err(err, err_size, "\"%s\": place must be *, a core 0-3, or core/set such as 1/123", key);
    return -1;
}

static void classify_key(hz_place_entry *e, const char *key, size_t n)
{
    static const struct { const char *word; int role; int alias; } words[] = {
        {"main", HZ_ROLE_MAIN, 0}, {"rsx", HZ_ROLE_RSX, 0}, {"spu", HZ_ROLE_SPU, 0}, {"ppu", HZ_ROLE_PPU, 0},
        {"other", HZ_ROLE_OTHER, 0}, {"vkrec", HZ_ROLE_VKREC, 0},
        {"audio", -1, HZ_ALIAS_AUDIO}, {"ak", -1, HZ_ALIAS_AK}, {"mixer", -1, HZ_ALIAS_MIXER}, {"kicker", -1, HZ_ALIAS_KICKER},
    };
    size_t i;
    e->role = -1;
    e->alias = HZ_ALIAS_NONE;
    for (i = 0; i < sizeof words / sizeof words[0]; ++i)
        if (equals_nocase(key, n, words[i].word)) {
            e->role = words[i].role;
            e->alias = words[i].alias;
            snprintf(e->key, sizeof e->key, "%s", words[i].word);
            return;
        }
    memcpy(e->key, key, n);
    e->key[n] = 0;
}

static int same_target(const hz_place_entry *a, const hz_place_entry *b)
{
    if (a->role >= 0 || b->role >= 0) return a->role == b->role;
    if (a->alias || b->alias) return a->alias == b->alias;
    return !strcmp(a->key, b->key);
}

int hz_place_parse(const char *spec, hz_place_table *out, char *err, size_t err_size)
{
    const char *p, *end;
    memset(out, 0, sizeof *out);
    if (err && err_size) err[0] = 0;
    if (!spec) return 0;
    p = spec;
    end = spec + strlen(spec);
    trim(&p, &end);
    if (p == end || equals_nocase(p, (size_t)(end - p), "0") || equals_nocase(p, (size_t)(end - p), "off")) return 0;
    for (;;) {
        const char *entry_end = p, *b, *e, *colon, *kb, *ke, *vb, *ve;
        hz_place_entry cur;
        int i;
        while (entry_end < end && *entry_end != ',') ++entry_end;
        b = p; e = entry_end;
        trim(&b, &e);
        if (b == e) { set_err(err, err_size, "empty entry"); goto bad; }
        for (colon = e; colon > b && colon[-1] != ':'; --colon) {}
        if (colon == b) { set_err(err, err_size, "entry \"%.*s\" has no ':' (want key:place)", (int)(e - b), b); goto bad; }
        --colon;                                   /* the last ':' of the entry: names such as AK::EventManager hold colons */
        kb = b; ke = colon; trim(&kb, &ke);
        vb = colon + 1; ve = e; trim(&vb, &ve);
        if (kb == ke) { set_err(err, err_size, "entry \"%.*s\" has no key", (int)(e - b), b); goto bad; }
        if ((size_t)(ke - kb) >= HZ_PLACE_NAME_MAX) { set_err(err, err_size, "key \"%.*s\" is longer than %d characters", (int)(ke - kb), kb, HZ_PLACE_NAME_MAX - 1); goto bad; }
        memset(&cur, 0, sizeof cur);
        classify_key(&cur, kb, (size_t)(ke - kb));
        if (parse_place(vb, ve, &cur.core, &cur.mask, err, err_size, cur.key) != 0) goto bad;
        for (i = 0; i < out->count; ++i)
            if (same_target(&out->e[i], &cur)) { set_err(err, err_size, "\"%s\" appears twice", cur.key); goto bad; }
        if (out->count >= HZ_PLACE_MAX_ENTRIES) { set_err(err, err_size, "more than %d entries", HZ_PLACE_MAX_ENTRIES); goto bad; }
        out->e[out->count++] = cur;
        if (entry_end >= end) break;
        p = entry_end + 1;
    }
    return 0;
bad:
    memset(out, 0, sizeof *out);
    return -1;
}

const hz_place_entry *hz_place_find_role(const hz_place_table *t, int role)
{
    int i;
    if (!t || role < 0) return NULL;
    for (i = 0; i < t->count; ++i) if (t->e[i].role == role) return &t->e[i];
    return NULL;
}

const hz_place_entry *hz_place_find_alias(const hz_place_table *t, int alias)
{
    int i;
    if (!t || alias <= 0) return NULL;
    for (i = 0; i < t->count; ++i) if (t->e[i].alias == alias) return &t->e[i];
    return NULL;
}

const hz_place_entry *hz_place_find_name(const hz_place_table *t, const char *name)
{
    int i;
    if (!t || !name || !*name) return NULL;
    for (i = 0; i < t->count; ++i)
        if (t->e[i].role < 0 && t->e[i].alias == HZ_ALIAS_NONE && !strcmp(t->e[i].key, name)) return &t->e[i];
    for (i = 0; i < t->count; ++i) {
        const hz_place_entry *e = &t->e[i];
        if (e->alias == HZ_ALIAS_AUDIO && !strcmp(name, "CellSpursKernelGroup/1")) return e;
        if (e->alias == HZ_ALIAS_AK && !strcmp(name, "AK::EventManager")) return e;
        if (e->alias == HZ_ALIAS_KICKER && strstr(name, "Kicker")) return e;
    }
    return NULL;
}

size_t hz_place_describe(const hz_place_entry *e, char *out, size_t cap)
{
    char set[8];
    int n = 0, c;
    if (!e) return 0;
    for (c = 0; c < 4; ++c) if (e->mask & (1u << c)) set[n++] = (char)('0' + c);
    set[n] = 0;
    if (e->core < 0) return (size_t)snprintf(out, cap, "%s -> unchanged (round-robin)", e->key);
    if (e->mask) return (size_t)snprintf(out, cap, "%s -> preferred core %d, cores {%s}", e->key, e->core, set);
    return (size_t)snprintf(out, cap, "%s -> preferred core %d, every allowed core", e->key, e->core);
}

int hz_class_of_role(int role)
{
    switch (role) {
    case HZ_ROLE_MAIN: return HZ_CLS_MAIN;
    case HZ_ROLE_RSX: return HZ_CLS_RSX;
    case HZ_ROLE_VKREC: return HZ_CLS_VKREC;
    case HZ_ROLE_SPU: return HZ_CLS_SPUW;
    default: return HZ_CLS_OTHER;
    }
}

int hz_class_of_name(const char *name)
{
    static const char group[] = "CellSpursKernelGroup/";
    if (!name || !*name) return -1;
    if (!strncmp(name, group, sizeof group - 1)) return !strcmp(name + sizeof group - 1, "1") ? HZ_CLS_AUDIO : HZ_CLS_SPUW;
    if (!strcmp(name, "AK::EventManager")) return HZ_CLS_AK;
    if (strstr(name, "Kicker")) return HZ_CLS_KICKER;
    return -1;
}

const char *hz_class_label(int cls)
{
    static const char *const labels[HZ_CLS_COUNT] = {"other", "MAIN", "RSX", "VKREC", "SPU", "AUDIO", "AK", "MIXER", "KICKER"};
    return cls >= 0 && cls < HZ_CLS_COUNT ? labels[cls] : "?";
}

static void app(char *out, size_t cap, size_t *len, const char *format, ...)
{
    va_list args;
    int n;
    if (*len >= cap) return;
    va_start(args, format);
    n = vsnprintf(out + *len, cap - *len, format, args);
    va_end(args);
    if (n > 0) *len += (size_t)n;
}

size_t hz_cpu_format(char *out, size_t cap, unsigned seconds, uint64_t window_ticks, uint64_t tick_hz,
                     const uint64_t *delta_ticks, const uint8_t *cls, int count, const int busy[4])
{
    static const int order[HZ_CLS_COUNT] = {HZ_CLS_MAIN, HZ_CLS_RSX, HZ_CLS_VKREC, HZ_CLS_SPUW, HZ_CLS_AUDIO, HZ_CLS_AK,
                                            HZ_CLS_MIXER, HZ_CLS_KICKER, HZ_CLS_OTHER};
    uint64_t sum[HZ_CLS_COUNT] = {0};
    int threads[HZ_CLS_COUNT] = {0};
    uint64_t total = 0;
    double window, all, busy_sum = 0.0;
    int unknown = 0, i, o;
    size_t len = 0;
    if (!out || !cap) return 0;
    for (i = 0; i < count; ++i) {
        const int c = cls[i] < HZ_CLS_COUNT ? cls[i] : HZ_CLS_OTHER;
        sum[c] += delta_ticks[i];
        total += delta_ticks[i];
        ++threads[c];
    }
    window = window_ticks ? (double)window_ticks : 1.0;
    all = (double)total / window;
    app(out, cap, &len, "[hz-cpu10] t=%us window %.1f s, cores of CPU:", seconds, tick_hz ? (double)window_ticks / (double)tick_hz : 0.0);
    for (o = 0; o < HZ_CLS_COUNT; ++o) {
        const int c = order[o];
        if (!threads[c] && c != HZ_CLS_MAIN && c != HZ_CLS_RSX && c != HZ_CLS_SPUW) continue;
        app(out, cap, &len, " %s %.2f", hz_class_label(c), (double)sum[c] / window);
        if (threads[c] > 1) app(out, cap, &len, "/%d", threads[c]);
    }
    app(out, cap, &len, " | threads %.2f", all);
    for (i = 0; i < 4; ++i) {
        if (busy && busy[i] >= 0) busy_sum += busy[i] / 100.0; else ++unknown;
    }
    if (unknown == 4 || !busy) {
        app(out, cap, &len, " | core busy n/a");
    } else {
        app(out, cap, &len, " | core busy");
        for (i = 0; i < 4; ++i) {
            if (busy[i] >= 0) app(out, cap, &len, "%s%d", i ? "/" : " ", busy[i]);
            else app(out, cap, &len, "%s-", i ? "/" : " ");
        }
        app(out, cap, &len, "%% = %.2f, not our threads %.2f", busy_sum, busy_sum > all ? busy_sum - all : 0.0);
    }
    if (len >= cap) len = cap - 1;
    out[len] = 0;
    return len;
}
