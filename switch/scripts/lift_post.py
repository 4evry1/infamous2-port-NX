"""Post step of the Switch lift (switch/scripts/lift.sh): check that every native in switch/natives-switch.txt got
its hook in the lifted SPU modules, and add the Edge index kernel's check call.

    python -I switch/scripts/lift_post.py <work/port-switch/spu>

The index kernel's check run (PS3_NATIVE_EDGE_IDX=2, natives/spu/edge223_native.c) compares the native's result
with what the lifted 0xC7B8 left; the compare runs after each of the two lifted calls of 0xC7B8 returns, so a
call to edge_idx_check_after is added after both (idempotent)."""
import os
import subprocess
import sys

spu = sys.argv[1]
want = {   # module -> the hooks (spu_native_entry) its lift must carry
    "jobmod_3af9ed8fe0d4_e14ff0": ["0x12C60u"],
    "jobmod_d0d15ec83992_ea2a0": ["0xD0A8u", "0xA3C8u", "0xA798u", "0x4448u", "0x99E8u", "0xC7B8u",
                                  "0x5740u",    # 2026-11-27: + the per-segment driver (natives/spu/edge223_rest)
                                  "0x4DF8u",    # 2026-11-27: + the per-segment prefetch (same generator, bit 1 of PS3_NATIVE_EDGE_REST_FN)
                                  "0x9780u", "0x9950u", "0x41F8u"],   # 2026-12-05: + the GPU skinning's (natives/spu/edge223_gpu.h)
    "jobmod_867e5d2348b3_e2898": ["0x4358u", "0x698Cu"],
    "jobmod_7393701cbd39_e1390": ["0x4030u"],
    "jobmod_867e48f161e0_e10e8": ["0x4030u"],
    "jobmod_87926738de5c_e4640": ["0x45F8u", "0x40E8u", "0x54E8u", "0x5118u", "0x6EB8u", "0x7860u", "0x67A8u"],
    "jobmod_9cb47b0cc0eb_e60c0": ["0x68D8u", "0x4D80u"],   # 2026-11-27: + the list sort (job216_bsp_native.c)
    "jobmod_87c8e5f63136_e2f28": ["0x701Cu"],
    "jobmod_ab654d30fd90_efe70": ["0x16320u", "0x17280u", "0x1C510u", "0x17780u", "0x18B80u", "0x5814u",
                                  "0x13FC0u", "0x1A570u", "0x179C0u", "0x19A20u", "0x1B5F0u"],   # 2026-11-27: + the later kernels and the samplers
    "jobmod_14e77a6441c8_e6ce0": ["0x6D28u", "0x7840u", "0x7830u"],   # 2026-11-27: + the effect-item native (job201_native.c)
    "spu_0000_at_007FA100": ["0x3D80u"],   # 2026-11-26: Edge Zlib raw inflate (edgezlib_native.c)
    "spu_0001_at_008BCE00": ["0xB490u"],   # 2026-11-26: Bink frame decode (bink_spu_native.c)
}
# 2026-12-06 (j218clip): the clip sampler of job 218, 0x18EC0 (switch/natives/job218_clip_native.c). natives-switch.txt makes a full lift emit its hook; for a lift that
# already exists patch_hooks.py puts the very same statement in (idempotent, stops on text it does not know), before the check below.
r = subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "natives", "enemy", "patch_hooks.py"),
                    os.path.join(spu, "jobmod_ab654d30fd90_efe70", "spu_recomp.c"), "jobmod_ab654d30fd90_efe70", "18EC0"])
if r.returncode:
    sys.exit("FAIL: the job 218 clip sampler hook (switch/natives/enemy/patch_hooks.py)")
want["jobmod_ab654d30fd90_efe70"].append("0x18EC0u")
# 2026-11-27: the job 201 effect-item hooks for a lift that already exists. patch_hook201.py also checks that the text of the 48 lifted
# functions the native was generated from is unchanged (sha256 in job201_k_item.inc) and fails otherwise, so it runs on every lift,
# hooked or not, before the check below.
r = subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "natives", "job201_tools", "patch_hook201.py"),
                    os.path.join(spu, "jobmod_14e77a6441c8_e6ce0", "spu_recomp.c")])
if r.returncode:
    sys.exit("FAIL: the job 201 item hooks (switch/natives/job201_tools/patch_hook201.py)")
edge_module = "jobmod_d0d15ec83992_ea2a0"
blend_patch = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "natives",
                           "spu", "edge223_rest", "gen", "patch_blend_loop.py")
if subprocess.run([sys.executable, "-I", blend_patch, os.path.join(spu, edge_module, "spu_recomp.c")]).returncode:
    sys.exit("FAIL: the Edge blend loop hook at 0x4280")
