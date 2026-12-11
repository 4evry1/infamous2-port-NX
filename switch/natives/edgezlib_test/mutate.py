#!/usr/bin/env python3
"""mutate.py SRC DST NAME -- write DST = the native SRC with one seeded bug (the harness must FAIL on every one of them).
Every pattern must occur exactly once in SRC, else this stops: a mutant that silently equals the original proves nothing."""
import sys

MUTANTS = {
    # name: (old text, new text, what the bug is)
    "short_copy":     ("memcpy(ls + out, t->tmp, outsz);", "memcpy(ls + out, t->tmp, outsz ? outsz - 1 : 0);", "the last output byte is not written"),
    "extra_byte":     ("memcpy(ls + out, t->tmp, outsz);", "memcpy(ls + out, t->tmp, outsz); ls[out + outsz] ^= 0x5A;", "one byte past the output buffer is clobbered"),
    "ret_one":        ("    ctx->gpr[3] = z;", "    z._u32[0] = 1; ctx->gpr[3] = z;", "r3 = 1 instead of 0"),
    "r3_lanes":       ("    ctx->gpr[3] = z;", "    z._u32[2] = 0x1234; ctx->gpr[3] = z;", "r3 lane 2 is not zero"),
    "short_stream_ok": ("if (r != Z_STREAM_END || zs->total_out != outsz) {", "if (r != Z_STREAM_END) {", "a stream that ends short of the output size is taken"),
    "no_end_check":   ("if (r != Z_STREAM_END || zs->total_out != outsz) {", "if (zs->total_out != outsz) {", "a stream that fills the output without its end is taken"),
    "no_lr_slot":     ("    spu_ls_write128(ctx, sp + 0x10u, ctx->gpr[0]);               /* stqd r0, 16(r1)   (3DB8) */\n", "", "the link slot store is dropped"),
    "wrong_slot_r82": ("    spu_ls_write128(ctx, sp - 0x30u, ctx->gpr[82]);", "    spu_ls_write128(ctx, sp - 0x30u, ctx->gpr[83]);", "a saved-register slot holds the wrong register"),
    "clobber_r84":    ("    u128 z; memset(&z, 0, sizeof z);", "    ctx->gpr[84]._u32[1] ^= 1; u128 z; memset(&z, 0, sizeof z);", "a callee-saved register is changed"),
    "overlap_ok":     ("    if (ranges_overlap(out, outsz, in, insz) ||\n", "    if (0 ||\n", "overlapping input and output buffers are taken"),
    "no_room_check":  (" || (int32_t)ctx->gpr[1]._u32[1] < (int32_t)EZ_ROOM_MIN", "", "the stack-room check is gone (the lifted code halts on little room)"),
    "state_overlap_ok": ("        ranges_overlap(out, outsz, EZ_STATE_LO, EZ_STATE_HI - EZ_STATE_LO) || ranges_overlap(in, insz, EZ_STATE_LO, EZ_STATE_HI - EZ_STATE_LO) ||\n", "", "buffers over the inflate state are taken"),
    "stack_overlap_ok": ("        ranges_overlap(out, outsz, sp - EZ_STACK_DEAD, EZ_STACK_DEAD + 0x20u) || ranges_overlap(in, insz, sp - EZ_STACK_DEAD, EZ_STACK_DEAD + 0x20u)) {", "        0) {", "buffers over the stack zone are taken"),
    "mis_sp_ok":      ("(sp & 0xFu) || ", "", "a misaligned stack pointer is taken"),
    "in_zero_ok":     ("!in || in > 0x3FFFFu || ", "in > 0x3FFFFu || ", "input address 0 (NULL next_in) is taken"),
    "out_zero_ok":    ("!out || out > 0x3FFFFu || ", "out > 0x3FFFFu || ", "output address 0 (NULL next_out) is taken"),
}

if __name__ == "__main__":
    src, dst, name = sys.argv[1:4]
    if name == "list":
        for k, v in MUTANTS.items(): print("%-18s %s" % (k, v[2]))
        sys.exit(0)
    if name not in MUTANTS: sys.exit("unknown mutant %s (one of: %s)" % (name, " ".join(MUTANTS)))
    text = open(src).read()
    old, new, what = MUTANTS[name]
    if text.count(old) != 1: sys.exit("mutant %s: the pattern occurs %d times in %s: %r" % (name, text.count(old), src, old[:60]))
    open(dst, "w").write(text.replace(old, new))
    print("mutant %s: %s" % (name, what))
