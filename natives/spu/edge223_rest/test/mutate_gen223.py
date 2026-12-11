#!/usr/bin/env python3
"""mutate_gen223.py <generated .inc> <mutant number>: put ONE deliberate bug into (a copy of) the generated native; the differential tests must fail.
Exit 3 when the mutant is not applicable (text not found). Number 0 lists the mutants. (From switch/natives/enemy/test/mutate_gen.py of the job-217 work.)"""
import re, sys

MUT = {}


def mutant(n, what):
    def deco(f):
        MUT[n] = (what, f)
        return f
    return deco


def all_sub(pat, repl, s, flags=0):
    t, n = re.subn(pat, repl, s, flags=flags)
    if not n:
        sys.exit(3)
    return t


def first_sub(pat, repl, s, flags=0, nth=1):
    ms = list(re.finditer(pat, s, flags))
    if len(ms) < nth:
        sys.exit(3)
    m = ms[nth - 1]
    return s[:m.start()] + (repl(m) if callable(repl) else repl) + s[m.end():]


@mutant(1, "a lane shuffle takes another lane (first K_SHW use)")
def m1(s):
    return first_sub(r"K_SHW\((R\[\d+\]|\w+), (\S+), (\d), (\d), (\d), (\d)\)", lambda m: "K_SHW(%s, %s, %d, %s, %s, %s)" % (m.group(1), m.group(2), (int(m.group(3)) + 1) % 8, m.group(4), m.group(5), m.group(6)), s)


@mutant(2, "a word rotate by one word too many (first K_ROTW use)")
def m2(s):
    return first_sub(r"K_ROTW\((R\[\d+\]|\w+), (\d)\)", lambda m: "K_ROTW(%s, %d)" % (m.group(1), (int(m.group(2)) + 1) % 4), s)


@mutant(3, "a byte rotate by one byte too many (every spu_rotqbyi with a literal amount)")
def m3(s):
    return all_sub(r"spu_rotqbyi\((R\[\d+\]|\w+), (\d+)\)", lambda m: "spu_rotqbyi(%s, %d)" % (m.group(1), (int(m.group(2)) + 1) % 16), s)


@mutant(4, "a constant shufb pattern of the byte form has a wrong word (every spu_shufb(a, b, K128(...)))")
def m4(s):
    return all_sub(r"spu_shufb\((R\[\d+\]|\w+), ([^,]+), K128\(0x([0-9A-F]{8})U", lambda m: "spu_shufb(%s, %s, K128(0x%08XU" % (m.group(1), m.group(2), int(m.group(3), 16) ^ 0x04040404), s)


@mutant(5, "r3, the result, is not stored back")
def m5(s):
    return first_sub(r"(nat_exit:\n(?:    ctx->gpr\[\d+\] = R\[\d+\];\n)*?)    ctx->gpr\[3\] = R\[3\];\n", lambda m: m.group(1), s)


@mutant(6, "a callee-saved register (r86) is not stored back at the exit")
def m6(s):
    return first_sub(r"(nat_exit:\n(?:    ctx->gpr\[\d+\] = R\[\d+\];\n)*?)    ctx->gpr\[86\] = R\[86\];\n", lambda m: m.group(1), s)


@mutant(7, "a matched volatile register (r7) is not stored back at the exit")
def m7(s):
    return first_sub(r"(nat_exit:\n(?:    ctx->gpr\[\d+\] = R\[\d+\];\n)*?)    ctx->gpr\[7\] = R\[7\];\n", lambda m: m.group(1), s)


@mutant(8, "a spill store of the prologue is dropped (the first r80 spill)")
def m8(s):
    return first_sub(r"    spu_ls_write128\(ctx, R\[1\]\._u32\[0\] \+ -0x10, R\[80\]\);\n", "", s)


@mutant(9, "a conditional branch is inverted (the first == 0 test on a halfword)")
def m9(s):
    return first_sub(r"if \(R\[(\d+)\]\._u16\[0\] == 0\) goto", lambda m: "if (R[%s]._u16[0] != 0) goto" % m.group(1), s)


@mutant(10, "a call-out does not store one of the registers its callee reads (the second store of the first call-out)")
def m10(s):
    return first_sub(r"(    \{   /\* call out to[^\n]*\n        ctx->gpr\[\d+\] = R\[\d+\];\n)        ctx->gpr\[\d+\] = R\[\d+\];\n", lambda m: m.group(1), s)


@mutant(11, "no call-out reloads the registers its callee may write (every reload after a call-out removed)")
def m11(s):
    return all_sub(r"(spu_img_restore\(ctx, si_c\);\n)((?:        R\[\d+\] = ctx->gpr\[\d+\];\n)+)", lambda m: m.group(1), s)


