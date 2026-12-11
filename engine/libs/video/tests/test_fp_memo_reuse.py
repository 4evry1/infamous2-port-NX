"""Exercise the production memo replacement block with a fault-injected allocator: 20482 cases per build, with a stand-in for eng_fp_memo_copy_storage
and with the real eng_fp_memo_cap.inc, setting unset and PS3RECOMP_ENG_FP_MEMO_CAP=1. A tree without the helper runs the stand-in build alone."""
import os
from pathlib import Path
import subprocess
import tempfile

video = Path(__file__).resolve().parent.parent
source = (video / "rsx_draw_engine.c").read_text()
start = source.index("    u8* copy =", source.index("static const eng_fp_memo* eng_fp_current"))
end = source.index("    /* (rsx5) PS3RECOMP_ENG_PROG_CMEMO", start)
block = source[start:end]
uses_cap_helper = "eng_fp_memo_copy_storage" in block
CAP_ENV = "PS3RECOMP_ENG_FP_MEMO_CAP"
harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef struct { u8 *bytes; u32 bytes_allocated, size, loc, off, used; } eng_fp_memo;
typedef struct { u8 *bytes; u32 bytes_allocated; void *vals; u32 vals_allocated; } eng_fpc_entry;
static u32 s_memo_clock, s_fp_sz[1], s_fp_use[1];
static u64 s_fp_key[1];
static unsigned calls, fail_alloc;
static void *checked_realloc(void *p, size_t size) {
    ++calls;
    if (fail_alloc) return NULL;
    return realloc(p, size);
}
#define realloc checked_realloc
#ifdef CAP_INC
unsigned long long ps3_ms_now(void) { return 0; }
#include "eng_fp_memo_cap.inc"
#else
__attribute__((unused)) static void *eng_fp_memo_copy_storage(eng_fp_memo *m, u32 size) { return realloc(m->bytes, size); }
#endif
static eng_fp_memo *replace(eng_fp_memo *m, const u8 *uc, u32 size, u32 loc, u32 off) {
    const u32 v = 0;
    const u64 key = ((u64)loc << 32) | off;
PRODUCTION
    return m;
}
#undef realloc
#ifdef CAP_INC
static int cap_is_requested(void) {
    const char *value = getenv("PS3RECOMP_ENG_FP_MEMO_CAP");
    return value && value[0] == '1';
}
static u32 round_to_cap_step(u32 size) { return (size + ENG_FP_CAP_ROUND_BYTES - 1u) / ENG_FP_CAP_ROUND_BYTES * ENG_FP_CAP_ROUND_BYTES; }
#endif
int main(void) {
    eng_fp_memo m = {0};
    u8 input[4096];
    unsigned cases = 0, avoided = 0, cap_grown = 0, cap_avoided = 0;
#ifdef CAP_INC
    const int cap_on = cap_is_requested();
#else
    const int cap_on = 0;
#endif
    /* Fresh allocation, equal size, grow, shrink, and repeat with failures. */
    const u32 sizes[] = {16,16,32,32,16,4096,4096,64,64,16};
    for (unsigned round = 0; round < 1024; ++round) {
        for (unsigned j = 0; j < sizeof sizes / sizeof sizes[0]; ++j) {
            for (unsigned fail = 0; fail < 2; ++fail) {
                const u32 size = sizes[j];
                for (u32 k = 0; k < size; ++k) input[k] = (u8)(k + round + j + fail);
                eng_fp_memo old = m;
                u8 saved[4096];
                if (m.bytes) memcpy(saved, m.bytes, m.size);
                u32 clock = s_memo_clock, sz = s_fp_sz[0], use = s_fp_use[0];
                u64 key = s_fp_key[0];
                const int reuse = m.bytes && m.size == size;
                const int kept_allocation_fits = cap_on && !reuse && m.bytes && m.bytes_allocated >= size;
                const unsigned expected_calls = (reuse || kept_allocation_fits) ? 0u : 1u;
                calls = 0; fail_alloc = fail;
                eng_fp_memo *result = replace(&m, input, size, round & 1, j * 16);
                assert(calls == expected_calls);
                if (fail && expected_calls) {
                    assert(!result);
                    assert(m.bytes == old.bytes && m.size == old.size && m.bytes_allocated == old.bytes_allocated);
                    assert(m.loc == old.loc && m.off == old.off && m.used == old.used);
                    if (m.bytes) assert(!memcmp(m.bytes, saved, m.size));
                    assert(s_memo_clock == clock && s_fp_sz[0] == sz);
                    assert(s_fp_use[0] == use && s_fp_key[0] == key);
                } else {
                    assert(result == &m && m.size == size);
                    assert(!memcmp(m.bytes, input, size));
                    assert(m.loc == (round & 1) && m.off == j * 16);
                    assert(m.used == clock + 1 && s_memo_clock == clock + 1);
                    assert(s_fp_sz[0] == size && s_fp_use[0] == m.used);
                    assert(s_fp_key[0] == (((u64)m.loc << 32) | m.off));
                    if (reuse || kept_allocation_fits) { assert(m.bytes == old.bytes); ++avoided; }
#ifdef CAP_INC
                    if (cap_on) {
                        assert(m.bytes_allocated >= size && m.bytes_allocated % ENG_FP_CAP_ROUND_BYTES == 0);
                        if (expected_calls) { assert(m.bytes_allocated == round_to_cap_step(size)); ++cap_grown; }
                        else assert(m.bytes_allocated == old.bytes_allocated);
                        if (kept_allocation_fits) ++cap_avoided;
                    } else {
                        assert(m.bytes_allocated == 0);
                    }
#endif
                }
                ++cases;
            }
        }
    }
    free(m.bytes);
    /* Nonzero semantic size with a null pointer must still allocate. */
    m = (eng_fp_memo){.size = 16}; calls = 0; fail_alloc = 1;
    assert(!replace(&m, input, 16, 1, 16) && calls == 1 && !m.bytes);
    fail_alloc = 0; calls = 0;
    assert(replace(&m, input, 16, 1, 16) && calls == 1);
    free(m.bytes);
#ifdef CAP_INC
    assert(s_fp_cap_stats.gate == (cap_on ? 1 : 0));
    assert(s_fp_cap_stats.grown == (cap_on ? cap_grown + 1u : 0u));
    assert(s_fp_cap_stats.reallocs_avoided == (cap_on ? cap_avoided : 0u));
#else
    (void)cap_grown; (void)cap_avoided;
#endif
    printf("%u memo replacement cases passed; %u allocator calls avoided\n", cases + 2, avoided);
}
'''.replace("PRODUCTION", block)


def build_and_run(label, work, defines, cap_value):
    exe = work / label
    cmd = [os.environ.get("CC", "cc"), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-fsanitize=address,undefined", f"-I{video}", *defines, str(work / "test.c"), "-o", str(exe)]
    subprocess.run(cmd, check=True)
    env = {k: v for k, v in os.environ.items() if k != CAP_ENV}
    if cap_value is not None:
        env[CAP_ENV] = cap_value
    print(f"[{label}] ", end="", flush=True)
    subprocess.run([str(exe)], check=True, env=env)


with tempfile.TemporaryDirectory(prefix="fp-memo-reuse-") as tmp:
    work = Path(tmp)
    (work / "test.c").write_text(harness)
    build_and_run("stand-in", work, [], None)
    if uses_cap_helper:
        build_and_run("cap-inc-off", work, ["-DCAP_INC"], None)
        build_and_run("cap-inc-on", work, ["-DCAP_INC"], "1")
