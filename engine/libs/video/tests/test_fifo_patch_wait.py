"""Production readiness and retry policy with simulated guest FIFO state."""
from pathlib import Path
import tempfile
import subprocess

root = Path(__file__).resolve().parents[1]
src = (root / "cellGcmSys.c").read_text()
start = src.index("int cellGcm_fifo_prepare_wait(")
body = src[start:src.index("int cellGcm_fifo_work_ready(", start)]
driver = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int busy, ready, held, enabled = 1, s_sema_live;
static int s_gcm_initialized = 1, s_gcm_context_ea = 1, s_gcm_syscall_mode;
static unsigned s_park_off, s_fifo_getoff;
static int s_gcm_fifo_lock;
static int TryAcquireSRWLockExclusive(int *p) {
    assert(!held && p == &s_gcm_fifo_lock);
    return held = !busy;
}
static void ReleaseSRWLockExclusive(int *p) {
    assert(held && p == &s_gcm_fifo_lock);
    held = 0;
}
static int gcm_kw_ready(void) { assert(held); return ready; }
static char *option(const char *key) {
    assert(!strcmp(key,"PS3_GCM_PATCH_POLL"));
    return enabled ? "1" : "0";
}
#define getenv option
"""
checks = r"""
static void check(unsigned timeout, unsigned expected, int work) {
    int result = cellGcm_fifo_prepare_wait(&timeout);
    assert(result == work && timeout == expected && !held);
}
int main(int argc, char **argv) {
    (void)argv;
    enabled = argc == 1;
    check(1000, 1000, 0);
    s_fifo_getoff = 24;
    s_park_off = 20;
    check(1000, 1000, 0);
    s_park_off = 24;
    check(1000, enabled ? 250 : 1000, 0);
    check(1000, enabled ? 250 : 1000, 0);
    check(1000, enabled ? 500 : 1000, 0);
    check(1000, enabled ? 500 : 1000, 0);
    check(1000, 1000, 0);
    s_park_off = s_fifo_getoff = 28;
    check(1000, enabled ? 250 : 1000, 0);
    ready = 1;
    check(1000, 1000, 1);
    busy = 1;
    check(1000, 1000, 0);
    busy = ready = 0;
    s_park_off = 0;
    s_sema_live = 1;
    check(1000, enabled ? 250 : 1000, 0);
    check(110, 110, 0);
    check(0, 0, 0);
    s_gcm_initialized = 0;
    check(1000,1000,0);
    assert(!cellGcm_fifo_prepare_wait(NULL));
}
"""
with tempfile.TemporaryDirectory() as work:
    c = Path(work)/'check.c'
    exe = c.with_suffix('')
    c.write_text(driver+body+checks)
    subprocess.run(['cc','-std=c11','-Wall','-Werror','-O2',str(c),'-o',str(exe)],check=True)
    for args in ([],['off']):
        subprocess.run([str(exe),*args],check=True)
    print("FIFO patch wait policy passed")
