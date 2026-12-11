"""kernel_text.py -- the lifted text of the SPURS kernel's idle select loop (libsre_body_21480, function 0xCC8), shared by
gen_ref.py (the reference transcription) and patch_hooks.py (the hook). Both refuse any lift whose text is not the one this
native was written and verified against (EXPECTED_SHA256).

The text is the specification: switch/natives/spurs_kernel_native.c reproduces it, and spurs_kernel_ref.inc is it, statement
for statement, with the registers in a local array and the channel operations cut out."""
import hashlib
import re

# the two natives: idle = the kernel's idle select loop (libsre_body_21480 function 0xCC8), sel290 = the workload select function of the
# kernel image (libsre_spu_20380 function 0x290, the one the policy modules poll through LS[0x1E4])
TARGETS = {
    "idle": dict(func="libsre_body_21480_spu_func_00000CC8", file="libsre_body_21480/spu_recomp.c", mark="/* spurs-kernel-hook */",
                 sha="108a97822ad788f1935bfe0ce29f927aa6cc084af88189cf67b5afbc11907147"),
    "sel290": dict(func="libsre_spu_20380_spu_func_00000290", file="libsre_spu_20380/spu_recomp.c", mark="/* spurs-kernel-hook-290 */",
                   sha="e27348e250293d7c28997da112876b89c20d15647ccce4b7a27439883f9f42c5"),
}
FUNC_NAME = TARGETS["idle"]["func"]
HOOK_MARK = TARGETS["idle"]["mark"]
# sha256 of the function text (the line "void ..._00000CC8(spu_context* ctx) {" up to and including its closing "}" line, each
# line ended by "\n"), without the hook line.
EXPECTED_SHA256 = TARGETS["idle"]["sha"]


def read_function(path, target="idle"):
    """-> (lines before, function lines without the hook line, lines after, hook line present?)"""
    FUNC_NAME, HOOK_MARK = TARGETS[target]["func"], TARGETS[target]["mark"]
    text = open(path, "rb").read().decode("latin-1")
    lines = text.split("\n")
    start = None
    for i, l in enumerate(lines):
        if l.startswith("void " + FUNC_NAME + "(spu_context* ctx) {"):
            start = i
            break
    if start is None:
        raise SystemExit("kernel_text: %s has no function %s" % (path, FUNC_NAME))
    end = None
    for i in range(start + 1, len(lines)):
        if lines[i] == "}":
            end = i
            break
    if end is None:
        raise SystemExit("kernel_text: the end of %s not found" % FUNC_NAME)
    body = lines[start:end + 1]
    hooked = [l for l in body if HOOK_MARK in l]
    clean = [l for l in body if HOOK_MARK not in l]
    return lines[:start], clean, lines[end + 1:], bool(hooked), body


def function_sha256(clean_lines):
    return hashlib.sha256(("\n".join(clean_lines) + "\n").encode("latin-1")).hexdigest()


def check_text(clean_lines, target="idle"):
    sha = function_sha256(clean_lines)
    FUNC_NAME, EXPECTED_SHA256 = TARGETS[target]["func"], TARGETS[target]["sha"]
    if sha != EXPECTED_SHA256:
        raise SystemExit("kernel_text: the lifted text of %s is not the one verified (sha256 %s, expected %s); the native must be re-derived"
                         % (FUNC_NAME, sha, EXPECTED_SHA256))
    return sha


def statements(clean_lines):
    """the body lines (after the declaration lines) stripped of their indentation"""
    return [l.strip() for l in clean_lines[1:-1]]