want[edge_module].append("0x4280u")
bad = []
for mod, addrs in want.items():
    p = os.path.join(spu, mod, "spu_recomp.c")
    if not os.path.exists(p):
        bad.append("no lifted module " + mod)
        continue
    src = open(p, errors="replace").read()
    for a in addrs:
        if "if (spu_native_entry(ctx, %s))" % a not in src:
            bad.append("%s: no hook at %s" % (mod, a))
if bad:
    sys.exit("FAIL: " + "; ".join(bad))

edge = os.path.join(spu, "jobmod_d0d15ec83992_ea2a0", "spu_recomp.c")
src = open(edge, errors="replace").read()
call = "jobmod_d0d15ec83992_ea2a0_spu_func_0000C7B8(ctx); spu_drain_call(ctx, 0xD0A0);"
check = " { extern void edge_idx_check_after(spu_context*); edge_idx_check_after(ctx); }"
if check not in src:
    n = src.count(call)
    if n != 2:
        sys.exit("FAIL: expected two lifted calls of 0xC7B8, found %d" % n)
    src = src.replace(call, call + check)
    open(edge, "w").write(src)
print("natives hooked:", {m: len(a) for m, a in want.items()}, "; index check calls:", src.count(check))

# The audio reverb loop (switch/natives/audio/aud_fdn_native.c, image 322 = relocmod_0090ce80): its hook at the head of the
# 4-sample loop and the check run's hook after the loop sit INSIDE the merged body of 0x16D8, where the lifter's own
# SPU_NATIVE_FILE hooks (function starts) do not reach. Idempotent; stops on any text it does not know.
reg = open(os.path.join(spu, "relocmods_register.c"), errors="replace").read()
if "spu_begin_image(322); relocmod_0090ce80_spu_recomp_register();" not in reg:
    sys.exit("FAIL: relocmod_0090ce80 is not image 322 any more (AUD_IMAGE in switch/natives/audio/aud_fdn_native.c)")
patcher = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "natives", "audio", "patch_lifted.py")
r = subprocess.run([sys.executable, "-I", patcher, "merged", os.path.join(spu, "relocmod_0090ce80", "spu_recomp.c")])
if r.returncode:
    sys.exit("FAIL: the audio reverb loop hooks (switch/natives/audio/patch_lifted.py)")

# The other audio natives (switch/natives/audio/): each is a hook text-patched into its lifted relocmod by patch_lifted.py, which stops
# the lift step on any text it does not know (a block whose statements changed, a half-edited hook). mode -> (relocmod, image id in
# relocmods_register.c, what it is). Idempotent.
for mode, module, image, what in (
        ("biquad", "relocmod_00907980", 319, "the biquad filter bank, function 0x30 (aud_biquad_native.c)"),
        ("flt4", "relocmod_008f4300", 312, "the four-state filter, function 0x30 (aud_flt4_native.c)"),
        ("gain", "relocmod_00905b00", 318, "the channel gain curve, the float block at loc_00001328 of function 0x30 (aud_gain_native.c)"),
        ("allpass", "relocmod_0090ce80", 322, "the two all-pass loops of the reverb at loc_00003428 / loc_00003278 of function 0x16D8 (aud_allpass_native.c)"),
        ("noreverb", "relocmod_0090ce80", 322, "the PS3_AUD_NOREVERB skip before the no-frames test of function 0x16D8 (aud_noreverb_skip in aud_fdn_native.c)"),
        ("tabmul", "relocmod_008f7300", 314, "the table-gain loop at loc_00002568 of function 0x2320 (aud_tabmul_native.c)"),
        ("dec", "relocmod_008f7300", 314, "the IMDCT / FFT function 0x3650, whole (aud_dec_native.c, gen/aud_dec_3650.inc by funcgen.py)"),
        ("bits1068", "relocmod_008f7300", 314, "the codebook bit-stream decoder, function 0x1068, whole (aud_bits_native.c)"),
        ("bitsef0", "relocmod_008f7300", 314, "the vector dequantiser, function 0xEF0, whole (aud_bits_native.c)"),
        ("bits1b78", "relocmod_008f7300", 314, "the codebook run driver, function 0x1B78, whole (aud_bits_native.c)"),
        ("bits1888", "relocmod_008f7300", 314, "the two-channel codebook run driver, function 0x1888, whole (aud_bits_native.c)"),
        ("out4398", "relocmod_008f7300", 314, "the float -> 16-bit sample output, function 0x4398, whole (aud_out_native.c, gen/aud_out_4398.inc by gen_out.py)"),
        ("cbook", "relocmod_008ff380", 315, "the codebook builder's tree walk (chunks 0xC24 / 0xBD0) and marker loop (0xDF8 / 0xDD4), hooked at the chunk heads (aud_cbook_native.c)")):
    if "spu_begin_image(%d); %s_spu_recomp_register();" % (image, module) not in reg:
        sys.exit("FAIL: %s is not image %d any more (the *_IMAGE of switch/natives/audio/ for %s)" % (module, image, what))
    r = subprocess.run([sys.executable, "-I", patcher, mode, os.path.join(spu, module, "spu_recomp.c")])
    if r.returncode:
        sys.exit("FAIL: the audio %s hook (switch/natives/audio/patch_lifted.py)" % mode)