@mutant(12, "a bail-out does not run the drain (the lifted continuation is not run: the first one inside a pasted-in call)")
def m12(s):
    return first_sub(r"ctx->host_depth\+\+; spu_drain_call\(ctx, 0x[0-9A-F]+\); ctx->host_depth--; spu_img_restore\(ctx, si_\d+\);\n        R\[", "ctx->host_depth++; ctx->host_depth--;\n        R[", s)


@mutant(13, "the top-level bail-out stores nothing for its continuation (the first bail-out's stores removed)")
def m13(s):
    return first_sub(r"(an interrupt can be taken[^\n]*\n)((?:        ctx->gpr\[\d+\] = R\[\d+\];\n)+)", lambda m: m.group(1), s)


@mutant(14, "a bail-out inside a pasted-in call does not reload what the continuation wrote (the reloads of the first such bail-out removed)")
def m14(s):
    return first_sub(r"(spu_img_restore\(ctx, si_\d+\);\n)((?:        R\[\d+\] = ctx->gpr\[\d+\];\n)+)(        goto c\d+_ret;)", lambda m: m.group(1) + m.group(3), s)


@mutant(15, "a channel write takes another register (the first MFC_LSA write)")
def m15(s):
    return first_sub(r"spu_wrch\(ctx, MFC_LSA, R\[(\d+)\]\)", lambda m: "spu_wrch(ctx, MFC_LSA, R[%d])" % ((int(m.group(1)) + 1) % 128), s)


@mutant(16, "a channel write is dropped (the first MFC_EAL write)")
def m16(s):
    return first_sub(r"    spu_wrch\(ctx, MFC_EAL, R\[\d+\]\);\n", "", s)


@mutant(17, "two channel writes are swapped (the first MFC_TagID write and the one after it)")
def m17(s):
    return first_sub(r"(    spu_wrch\(ctx, MFC_TagID, R\[\d+\]\);\n)(    spu_wrch\(ctx, \w+, R\[\d+\]\);\n)", lambda m: m.group(2) + m.group(1), s)


@mutant(18, "an interrupt-enable store is wrong (the first ctx->int_enable = 0 becomes 1)")
def m18(s):
    return first_sub(r"ctx->int_enable = 0;", "ctx->int_enable = 1;", s)


@mutant(19, "the const branch-indirect does not ask the runtime (SPU_CONST_BI_OK removed: every bail-out is dead code)")
def m19(s):
    return all_sub(r" && SPU_CONST_BI_OK\(ctx, 0x[0-9A-F]+u\)", "", s)


@mutant(20, "a local-store write goes to the neighbouring quadword (the 20th spu_ls_write128 with a register base)")
def m20(s):
    return first_sub(r"spu_ls_write128\(ctx, (R\[\d+\]\._u32\[0\] \+ )(-?0x[0-9A-F]+), ", lambda m: "spu_ls_write128(ctx, %s%s, " % (m.group(1), "0x%X" % ((int(m.group(2), 16) + 16) & 0xFFFFFFFF) if int(m.group(2), 16) >= 0 else m.group(2)), s, nth=20)


@mutant(21, "a local-store read goes to the neighbouring quadword (the 20th spu_ls_read128 with a register base)")
def m21(s):
    return first_sub(r"= spu_ls_read128\(ctx, (R\[\d+\]\._u32\[0\] \+ )(-?0x[0-9A-F]+)\);", lambda m: "= spu_ls_read128(ctx, %s%s);" % (m.group(1), "0x%X" % ((int(m.group(2), 16) + 16) & 0xFFFFFFFF) if int(m.group(2), 16) >= 0 else m.group(2)), s, nth=20)


@mutant(22, "the host depth is not restored after a call-out")
def m22(s):
    return first_sub(r"spu_drain_call\(ctx, (0x[0-9A-F]+)\); ctx->host_depth--; spu_img_restore\(ctx, si_c\);", lambda m: "spu_drain_call(ctx, %s); spu_img_restore(ctx, si_c);" % m.group(1), s)


@mutant(23, "the alignment assumption on r1 is not checked")
def m23(s):
    return first_sub(r"if \(R\[1\]\._u32\[0\] & 15u\) \{ K_PRE_FAIL\(K_ID_\w+\); return 0; \}", "", s)


@mutant(24, "the link register is not set before the first call-out")
def m24(s):
    return first_sub(r"(    R\[0\] = spu_link\(0x[0-9A-F]+\);\n)(    \{   /\* call out)", lambda m: m.group(2), s)


EQUIVALENT = set()

if __name__ == "__main__":
    path, n = sys.argv[1], int(sys.argv[2])
    if n == 0:
        for k, (w, _) in sorted(MUT.items()):
            print(k, w)
        sys.exit(0)
    s = open(path).read()
    cut = s.index("\nstatic int k_")            # the mutants change the function, not the shared helper macros above it
    head, body = s[:cut], s[cut:]
    t = MUT[n][1](body)
    if t == body:
        sys.exit(3)
    open(path, "w").write(head + t)
    print("MUTANT %d: %s" % (n, MUT[n][0]))
