"""Deferral needs both a registered native and its caller in the linked lift."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
native = (root / "natives/spu/edge223_native.c").read_text()
first = native.index("__attribute__((constructor)) static void edge_blend_register(void)")
register = native[first:native.index("\n}", first)+2]
fixture = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { EDGE_IMAGE = 223 };
static int g_eg_blend_gpu, g_eg_mode = 1, g_eg_blend_direct = 1;
static int edge_blend_loop_native(void) { return 1; }
static int spu_native_register(int image, unsigned addr, int (*fn)(void)) {
    assert(image == EDGE_IMAGE && addr == 0x4280u && fn == edge_blend_loop_native);
    return getenv("REGISTER_ERROR") != NULL;
}
""" + register + r"""
int main(void) {
    return g_eg_blend_gpu != atoi(getenv("EXPECT"));
}
"""
with tempfile.TemporaryDirectory() as work:
    for linked in (False, True):
        exe=Path(work)/'registration'
        marker = "void hz_edge_blend_4280_linked(void) {}" if linked else ""
        subprocess.run([os.environ.get('CC', 'cc'), '-D__SWITCH__', '-std=gnu11', '-O2',
                        '-Wall', '-Werror', '-x', 'c', '-', '-o', exe],
                       input=fixture + marker, text=True, check=True)
        for enabled, failed in ((True,False), (True,True), (False,False)):
            env=dict(PS3_NATIVE_EDGE_BLEND='1', PS3_EDGE_BLEND_GPU=str(int(enabled)),
                     EXPECT=str(int(linked and enabled and not failed)))
            if failed:
                env['REGISTER_ERROR']='1'
            subprocess.run([exe], env=env, check=True)
print('PASS: no deferred blend without a linked loop, enabled setting and successful registration')
