/* The inner loop of Edge Geometry's blend-shape function, image 223 at
 * 0x4280. The entry hook and the lifted prologue prepare both position streams. */
/* Only the final four inputs escape in guest registers. Reconstruct them from
 * the immutable snapshot, before enabling the model's blend. The shadow replay
 * additionally evaluates the original loop against its independent side LS. */
static void edge_blend_tail(const EgItem* it, u128* base, u128* delta)
{
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(CSR_FAST);
    for (unsigned i = 0; i < 4; ++i) {
        EgV streams[5];
        eg_vertex(it, it->n4 - 4u + i, EG_POSITION | EG_NORMAL, streams);
        memcpy(&base[i], &streams[0], sizeof(u128));
        memcpy(&delta[i], &streams[4], sizeof(u128));
    }
    _mm_setcsr(csr);
}

static int edge_blend_loop_native(spu_context* ctx)
{
    const uint32_t count = ctx->gpr[13]._u32[0];
    const uint32_t delta_start = ctx->gpr[8]._u32[0];
    const uint32_t position_start = ctx->gpr[80]._u32[0];
    EgItem* it = &t_eg;
    const u128 weight = ctx->gpr[12];
    const int pending = it->state == EG_SKINNED && it->blend_pending;
    const int fused = pending && !SPU_LS_DBG_ON && g_spu_spec_cap &&
        it->ls == ctx->ls && delta_start == ctx->gpr[14]._u32[0] &&
        eg_blend_matches(it, count, delta_start, position_start, weight);
    if (pending) {
        it->blend_pending = 0;
        if (!fused) eg_materialize(ctx->ls, it, EGM_41F8);
    }
    if (SPU_LS_DBG_ON || !g_spu_spec_cap || count < EDGE_BLEND_MIN_VERTICES ||
        (count & 3u) || count > SPU_LS_SIZE / 16u ||
        ((delta_start | position_start) & 15u) || delta_start != ctx->gpr[14]._u32[0])
        return 0;
    const uint32_t bytes = count * 16u;
    if (delta_start > SPU_LS_SIZE - bytes || position_start > SPU_LS_SIZE - bytes)
        return 0;

    u128 delta[4], base[4], blended[4];
    const int shadow = fused && g_eg_test;
    for (uint32_t offset = fused && !shadow ? bytes - 64u : 0; offset < bytes; offset += 64u) {
        if (fused && offset + 64u == bytes) edge_blend_tail(it, base, delta);
        const uint32_t source = delta_start + offset;
        const uint32_t destination = position_start + offset;
        for (unsigned vertex = 0; vertex < 4; vertex++) {
            if (shadow) {
                const u128 d = lq(t_eg_side, source + 16u * vertex);
                const u128 p = lq(t_eg_side, destination + 16u * vertex);
                if (offset + 64u == bytes &&
                    (memcmp(&delta[vertex], &d, 16) || memcmp(&base[vertex], &p, 16))) {
                    fprintf(stderr, "[edge-blend] tail mismatch at %u\n",vertex);
                    abort();
                }
                delta[vertex] = d;
                base[vertex] = p;
            } else if (!fused) {
                delta[vertex] = spu_ls_read128(ctx, source + 16u * vertex);
                base[vertex] = spu_ls_read128(ctx, destination + 16u * vertex);
            }
        }

        /* Speculation is guarded by the same range check and exact retry as the lift. */
        spu_spec_acc range = SPU_SPEC_INIT();
        for (unsigned vertex = 0; vertex < 4; vertex++)
            blended[vertex] = spu_fma_spec(delta[vertex], weight, base[vertex], &range);
        if (!SPU_SPEC_OK(range)) {
            for (unsigned vertex = 0; vertex < 4; vertex++)
                blended[vertex] = spu_fma_lean(delta[vertex], weight, base[vertex]);
        }

        if (fused) {
            if (shadow)
                for (unsigned i = 0; i < 4; ++i) sq(t_eg_side, destination + 16u*i, blended[i]);
            continue;
        }
        /* Read the entire group before the first store, including on aliased streams. */
        spu_ls_write128(ctx, destination + 16u, blended[1]);
        spu_ls_write128(ctx, destination, blended[0]);
        spu_ls_write128(ctx, destination + 32u, blended[2]);
        spu_ls_write128(ctx, destination + 48u, blended[3]);
    }

    if (fused) {
        it->blend_count = count;
        it->blend_weight = weight._u32[0];
        SPU_EGPU_ADD(blend_deferred, 1);
        if (it->active_tail) {
            static _Thread_local unsigned long long segments, vertices;
            vertices += it->numv;
            if (++segments == 1 || !(segments & 2047u))
                fprintf(stderr, "[edge-tail] this worker deferred=%llu vertices=%llu\n", segments, vertices);
        }
    }
    /* Reconstruct the complete guest register state at the loop exit. */
    ctx->gpr[8] = spu_ai(ctx->gpr[14], (int32_t)bytes);
    ctx->gpr[14] = ctx->gpr[8];
    ctx->gpr[13] = spu_ai(ctx->gpr[13], -(int32_t)count);
    ctx->gpr[15] = spu_ai(ctx->gpr[80], (int32_t)bytes - 64);
    ctx->gpr[27] = spu_ai(ctx->gpr[80], (int32_t)bytes);
    ctx->gpr[80] = ctx->gpr[27];
    ctx->gpr[25] = delta[0];
    ctx->gpr[23] = delta[1];
    ctx->gpr[21] = delta[2];
    ctx->gpr[20] = delta[3];
    ctx->gpr[26] = base[0];
    ctx->gpr[24] = base[1];
    ctx->gpr[22] = base[2];
    ctx->gpr[11] = base[3];
    ctx->gpr[19] = blended[0];
    ctx->gpr[18] = blended[1];
    ctx->gpr[17] = blended[2];
    ctx->gpr[16] = blended[3];
    return 1;
}
