"""check_images.py -- the image ids the natives register under must be the ones the lift registers the job modules under.

    python -I check_images.py <repo root> <work/port-switch/spu>

A native registers by numeric image id (spu_native_register(image, addr, fn)); the hook is put into the lifted module by NAME (natives-
switch.txt, the lifter's SPU_NATIVE_FILE). jobmods_register.c is where the lift numbers the modules (`spu_begin_image(N);
<module>_spu_recomp_register();`): a re-lift that renumbered them would leave every hook reachable and no native matching, silently
(the engine only logs a MISS). Each row below is (module, native source, the constant the native registers with); the check reads the
number from jobmods_register.c and from the native's source (a `#define NAME N`, or for job212 the two table rows) and exits 1 on a
difference or on anything it cannot find. The audio relocmods (322, 319) are checked by lift_post.py itself."""
import os
import re
import sys

ROWS = [
    ("jobmod_3af9ed8fe0d4_e14ff0", "natives/spu/job204_native.c", "EC5F_IMAGE"),
    ("jobmod_d0d15ec83992_ea2a0", "natives/spu/edge223_native.c", "EDGE_IMAGE"),
    ("jobmod_9cb47b0cc0eb_e60c0", "natives/spu/job216_bsp_native.c", "J220_IMAGE"),
    ("jobmod_867e5d2348b3_e2898", "switch/natives/job210_native.c", "BC11_IMAGE"),
    ("jobmod_7393701cbd39_e1390", "switch/natives/job208_native.c", "J207_IMAGE"),
    ("jobmod_867e48f161e0_e10e8", "switch/natives/job209_native.c", "J209_IMAGE"),
    ("jobmod_87926738de5c_e4640", "switch/natives/job211_native.c", "J211_IMAGE"),
    ("jobmod_ab654d30fd90_efe70", "switch/natives/job218_native.c", "J218_IMAGE"),
    ("jobmod_ab654d30fd90_efe70", "switch/natives/job218_clip_native.c", "J218CLIP_IMAGE"),
    ("jobmod_14e77a6441c8_e6ce0", "switch/natives/job201_native.c", "J201_IMAGE"),
    ("jobmod_a8878f357356_e58a0", "switch/natives/job217_native.c", "J217_IMAGE"),
    ("jobmod_8fd02a060da4_ef430", "switch/natives/job213_220_native.c", "J213_IMAGE"),
    ("jobmod_cbb4b5c85d75_e59f8", "switch/natives/job213_220_native.c", "J220_IMAGE"),
]
# job212 registers two rows { image, addr }: 212 at 0x701C (jobmod_87c8e5f63136_e2f28) and 210 at 0x698C (jobmod_867e5d2348b3_e2898)
JOB212 = ("switch/natives/job212_native.c", {"jobmod_87c8e5f63136_e2f28": 212, "jobmod_867e5d2348b3_e2898": 210})


def main():
    root, spu = sys.argv[1], sys.argv[2]
    reg = open(os.path.join(spu, "jobmods_register.c"), errors="replace").read()
    ids = {mod: int(n) for n, mod in re.findall(r"spu_begin_image\((\d+)\); (jobmod_\w+?)_spu_recomp_register\(\);", reg)}
    bad = []
    for mod, src, const in ROWS:
        text = open(os.path.join(root, src), errors="replace").read()
        m = re.search(r"#define\s+" + const + r"\s+(\d+)", text)
        if not m:
            bad.append("%s: no '#define %s N' in %s" % (mod, const, src))
        elif mod not in ids:
            bad.append("%s: not in jobmods_register.c" % mod)
        elif int(m.group(1)) != ids[mod]:
            bad.append("%s: %s registers image %s but the lift numbers the module %d" % (mod, src, m.group(1), ids[mod]))
    src, want = JOB212
    text = open(os.path.join(root, src), errors="replace").read()
    m = re.search(r"k_row\[ROW_N\]\s*=\s*\{\s*\{\s*(\d+),\s*0x701Cu\s*\},\s*\{\s*(\d+),\s*0x698Cu\s*\}", text)
    if not m:
        bad.append("job212: the k_row table of %s is not what check_images.py expects" % src)
    else:
        for mod, got in zip(("jobmod_87c8e5f63136_e2f28", "jobmod_867e5d2348b3_e2898"), (int(m.group(1)), int(m.group(2)))):
            if ids.get(mod) != got:
                bad.append("%s: %s registers image %d but the lift numbers the module %s" % (mod, src, got, ids.get(mod)))
    if bad:
        sys.exit("FAIL (native image ids): " + "; ".join(bad))
    print("native image ids: %d modules agree with jobmods_register.c" % (len(ROWS) + 2))


main()
