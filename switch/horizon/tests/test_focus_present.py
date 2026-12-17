"""Test the production focus, automatic-profile, and blit policies on the host."""
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[3]


def snippet(source, name):
    assert (match := re.search(r"^(?:static )?(?:inline )?(?:int|void|VkFilter) " + name
                               + r"\([^)]*\)\n\{.*?^\}", source, re.M | re.S)), name
    return match.group()


DIAGNOSTICS = (ROOT / "switch/horizon/src/hz_wsi_diag.c").read_text()
RENDERER = (ROOT / "engine/libs/video/rsx_vulkan_backend.c").read_text()
ENTRY = (ROOT / "switch/horizon/src/hz_entry.c").read_text()

PREAMBLE = r"""
#include <assert.h>
#include <stdio.h>
#define __SWITCH__ 1
typedef enum { VK_FILTER_NEAREST, VK_FILTER_LINEAR } VkFilter;
typedef struct { int x,y,z; } VkOffset3D;
typedef unsigned u32;
typedef int int32_t;
enum { AppletFocusState_InFocus=1, AppletFocusState_OutOfFocus, AppletFocusState_Background };
static int s_focus_state, s_surface_lost, observed_focus;
static int appletGetFocusState(void) { return observed_focus; }
static unsigned armGetSystemTick(void) { return 100; }
"""

SCENARIO = r"""
int main(void)
{
    assert(hz_wsi_auto_profile_allowed());
    assert(!hz_wsi_window_hidden());

    observed_focus = AppletFocusState_OutOfFocus;
    hz_wsi_focus_poll();
    assert(hz_wsi_focus_state() == AppletFocusState_OutOfFocus);
    assert(hz_wsi_window_hidden() && !hz_wsi_auto_profile_allowed());

    observed_focus = AppletFocusState_Background;
    hz_wsi_focus_poll();
    assert(hz_wsi_window_hidden() && !hz_wsi_auto_profile_allowed());

    observed_focus = AppletFocusState_InFocus;
    hz_wsi_focus_poll();
    assert(!hz_wsi_window_hidden() && hz_wsi_auto_profile_allowed());
    hz_wsi_mark_surface_lost();
    assert(hz_wsi_surface_lost() && !hz_wsi_auto_profile_allowed());

    hz_wsi_reset_surface();
    assert(!hz_wsi_surface_lost() && hz_wsi_auto_profile_allowed());

    const VkOffset3D start = { 12, 4, 0 };
    assert(vk_window_blit_filter(1280, 720, start, (VkOffset3D){1292,724,1}) == VK_FILTER_NEAREST);
    assert(vk_window_blit_filter(1280, 720, start, (VkOffset3D){1292,725,1}) == VK_FILTER_LINEAR);
    assert(vk_window_blit_filter(1280, 720, start, (VkOffset3D){1293,724,1}) == VK_FILTER_LINEAR);
}
"""

if __name__ == "__main__":
    assert "&& hz_wsi_auto_profile_allowed()" in ENTRY
    assert "return hz_wsi_window_hidden();" in RENDERER
    names = ("hz_wsi_focus_state", "hz_wsi_focus_poll", "hz_wsi_window_hidden",
             "hz_wsi_surface_lost", "hz_wsi_mark_surface_lost",
             "hz_wsi_reset_surface", "hz_wsi_auto_profile_allowed")
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "focus.c"
        binary = Path(work) / "focus"
        source.write_text(PREAMBLE + "\n".join(snippet(DIAGNOSTICS, name) for name in names)
                          + "\n" + snippet(RENDERER, "vk_window_blit_filter") + SCENARIO)
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print("PASS: focus transitions, terminal loss, automatic-profile gate and 1:1 blits")
