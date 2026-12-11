"""selftest_liveproof.py -- unit tests of the liveness engine on hand-written lifted-format micro modules.
Each case: a main function calls D (the 'decoder', writes r40) and then does something; expected: is r40 live after the call (NOT PROVED) or dead (PROVED)."""
import os, sys, struct, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import liveproof as lp

CALL = ("ctx->gpr[0] = spu_link(0x%X); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; m_spu_func_%08X(ctx); "
        "spu_drain_call(ctx, 0x%X); ctx->host_depth--; spu_img_restore(ctx, _si); }")
D = "void m_spu_func_00004100(spu_context* ctx) {\n    ctx->gpr[40] = spu_il(7);\n    SPU_RET(ctx);\n}\n"


def fn(addr, body):
    return "void m_spu_func_%08X(spu_context* ctx) {\n%s\n}\n" % (addr, "\n".join("    " + l for l in body))


READ40 = "ctx->gpr[9] = spu_ai(ctx->gpr[40], 1);"
F_READS = fn(0x4300, [READ40, "SPU_RET(ctx);"])
cases = []


def case(name, body, extra="", words=None, expect_live=True, imm=False):
    cases.append((name, body, extra, words or {}, expect_live))


def main_fn(body, extra_calls=None):
    return fn(0x4000, [CALL % (0x4010, 0x4100, 0x4010)] + body)


case("read right after return", [READ40, "SPU_RET(ctx);"])
case("write then read", ["ctx->gpr[40] = spu_il(1);", READ40, "SPU_RET(ctx);"], expect_live=False)
case("read on one path only (branch skips the write)", ["if (ctx->gpr[5]._u32[0] == 0) goto L1;", "ctx->gpr[40] = spu_il(1);", "L1:", READ40, "SPU_RET(ctx);"])
case("lane write does not kill", ["ctx->gpr[40]._u32[0] = 1;", READ40, "SPU_RET(ctx);"])
case("read in a function it tail-jumps to", ["{ SPU_DIRECT(ctx, 0x4300, m_spu_func_00004300); }"], extra=F_READS)
case("tail target never reads it", ["{ SPU_DIRECT(ctx, 0x4300, m_spu_func_00004300); }"], extra=fn(0x4300, ["ctx->gpr[9] = spu_il(1);", "SPU_RET(ctx);"]), expect_live=False)
case("caller reads after our function returns", ["SPU_RET(ctx);"],
     extra=fn(0x4200, [CALL % (0x4210, 0x4000, 0x4210), READ40, "SPU_RET(ctx);"]))
case("callee must-writes it, then read", [CALL % (0x4020, 0x4400, 0x4020), READ40, "SPU_RET(ctx);"],
     extra=fn(0x4400, ["ctx->gpr[40] = spu_il(3);", "SPU_RET(ctx);"]), expect_live=False)
case("callee writes it on one path only, then read", [CALL % (0x4020, 0x4400, 0x4020), READ40, "SPU_RET(ctx);"],
     extra=fn(0x4400, ["if (ctx->gpr[5]._u32[0] == 0) goto L2;", "ctx->gpr[40] = spu_il(3);", "L2:", "SPU_RET(ctx);"]))
case("callee reads it", [CALL % (0x4020, 0x4300, 0x4020), "SPU_RET(ctx);"], extra=F_READS)
case("indirect call, target in the image table reads it",
     ["ctx->gpr[97] = spu_il(0x4300);" if False else "ctx->gpr[97] = spu_ls_read128(ctx, 0x5000);",
      "{ uint32_t _tg = ctx->gpr[97]._u32[0]; ctx->gpr[0] = spu_link(0x4030); int32_t _si = (int32_t)ctx->image_id; ctx->pc = _tg; ctx->host_depth++; "
      "spu_indirect_branch(ctx); spu_drain_call(ctx, 0x4030); ctx->host_depth--; spu_img_restore(ctx, _si); }", "SPU_RET(ctx);"],
     extra=F_READS, words={0x5000: 0x4300})
