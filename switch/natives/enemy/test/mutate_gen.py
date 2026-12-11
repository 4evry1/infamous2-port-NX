#!/usr/bin/env python3
"""mutate_gen.py <generated .inc> <mutant number>: put ONE deliberate bug into (a copy of) the generated native; the differential test must fail.
Exit 3 when the mutant is not applicable (text not found)."""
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


def first_sub(pat, repl, s, flags=0):
    m = re.search(pat, s, flags)
    if not m:
        sys.exit(3)
    return s[:m.start()] + (repl(m) if callable(repl) else repl) + s[m.end():]


@mutant(1, "a lane shuffle takes lane 1 where it should take lane 0 (first K_SHW use)")
def m1(s):
    return first_sub(r"K_SHW\((R\[\d+\]), (\S+), (\d), (\d), (\d), (\d)\)", lambda m: "K_SHW(%s, %s, %d, %s, %s, %s)" % (m.group(1), m.group(2), (int(m.group(3)) + 1) % 8, m.group(4), m.group(5), m.group(6)), s)


@mutant(2, "a word rotate by one word too many (first K_ROTW use)")
def m2(s):
    return first_sub(r"K_ROTW\((R\[\d+\]), (\d)\)", lambda m: "K_ROTW(%s, %d)" % (m.group(1), (int(m.group(2)) + 1) % 4), s)


@mutant(3, "a byte rotate by one byte too many (every spu_rotqbyi with a literal amount)")
def m3(s):
    return all_sub(r"spu_rotqbyi\((R\[\d+\]), (\d+)\)", lambda m: "spu_rotqbyi(%s, %d)" % (m.group(1), (int(m.group(2)) + 1) % 16), s)


@mutant(4, "a constant shufb pattern of the byte form has a wrong word (every spu_shufb(a, b, K128(...)))")
def m4(s):
    return all_sub(r"spu_shufb\((R\[\d+\]), ([^,]+), K128\(0x([0-9A-F]{8})U", lambda m: "spu_shufb(%s, %s, K128(0x%08XU" % (m.group(1), m.group(2), int(m.group(3), 16) ^ 0x04040404), s)


@mutant(5, "a multiply-add is a multiply-subtract (every K_RAW_FMA use)")
def m5(s):
    return all_sub(r"K_RAW_FMA\(", lambda m: "K_RAW_FMS(", s)


@mutant(6, "the lean twin of a float run is wrong (first spu_fm_lean use)")
def m6(s):
    return first_sub(r"spu_fm_lean\(", "spu_fa_lean(", s)


@mutant(7, "r3, the result, is not stored back")
def m7(s):
    return first_sub(r"(nat_exit:\n(?:    ctx->gpr\[\d+\] = R\[\d+\];\n)*?)    ctx->gpr\[3\] = R\[3\];\n", lambda m: m.group(1), s)


@mutant(8, "a callee-saved register (r90) is not stored back")
def m8(s):
    return first_sub(r"\n    ctx->gpr\[90\] = R\[90\];", "", s)


@mutant(9, "the alignment assumption on r3 is not checked")
def m9(s):
    return first_sub(r"if \(R\[3\]\._u32\[0\] & 15u\) \{ K_PRE_FAIL\(K_ID_\w+\); return 0; \}", "if (0) { return 0; }", s)


@mutant(10, "the range checks of the store bases are not made")
def m10(s):
    return all_sub(r"if \(!K_RANGE_OK\(R\[\d+\]\._u32\[0\], [-\d]+, [-\d]+\)\) \{ [^\n]*return 0; \}", lambda m: "", s)


@mutant(11, "the constant pool is not checked at the entry")
def m11(s):
    return first_sub(r"if \(!K_POOL_OK\(ctx\)\) \{ K_PRE_FAIL\(K_ID_\w+\); return 0; \}", "", s)


@mutant(12, "a spill store of the prologue is dropped (the first r80 spill)")
def m12(s):
    return first_sub(r"    spu_ls_write128\(ctx, R\[1\]\._u32\[0\] \+ -0x10, R\[80\]\);\n", "", s)


@mutant(13, "a conditional branch is inverted (the first == 0 test on a halfword)")
def m13(s):
    return first_sub(r"if \(R\[(\d+)\]\._u16\[0\] == 0\) goto", lambda m: "if (R[%s]._u16[0] != 0) goto" % m.group(1), s)


@mutant(14, "the pool-dirty flag is never set (the guard of stores of unknown address is removed)")
def m14(s):
    return all_sub(r"k_pd \|= \(uint32_t\)\(\(\(ka & 0x3FFF0u\) - 0x9BE0u\) < 0x30u\);", lambda m: "", s)


@mutant(15, "a pool-pattern fold takes the wrong lane (every guarded fold's first lane moved)")
def m15(s):
    return all_sub(r"(k_pd \? spu_shufb\([^;]*?\) : K_SHW\((R\[\d+\]), (R\[\d+\]), )(\d), (\d), (\d), (\d)\)", lambda m: "%s%s, %s, %s, %s)" % (m.group(1), (int(m.group(4)) + 1) % 8, m.group(5), m.group(6), m.group(7)), s)


@mutant(16, "NOT A BUG (must still pass): the pool-dirty flag is set from the start, so every pool-pattern shufb takes its slow arm (the byte-level helper on flushed inputs)")
def m16(s):
    return first_sub(r"uint32_t k_pd = 0;", "uint32_t k_pd = 1;", s)


@mutant(17, "no raw float result is flushed (every K_FL statement removed): a -0 reaches an integer consumer")
def m17(s):
    return all_sub(r"\n    (R\[\d+\]|\w+) = K_FL\(\1, [^;]*\);", lambda m: "", s)


@mutant(18, "a flush also takes the lanes that hold data (the keep words of every K_FL statement are zero)")
def m18(s):
    return all_sub(r"\n    ((?:R\[\d+\]|\w+) = K_FL\((?:R\[\d+\]|\w+), )0x[0-9A-F]{8}U, 0x[0-9A-F]{8}U, 0x[0-9A-F]{8}U, 0x[0-9A-F]{8}U\);",
                   lambda m: "\n    " + m.group(1) + "0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U);", s)


EQUIVALENT = {16}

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