# ---- enemy-job natives (switch/natives/enemy/, switch/natives/job217_native.c) ----
# natives-switch.txt makes a full lift emit the hook of jobmod_a8878f357356_e58a0 0x9A78 itself; for a lift that already exists
# patch_hooks.py puts the very same statement in (idempotent, stops on text it does not know). check_images.py: every job-module native
# registers by numeric image id, the hooks sit by module NAME, so the id of each native must be the one jobmods_register.c gives its module.
_enemy = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "natives", "enemy")
# 2026-11-27: also the job 217 kernels 0x46D0 / 0x6740 (job217_native.c, PS3_NATIVE_J217_K) and the ray query of the collision library,
# 0x7470 in image 220 and its twin 0x10C88 in image 213 (job213_220_native.c, PS3_NATIVE_J220_K): natives-switch.txt names them all.
for _mod, _addr in (("jobmod_a8878f357356_e58a0", "9A78"), ("jobmod_a8878f357356_e58a0", "46D0"), ("jobmod_a8878f357356_e58a0", "6740"),
                    ("jobmod_a8878f357356_e58a0", "5E58"),
                    ("jobmod_cbb4b5c85d75_e59f8", "7470"), ("jobmod_8fd02a060da4_ef430", "10C88")):
    r = subprocess.run([sys.executable, "-I", os.path.join(_enemy, "patch_hooks.py"),
                        os.path.join(spu, _mod, "spu_recomp.c"), _mod, _addr])
    if r.returncode:
        sys.exit("FAIL: the %s 0x%s hook (switch/natives/enemy/patch_hooks.py)" % (_mod, _addr))
r = subprocess.run([sys.executable, "-I", os.path.join(_enemy, "check_images.py"),
                    os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."), spu])
if r.returncode:
    sys.exit("FAIL: a native's image id is not the one the lift gives its module (switch/natives/enemy/check_images.py)")

# The collision-query cull fast-forward (switch/natives/job213_220_native.c, jobmod_8fd02a060da4_ef430 = image 213 and jobmod_cbb4b5c85d75_e59f8 = image 220): its hook is
# a label inside the tree-walk function, so it is put in by text (patch_cull.py: checks the loop's shape and text, proves with liveness.py that the skipped iterations
# write nothing live but r81 (r80 at the loop's exit label, r80 and r81 at the hit path's), puts the hook after the loop head's label and the check twin at the end
# of the module). Idempotent; stops on text it does not know. PS3_NATIVE_J213 / PS3_NATIVE_J220 = 0 / 2 and PS3_NATIVE_COL_JUMP = 0 are the run-time switches.
r = subprocess.run([sys.executable, "-I", os.path.join(_enemy, "patch_cull.py"), spu])
if r.returncode:
    sys.exit("FAIL: the cull fast-forward hooks (switch/natives/enemy/patch_cull.py)")

# The SPURS kernel's idle select loop (switch/natives/spurs_kernel_native.c): libsre_body_21480 (firmware, <work>/lle_spu, not <work>/spu) function 0xCC8. The firmware
# lifter has no natives list, so its call is put in by text (patch_hooks.py: idempotent, stops on a function text it was not written for). PS3_NATIVE_SPURS_KSEL=0 /
# 2 in env.txt are the run-time switches.
_ksel_body = os.path.join(spu, "..", "lle_spu", "libsre_body_21480", "spu_recomp.c")
if os.path.exists(_ksel_body):
    r = subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "natives", "spurs_kernel", "patch_hooks.py"), _ksel_body])
    if r.returncode:
        sys.exit("FAIL: the SPURS kernel select hook (switch/natives/spurs_kernel/patch_hooks.py)")
else:
    print("note: no lifted libsre_body_21480 (%s): the SPURS kernel select native has no hook" % _ksel_body)
# ... and the kernel image's workload select function 0x290 (libsre_spu_20380, switch/natives/spurs_select290_native.c), the same way
_ksel_290 = os.path.join(spu, "..", "lle_spu", "libsre_spu_20380", "spu_recomp.c")
if os.path.exists(_ksel_290):
    r = subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "natives", "spurs_kernel", "patch_hooks.py"), _ksel_290, "--sel290"])
    if r.returncode:
        sys.exit("FAIL: the SPURS kernel select 0x290 hook (switch/natives/spurs_kernel/patch_hooks.py --sel290)")
else:
    print("note: no lifted libsre_spu_20380 (%s): the SPURS kernel select 0x290 native has no hook" % _ksel_290)