case("indirect call, nothing in the image points at the reader",
     ["ctx->gpr[97] = spu_ls_read128(ctx, 0x5000);",
      "{ uint32_t _tg = ctx->gpr[97]._u32[0]; ctx->gpr[0] = spu_link(0x4030); int32_t _si = (int32_t)ctx->image_id; ctx->pc = _tg; ctx->host_depth++; "
      "spu_indirect_branch(ctx); spu_drain_call(ctx, 0x4030); ctx->host_depth--; spu_img_restore(ctx, _si); }", "SPU_RET(ctx);"],
     extra=F_READS, words={0x5000: 0x4777}, expect_live=False)
case("jump table target reads it",
     ["ctx->gpr[7] = spu_ila(0x4180);", "ctx->gpr[6] = spu_ls_read128(ctx, ctx->gpr[7]._u32[0] + 0x0);", "ctx->gpr[2] = spu_a(ctx->gpr[6], ctx->gpr[7]);",
      "ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;"],
     extra=F_READS + fn(0x4310, ["SPU_RET(ctx);"]), words={0x4180: 0x180, 0x4184: 0x190})
case("jump table whose targets do not read it",
     ["ctx->gpr[7] = spu_ila(0x4180);", "ctx->gpr[6] = spu_ls_read128(ctx, ctx->gpr[7]._u32[0] + 0x0);", "ctx->gpr[2] = spu_a(ctx->gpr[6], ctx->gpr[7]);",
      "ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;"],
     extra=fn(0x4300, ["SPU_RET(ctx);"]) + fn(0x4310, ["SPU_RET(ctx);"]), words={0x4180: 0x180, 0x4184: 0x190}, expect_live=False)
case("pic-skip idiom: the code after the bi reads it",
     ["ctx->gpr[2] = spu_link(0x4010);", "ctx->gpr[2] = spu_ai(ctx->gpr[2], 8);",
      "ctx->int_enable = 0; ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;", READ40, "SPU_RET(ctx);"])
case("return through a stack-reloaded address, read after the caller continues",
     ["ctx->gpr[2] = spu_ls_read128(ctx, ctx->gpr[1]._u32[0] + 0x10);",
      "ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;"],
     extra=fn(0x4200, [CALL % (0x4210, 0x4000, 0x4210), READ40, "SPU_RET(ctx);"]))
case("speculative-style block: both paths followed",
     ["{ spu_spec_acc _sa = SPU_SPEC_INIT();", "  if (__builtin_expect(spu_spec_fail[0] < g_spu_spec_cap, 1)) {", "    u128 _n9;", "    _n9 = spu_ai(ctx->gpr[40], 1);",
      "    if (__builtin_expect(SPU_SPEC_OK(_sa), 1)) { ctx->gpr[9] = _n9; goto spu_spec_done_0; }", "  }", "  ctx->gpr[9] = spu_il(0);", "spu_spec_done_0:; }", "SPU_RET(ctx);"])


def run():
    bad = 0
    for name, body, extra, words, expect_live in cases:
        text = "".join([main_fn(body), D, extra])
        img = bytearray(0x2000)
        for a, w in words.items():
            struct.pack_into(">I", img, a - 0x4000, w & 0xFFFFFFFF)
        with tempfile.TemporaryDirectory() as td:
            p, ip = os.path.join(td, "m.c"), os.path.join(td, "m.bin")
            open(p, "w").write(text)
            open(ip, "wb").write(bytes(img))
            M, A, ijr, IT, badu = lp.build(p, ip)
            live = A.RET[0x4100] & lp.R_VOL
        got = bool(live & (1 << 40))
        ok = got == expect_live
        bad += not ok
        print("%-72s r40 live after D: %-5s expected %-5s %s" % (name, got, expect_live, "ok" if ok else "FAIL"))
    print("selftest: %d/%d ok" % (len(cases) - bad, len(cases)))
    return bad


if __name__ == "__main__":
    sys.exit(1 if run() else 0)
