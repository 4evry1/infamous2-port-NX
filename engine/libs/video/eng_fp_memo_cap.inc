/* PS3RECOMP_ENG_FP_MEMO_CAP=1: the fragment-program memo's byte copies keep their allocation (grow only) instead of
 * a realloc per size change. Included by rsx_draw_engine.c after eng_fpc_entry; the used length stays in `size`. */

#define ENG_FP_CAP_ROUND_BYTES 256u
#define ENG_FP_CAP_REPORT_INTERVAL_MS 10000ull
#define ENG_FP_CAP_REPORT_CALL_MASK 31u
#define ENG_FP_CAP_VEC4_BYTES 16u

extern unsigned long long ps3_ms_now(void);

static struct {
    int gate;
    unsigned long long reallocs_avoided, grown, calls, next_report_ms;
} s_fp_cap_stats = { .gate = -1 };

static __attribute__((noinline)) void eng_fp_cap_gate_resolve(void)
{
    const char* value = getenv("PS3RECOMP_ENG_FP_MEMO_CAP");
    s_fp_cap_stats.gate = (value && value[0] == '1') ? 1 : 0;
    if (!s_fp_cap_stats.gate) return;
    s_fp_cap_stats.next_report_ms = ps3_ms_now() + ENG_FP_CAP_REPORT_INTERVAL_MS;
    fprintf(stderr, "[fp-memo] PS3RECOMP_ENG_FP_MEMO_CAP=1: program copies keep their allocation, grow only, "
                    "in %u-byte steps\n", ENG_FP_CAP_ROUND_BYTES);
}

static inline int eng_fp_cap_is_on(void)
{
    if (__builtin_expect(s_fp_cap_stats.gate < 0, 0)) eng_fp_cap_gate_resolve();
    return s_fp_cap_stats.gate > 0;
}

static u32 eng_fp_cap_round_up(u32 needed_bytes)
{
    return (needed_bytes + ENG_FP_CAP_ROUND_BYTES - 1u) / ENG_FP_CAP_ROUND_BYTES * ENG_FP_CAP_ROUND_BYTES;
}

static void eng_fp_cap_report_if_due(void)
{
    if ((++s_fp_cap_stats.calls & ENG_FP_CAP_REPORT_CALL_MASK) != 0) return;
    const unsigned long long now = ps3_ms_now();
    if (now < s_fp_cap_stats.next_report_ms) return;
    s_fp_cap_stats.next_report_ms = now + ENG_FP_CAP_REPORT_INTERVAL_MS;
    fprintf(stderr, "[fp-memo] reallocs avoided %llu, grown %llu\n", s_fp_cap_stats.reallocs_avoided, s_fp_cap_stats.grown);
}

static void* eng_fp_cap_storage_for(void* allocation, u32* allocated_bytes, u32 needed_bytes)
{
    eng_fp_cap_report_if_due();
    if (allocation && *allocated_bytes >= needed_bytes) {
        s_fp_cap_stats.reallocs_avoided++;
        return allocation;
    }
    const u32 rounded_bytes = eng_fp_cap_round_up(needed_bytes);
    void* grown = realloc(allocation, rounded_bytes);
    if (!grown) return NULL;
    *allocated_bytes = rounded_bytes;
    s_fp_cap_stats.grown++;
    return grown;
}

static __attribute__((noinline)) void* eng_fp_memo_copy_storage(eng_fp_memo* memo, u32 size)
{
    if (!eng_fp_cap_is_on()) return realloc(memo->bytes, size);
    return eng_fp_cap_storage_for(memo->bytes, &memo->bytes_allocated, size);
}

static __attribute__((noinline)) void* eng_fpc_bytes_storage(eng_fpc_entry* entry, u32 size)
{
    if (!eng_fp_cap_is_on()) return realloc(entry->bytes, size);
    return eng_fp_cap_storage_for(entry->bytes, &entry->bytes_allocated, size);
}

static __attribute__((noinline)) void* eng_fpc_values_storage(eng_fpc_entry* entry, u32 count)
{
    if (!eng_fp_cap_is_on()) return realloc(entry->vals, (size_t)count * ENG_FP_CAP_VEC4_BYTES);
    return eng_fp_cap_storage_for(entry->vals, &entry->vals_allocated, count * ENG_FP_CAP_VEC4_BYTES);
}
