/*
 * (rsx-replay) PS3RECOMP_RSX_REPLAY=2: check mode of the draw replay. See rsx_replay.h.
 *
 * Three parts:
 *  1. A recording copy of the backend's table. Every call is forwarded unchanged, so what
 *     the backend receives is exactly what it received without the copy. The copy keeps
 *     the state the backend holds (what the engine sent last: the engine's delta and
 *     fastdraw paths leave out binds the backend already has) and, per draw call, turns
 *     it into a canonical output: resources are named by what they hold (a texture by
 *     its create arguments and uploaded bytes, a pipeline by its shader text and state,
 *     a persistent buffer by its bytes), never by handle, so a draw that was a raw upload
 *     the first time and a resident buffer the next compares equal.
 *  2. A list of the guest-memory spans a draw read (the engine's eng_guest_ptr and
 *     eng_hash_span call rsx_replay_span), hashed when the draw is done.
 *  3. A table of records: key -> (spans with their hashes, canonical output).
 */
/* Included by rsx_draw_engine.c (a unity include like rsx_draw_delta.inc: no build-list change, and the
 * test harnesses that compile the engine from an explicit source list need none). XXH3 comes from the engine. */
#include "rsx_replay.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef RR_MUTANT
#define RR_MUTANT 0
#endif

enum {
    RR_MAX_SPANS = 256,
    RR_TABLE = 16384,
    RR_MAP = 131072,
    RR_REG_CAP = 2048,
    RR_LOG_MAX = 16
};
#define RR_BIG (16ull << 20)

static __thread char rr_tls_tag;   /* identity of the calling thread (no pthread_self: nothing new to link on Horizon) */

static inline u64 rr_mix(u64 h, u64 v)
{
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 32;
    return h;
}
static inline u64 rr_hash(const void* p, u64 n)
{
    return (p && n) ? XXH3_64bits(p, (size_t)n) : 0x1234ull;
}

/* ---- handle -> canonical id maps (open addressing, tombstones, rehash) --------- */
typedef struct { u32 key, state; u64 id, len; } rr_ent;            /* state 0 empty, 1 live, 2 dead */
typedef struct { rr_ent* e; u32 live, dead; } rr_map;

static inline u32 rr_slot(u32 key) { return (key * 2654435761u) >> 15; }   /* 17 bits */

static rr_ent* rr_get(rr_map* m, u32 key)
{
    if (!m->e) return NULL;
    u32 i = rr_slot(key) & (RR_MAP - 1);
    for (u32 n = 0; n < RR_MAP; n++, i = (i + 1) & (RR_MAP - 1)) {
        rr_ent* e = &m->e[i];
        if (e->state == 0) return NULL;
        if (e->state == 1 && e->key == key) return e;
    }
    return NULL;
}
static void rr_rehash(rr_map* m)
{
    rr_ent* old = m->e;
    rr_ent* fresh = (rr_ent*)calloc(RR_MAP, sizeof(rr_ent));
    if (!fresh) return;
    m->e = fresh; m->live = m->dead = 0;
    for (u32 j = 0; old && j < RR_MAP; j++) {
        if (old[j].state != 1) continue;
        u32 i = rr_slot(old[j].key) & (RR_MAP - 1);
        while (fresh[i].state) i = (i + 1) & (RR_MAP - 1);
        fresh[i] = old[j];
        m->live++;
    }
    free(old);
}
static rr_ent* rr_put(rr_map* m, u32 key, u64 id, u64 len)
{
    if (!m->e) { m->e = (rr_ent*)calloc(RR_MAP, sizeof(rr_ent)); if (!m->e) return NULL; }
    rr_ent* e = rr_get(m, key);
    if (!e) {
        if ((m->live + m->dead) * 10u > RR_MAP * 7u) rr_rehash(m);
        if ((m->live + m->dead) * 10u > RR_MAP * 7u) return NULL;
        u32 i = rr_slot(key) & (RR_MAP - 1);
        while (m->e[i].state == 1) i = (i + 1) & (RR_MAP - 1);
        e = &m->e[i];
        if (e->state == 2) m->dead--;
        m->live++;
        e->key = key; e->state = 1;
    }
    e->id = id; e->len = len;
    return e;
}
static void rr_del(rr_map* m, u32 key)
{
    rr_ent* e = rr_get(m, key);
    if (e) { e->state = 2; m->live--; m->dead++; }
}

/* ---- the canonical output of a draw --------------------------------------------- */
typedef struct {
    u64 vtx_id, idx_id, chain, clear_id, pipe_id;
    u64 tex_id[RSX_BE_MAX_TEXTURES], samp_id[RSX_BE_MAX_TEXTURES];
    u64 vtex_id[RSX_BE_MAX_VERTEX_TEXTURES], vsamp_id[RSX_BE_MAX_VERTEX_TEXTURES];
    u64 vs_tail_id, vs_plan_id, ps_id;
    u32 dropped, ndraws, nclear;
    u32 topology, vcount, stride, icount;
    u32 ntgt, depth, tgt[RSX_BE_MAX_COLOR_TARGETS];
    u32 tmask, vmask;
    float vp[4]; u32 sc[4]; u32 sref; float bias[2]; int clamp, hud; u32 hud_w;
    u32 vs_form, vs_first, vs_count, vs_tail, vs_total, vs_full;
    u32 ps_bytes;
} rr_out;

#define RRF(name) { #name, offsetof(rr_out, name), sizeof(((rr_out*)0)->name) }
static const struct { const char* name; u32 off, size; } rr_fields[] = {
    RRF(dropped), RRF(ndraws), RRF(nclear), RRF(clear_id), RRF(chain),
    RRF(topology), RRF(vcount), RRF(stride), RRF(icount), RRF(vtx_id), RRF(idx_id),
    RRF(pipe_id), RRF(ntgt), RRF(depth), RRF(tgt),
    RRF(tmask), RRF(tex_id), RRF(samp_id), RRF(vmask), RRF(vtex_id), RRF(vsamp_id),
    RRF(vp), RRF(sc), RRF(sref), RRF(bias), RRF(clamp), RRF(hud), RRF(hud_w),
    RRF(vs_form), RRF(vs_first), RRF(vs_count), RRF(vs_tail), RRF(vs_total), RRF(vs_full),
    RRF(vs_tail_id), RRF(vs_plan_id), RRF(ps_bytes), RRF(ps_id)
};
enum { RR_NFIELDS = sizeof rr_fields / sizeof rr_fields[0] };

typedef struct { const u8* p; u64 len, h; } rr_span;
typedef struct rr_rec {
    u64 k0, k1;
    rr_out out;
    u32 xgen, nspans, ngen, gen[8];
    rr_span spans[1];
} rr_rec;

static struct {
    const rsx_draw_backend* real;
    rsx_draw_backend be, real_copy;   /* real_copy: the real table as it was when copied: a backend that edits its own table later is noticed */
    int attached, final_registered;
    /* the draw being recorded */
    int active;
    const void* owner;                 /* the recording thread, by the address of its TLS tag */
    u64 k0, k1;
    u32 xgen, ngen, gen[8], vol;
    rr_span spans[RR_MAX_SPANS];
    u32 nspans, span_over;
    rr_out cur;
    u32 ndraws, nclear, ncreate, kind;
    u64 chain, clear_id;
    /* the state the backend holds, as the engine last sent it */
    u32 tgt[RSX_BE_MAX_COLOR_TARGETS], ntgt, depth, pipe;
    u32 tex[RSX_BE_MAX_TEXTURES], tmask; rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32 vtex[RSX_BE_MAX_VERTEX_TEXTURES], vmask; rsx_be_sampler_desc vsamp[RSX_BE_MAX_VERTEX_TEXTURES];
    float vp[4]; u32 sc[4]; u32 sref; float bias[2]; int clamp, hud; u32 hud_w;
    u32 vs_form, vs_first, vs_count, vs_tail, vs_total, vs_full; u64 vs_tail_id, vs_plan_id;
    u32 ps_bytes; u64 ps_id;
    rr_map tex_map, pipe_map, vb_map;
    rr_rec* table[RR_TABLE];
    /* counters */
    u64 draws, miss, evict, keyhit, valid, span_changed, equal, mismatch, unvalidatable, warm, dropped, clears, volatiles, gen_changed;
    u64 field_mm[RR_NFIELDS], gen_idx[8], ev_equal, ev_mismatch;
    u64 last_print_ms; u32 logged, ev_logged;
} s_rrp;

static const char* const rr_mismatch_hint = "key or span list incomplete";

/* ---- the recording table ---------------------------------------------------------- */
#define RR_REAL s_rrp.real

static u32 rr_texture_create(void* u, rsx_be_format f, u32 w, u32 h, u32 mips, u32 faces, u32 remap, u32 rf)
{
    const u32 t = RR_REAL->texture_create(u, f, w, h, mips, faces, remap, rf);
    s_rrp.ncreate++;
    if (t) {
        u64 id = rr_mix(0x7E57ull, (u64)f);
        id = rr_mix(id, ((u64)w << 32) | h); id = rr_mix(id, ((u64)mips << 32) | faces);
        id = rr_mix(id, ((u64)remap << 32) | rf);
        rr_put(&s_rrp.tex_map, t, id, 0);
    }
    return t;
}
static void rr_texture_upload(void* u, u32 t, u32 face, u32 mip, u32 w, u32 h, const void* src, u32 row, u32 rows)
{
    rr_ent* e = rr_get(&s_rrp.tex_map, t);
    if (e) {
        u64 id = rr_mix(e->id, rr_hash(src, (u64)row * rows));
        id = rr_mix(id, ((u64)face << 40) | ((u64)mip << 32) | ((u64)w << 16) | h);
        e->id = id;
    }
    s_rrp.ncreate++;
    RR_REAL->texture_upload(u, t, face, mip, w, h, src, row, rows);
}
static u32 rr_texture_create_3d(void* u, rsx_be_format f, u32 w, u32 h, u32 d, u32 mips, u32 remap, u32 rf)
{
    const u32 t = RR_REAL->texture_create_3d(u, f, w, h, d, mips, remap, rf);
    s_rrp.ncreate++;
    if (t) {
        u64 id = rr_mix(0x3D57ull, (u64)f);
        id = rr_mix(id, ((u64)w << 32) | h); id = rr_mix(id, ((u64)d << 32) | mips);
        id = rr_mix(id, ((u64)remap << 32) | rf);
        rr_put(&s_rrp.tex_map, t, id, 0);
    }
    return t;
}
static void rr_texture_upload_3d(void* u, u32 t, u32 z, u32 mip, u32 w, u32 h, const void* src, u32 row)
{
    rr_ent* e = rr_get(&s_rrp.tex_map, t);
    if (e) {
        u64 id = rr_mix(e->id, rr_hash(src, (u64)row * h));
        id = rr_mix(id, ((u64)z << 40) | ((u64)mip << 32) | ((u64)w << 16) | h);
        e->id = id;
    }
    s_rrp.ncreate++;
    RR_REAL->texture_upload_3d(u, t, z, mip, w, h, src, row);
}
static void rr_texture_release(void* u, u32 t) { rr_del(&s_rrp.tex_map, t); RR_REAL->texture_release(u, t); }
/* a surface argument is a target handle, or a snapshot taken earlier (a texture): name it by what it is */
static u64 rr_src_id(u32 h)
{
    const rr_ent* e = rr_get(&s_rrp.tex_map, h);
    return e ? e->id : (u64)h;
}
static u32 rr_surface_view(void* u, u32 s, u32 remap, u32 f)
{
    const u64 sid = rr_src_id(s);
    const u32 t = RR_REAL->surface_view(u, s, remap, f);
    if (t) rr_put(&s_rrp.tex_map, t, rr_mix(rr_mix(0x5EEull, sid), ((u64)remap << 32) | f), 0);
    return t;
}
static u32 rr_depth_snapshot(void* u, u32 d, u32 w, u32 h)
{
    const u32 t = RR_REAL->depth_snapshot(u, d, w, h);
    if (t) rr_put(&s_rrp.tex_map, t, rr_mix(rr_mix(0xD5ull, d), ((u64)w << 32) | h), 0);
    return t;
}
static u32 rr_depth_snapshot_rgba8(void* u, u32 d, u32 w, u32 h)
{
    const u32 t = RR_REAL->depth_snapshot_rgba8(u, d, w, h);
    if (t) rr_put(&s_rrp.tex_map, t, rr_mix(rr_mix(0xD58ull, d), ((u64)w << 32) | h), 0);
    return t;
}
static u32 rr_color_snapshot(void* u, u32 s)
{
    const u64 sid = rr_src_id(s);
    const u32 t = RR_REAL->color_snapshot(u, s);
    if (t) rr_put(&s_rrp.tex_map, t, rr_mix(0xC5ull, sid), 0);
    return t;
}
static u32 rr_color_reduce(void* u, u32 s, u32 w, u32 h)
{
    const u64 sid = rr_src_id(s);
    const u32 t = RR_REAL->color_reduce(u, s, w, h);
    if (t) rr_put(&s_rrp.tex_map, t, rr_mix(rr_mix(0xC4ull, sid), ((u64)w << 32) | h), 0);
    return t;
}
static u32 rr_pipeline_create(void* u, const char* vs, const char* ps, const rsx_be_render_state* rs,
                              const rsx_vertex_layout_plan* layout, u32 stride, rsx_be_format f, u32 count)
{
    const u32 p = RR_REAL->pipeline_create(u, vs, ps, rs, layout, stride, f, count);
    s_rrp.ncreate++;
    if (p) {
        u64 id = rr_mix(rr_hash(vs, vs ? strlen(vs) : 0), rr_hash(ps, ps ? strlen(ps) : 0));
        id = rr_mix(id, rr_hash(rs, sizeof *rs));
        id = rr_mix(id, layout ? (((u64)layout->mask << 32) | layout->count) : 0ull);
        id = rr_mix(id, ((u64)stride << 32) | (u32)f);
        id = rr_mix(id, count);
        rr_put(&s_rrp.pipe_map, p, id, 0);
    }
    return p;
}
static void rr_pipeline_release(void* u, u32 p) { rr_del(&s_rrp.pipe_map, p); RR_REAL->pipeline_release(u, p); }
static u32 rr_vbuf_create(void* u, const void* d, u32 n)
{
    const u32 b = RR_REAL->vbuf_create(u, d, n);
    s_rrp.ncreate++;
    if (b) rr_put(&s_rrp.vb_map, b, rr_hash(d, n), n);
    return b;
}
static void rr_vbuf_release(void* u, u32 b) { rr_del(&s_rrp.vb_map, b); RR_REAL->vbuf_release(u, b); }

static void rr_bind_targets(void* u, const u32* s, u32 n, u32 d)
{
    const u32 c = n > RSX_BE_MAX_COLOR_TARGETS ? RSX_BE_MAX_COLOR_TARGETS : n;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++) s_rrp.tgt[i] = (i < c && s) ? s[i] : 0u;
    s_rrp.ntgt = c; s_rrp.depth = d;
    RR_REAL->bind_targets(u, s, n, d);
}
static void rr_bind_pipeline(void* u, u32 p) { s_rrp.pipe = p; RR_REAL->bind_pipeline(u, p); }
static void rr_bind_vs_constants(void* u, const void* d, u32 b)
{
    s_rrp.vs_form = 1; s_rrp.vs_full = b; s_rrp.vs_first = s_rrp.vs_count = s_rrp.vs_tail = s_rrp.vs_total = 0;
    s_rrp.vs_tail_id = s_rrp.vs_plan_id = 0;
    RR_REAL->bind_vs_constants(u, d, b);
}
static void rr_note_range(u32 form, u32 first, u32 count, const void* tail, u32 tb, u32 total)
{
    s_rrp.vs_form = form; s_rrp.vs_full = 0; s_rrp.vs_first = first; s_rrp.vs_count = count; s_rrp.vs_tail = tb; s_rrp.vs_total = total;
    s_rrp.vs_tail_id = rr_hash(tail, tb); s_rrp.vs_plan_id = 0;
}
static void rr_bind_vs_constants_range(void* u, const void* rows, u32 first, u32 count, const void* tail, u32 tb, u32 total)
{
    rr_note_range(2, first, count, tail, tb, total);
    RR_REAL->bind_vs_constants_range(u, rows, first, count, tail, tb, total);
}
#ifdef __SWITCH__
static void rr_bind_vs_constants_sparse(void* u, const void* rows, u32 first, u32 count, const void* tail, u32 tb,
                                        u32 total, const rsx_constant_plan* plan)
{
    rr_note_range(3, first, count, tail, tb, total);
    if (plan) {
        u64 id = rr_mix(plan->count, plan->rows);
        for (u32 i = 0; i < plan->count && i < RSX_CONSTANT_MAX_SPANS; i++)
            id = rr_mix(id, ((u64)plan->spans[i].first << 32) | plan->spans[i].count);
        s_rrp.vs_plan_id = id;
    }
    RR_REAL->bind_vs_constants_sparse(u, rows, first, count, tail, tb, total, plan);
}
#endif
static void rr_bind_ps_constants(void* u, const void* d, u32 b)
{
    s_rrp.ps_bytes = b; s_rrp.ps_id = rr_hash(d, b);
    RR_REAL->bind_ps_constants(u, d, b);
}
static void rr_bind_textures(void* u, const u32* t, const rsx_be_sampler_desc* s, u32 mask)
{
    for (u32 i = 0; i < RSX_BE_MAX_TEXTURES; i++) {
        const int on = (mask >> i) & 1u;
        s_rrp.tex[i] = (on && t) ? t[i] : 0u;
        if (on && s) s_rrp.samp[i] = s[i];
    }
    s_rrp.tmask = mask;
    RR_REAL->bind_textures(u, t, s, mask);
}
static void rr_bind_vertex_textures(void* u, const u32* t, const rsx_be_sampler_desc* s, u32 mask)
{
    for (u32 i = 0; i < RSX_BE_MAX_VERTEX_TEXTURES; i++) {
        const int on = (mask >> i) & 1u;
        s_rrp.vtex[i] = (on && t) ? t[i] : 0u;
        if (on && s) s_rrp.vsamp[i] = s[i];
    }
    s_rrp.vmask = mask;
    RR_REAL->bind_vertex_textures(u, t, s, mask);
}
static void rr_set_viewport(void* u, float x, float y, float w, float h)
{ s_rrp.vp[0] = x; s_rrp.vp[1] = y; s_rrp.vp[2] = w; s_rrp.vp[3] = h; RR_REAL->set_viewport(u, x, y, w, h); }
static void rr_set_scissor(void* u, u32 x, u32 y, u32 w, u32 h)
{ s_rrp.sc[0] = x; s_rrp.sc[1] = y; s_rrp.sc[2] = w; s_rrp.sc[3] = h; RR_REAL->set_scissor(u, x, y, w, h); }
static void rr_set_stencil_ref(void* u, u32 r) { s_rrp.sref = r; RR_REAL->set_stencil_ref(u, r); }
static void rr_set_hud(void* u, int hud, u32 w)
{
    if (hud < 3) { s_rrp.hud = hud; s_rrp.hud_w = w; }   /* 3 and 4 come with a present, not a draw */
    RR_REAL->set_hud(u, hud, w);
}
static void rr_set_depth_bias(void* u, float c, float s) { s_rrp.bias[0] = c; s_rrp.bias[1] = s; RR_REAL->set_depth_bias(u, c, s); }
static void rr_set_depth_clamp(void* u, int c) { s_rrp.clamp = c; RR_REAL->set_depth_clamp(u, c); }
static void rr_clear_color(void* u, u32 s, const float c[4])
{
    s_rrp.nclear++; s_rrp.clear_id = rr_mix(rr_mix(s_rrp.clear_id, 0xCCull + s), rr_hash(c, 16));
    RR_REAL->clear_color(u, s, c);
}
static void rr_clear_depth_stencil(void* u, u32 d, u32 f, float z, u8 st)
{
    s_rrp.nclear++; s_rrp.clear_id = rr_mix(rr_mix(s_rrp.clear_id, 0xCDull + d), ((u64)f << 32) | ((u64)st << 24) | rr_hash(&z, 4));
    RR_REAL->clear_depth_stencil(u, d, f, z, st);
}

/* canonical ids of what a draw uses */
static u64 rr_tex_id(rr_map* unused, u32 h)
{
    (void)unused;
    if (!h) return 0;
    const rr_ent* e = rr_get(&s_rrp.tex_map, h);
    return e ? e->id : rr_mix(0xBADull, h);
}
static u64 rr_buf_id(u32 h, u64 want_bytes)
{
    const rr_ent* e = rr_get(&s_rrp.vb_map, h);
    if (!e) return rr_mix(0xB0Bull, h);
    return e->len == want_bytes ? e->id : rr_mix(e->id, e->len);
}

/* One draw call: the state the backend holds + what it draws. */
static void rr_draw_call(u32 kind, rsx_topology topo, u32 vcount, u32 stride, u64 vid, u32 icount, u64 iid)
{
    if (!s_rrp.active) return;
    if (s_rrp.ndraws) s_rrp.chain = rr_mix(s_rrp.chain, rr_hash(&s_rrp.cur, sizeof s_rrp.cur));
    rr_out* o = &s_rrp.cur;
    memset(o, 0, sizeof *o);
    s_rrp.ndraws++; s_rrp.kind = kind;
    o->topology = (u32)topo; o->vcount = vcount; o->stride = stride; o->icount = icount;
    o->vtx_id = vid; o->idx_id = iid;
    {
        const rr_ent* p = s_rrp.pipe ? rr_get(&s_rrp.pipe_map, s_rrp.pipe) : NULL;
        o->pipe_id = s_rrp.pipe ? (p ? p->id : rr_mix(0xBADF1ull, s_rrp.pipe)) : 0;
    }
    o->ntgt = s_rrp.ntgt; o->depth = s_rrp.depth;
    memcpy(o->tgt, s_rrp.tgt, sizeof o->tgt);
    o->tmask = s_rrp.tmask;
    for (u32 i = 0; i < RSX_BE_MAX_TEXTURES; i++)
        if ((s_rrp.tmask >> i) & 1u) {
            o->tex_id[i] = rr_tex_id(NULL, s_rrp.tex[i]); o->samp_id[i] = rr_hash(&s_rrp.samp[i], sizeof s_rrp.samp[i]);
#ifdef RR_DEBUG
            fprintf(stderr, "[rr-debug] draw %llu unit %u handle %u known %d id %llx\n", (unsigned long long)s_rrp.draws, i, s_rrp.tex[i],
                    rr_get(&s_rrp.tex_map, s_rrp.tex[i]) != NULL, (unsigned long long)o->tex_id[i]);
#endif
        }
    o->vmask = s_rrp.vmask;
    for (u32 i = 0; i < RSX_BE_MAX_VERTEX_TEXTURES; i++)
        if ((s_rrp.vmask >> i) & 1u) { o->vtex_id[i] = rr_tex_id(NULL, s_rrp.vtex[i]); o->vsamp_id[i] = rr_hash(&s_rrp.vsamp[i], sizeof s_rrp.vsamp[i]); }
    memcpy(o->vp, s_rrp.vp, sizeof o->vp); memcpy(o->sc, s_rrp.sc, sizeof o->sc);
    o->sref = s_rrp.sref; memcpy(o->bias, s_rrp.bias, sizeof o->bias);
    o->clamp = s_rrp.clamp; o->hud = s_rrp.hud; o->hud_w = s_rrp.hud_w;
    o->vs_form = s_rrp.vs_form; o->vs_first = s_rrp.vs_first; o->vs_count = s_rrp.vs_count; o->vs_tail = s_rrp.vs_tail;
    o->vs_total = s_rrp.vs_total; o->vs_full = s_rrp.vs_full; o->vs_tail_id = s_rrp.vs_tail_id; o->vs_plan_id = s_rrp.vs_plan_id;
    o->ps_bytes = s_rrp.ps_bytes; o->ps_id = s_rrp.ps_id;
}
static void rr_draw(void* u, rsx_topology t, const void* v, u32 vc, u32 st, const u32* idx, u32 ic)
{
    rr_draw_call(1, t, vc, st, rr_hash(v, (u64)vc * st), idx ? ic : 0, idx ? rr_hash(idx, (u64)ic * 4u) : 0);
    RR_REAL->draw(u, t, v, vc, st, idx, ic);
}
static void rr_draw_vbuf(void* u, rsx_topology t, u32 vb, u32 vc, u32 st, const u32* idx, u32 ic)
{
    rr_draw_call(2, t, vc, st, rr_buf_id(vb, (u64)vc * st), idx ? ic : 0, idx ? rr_hash(idx, (u64)ic * 4u) : 0);
    RR_REAL->draw_vbuf(u, t, vb, vc, st, idx, ic);
}
static void rr_draw_vbuf_ib(void* u, rsx_topology t, u32 vb, u32 vc, u32 st, u32 ib, u32 ic)
{
    rr_draw_call(3, t, vc, st, rr_buf_id(vb, (u64)vc * st), ic, rr_buf_id(ib, (u64)ic * 4u));
    RR_REAL->draw_vbuf_ib(u, t, vb, vc, st, ib, ic);
}
static void rr_draw_vbuf_ib_again(void* u, rsx_topology t, u32 vb, u32 vc, u32 st, u32 ib, u32 ic)
{
    rr_draw_call(4, t, vc, st, rr_buf_id(vb, (u64)vc * st), ic, rr_buf_id(ib, (u64)ic * 4u));
    RR_REAL->draw_vbuf_ib_again(u, t, vb, vc, st, ib, ic);
}

/* ---- mode, wrap -------------------------------------------------------------------- */
int rsx_replay_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char* e = getenv("PS3RECOMP_RSX_REPLAY");
        mode = 0;
        if (e && e[0] == '2' && !e[1]) mode = 2;
        else if (e && e[0] == '1' && !e[1])
            fprintf(stderr, "[rsx-replay] PS3RECOMP_RSX_REPLAY=1 (replay instead of translate) is not implemented: running as 0\n");
        if (mode == 2)
            fprintf(stderr, "[rsx-replay] check mode on (PS3RECOMP_RSX_REPLAY=2): every draw is translated as usual, then recorded and compared\n");
    }
    return mode;
}

int rsx_replay_is_wrapper(const rsx_draw_backend* be) { return be == &s_rrp.be; }

static void rr_print(const char* why);
static void rr_final(void) { if (s_rrp.draws) rr_print("exit"); }

const rsx_draw_backend* rsx_replay_wrap(const rsx_draw_backend* real)
{
    if (!real || real == &s_rrp.be) return real;
    s_rrp.real = real;
    s_rrp.real_copy = *real;
    s_rrp.be = *real;
#define RR_SET(name) if (real->name) s_rrp.be.name = rr_##name;
    RR_SET(texture_create) RR_SET(texture_upload) RR_SET(texture_release)
    RR_SET(texture_create_3d) RR_SET(texture_upload_3d)
    RR_SET(surface_view) RR_SET(depth_snapshot) RR_SET(depth_snapshot_rgba8) RR_SET(color_snapshot) RR_SET(color_reduce)
    RR_SET(pipeline_create) RR_SET(pipeline_release)
    RR_SET(vbuf_create) RR_SET(vbuf_release)
    RR_SET(bind_targets) RR_SET(bind_pipeline) RR_SET(bind_vs_constants) RR_SET(bind_vs_constants_range)
#ifdef __SWITCH__
    RR_SET(bind_vs_constants_sparse)
#endif
    RR_SET(bind_ps_constants) RR_SET(bind_textures) RR_SET(bind_vertex_textures)
    RR_SET(set_viewport) RR_SET(set_scissor) RR_SET(set_stencil_ref) RR_SET(set_hud)
    RR_SET(set_depth_bias) RR_SET(set_depth_clamp)
    RR_SET(draw) RR_SET(draw_vbuf) RR_SET(draw_vbuf_ib) RR_SET(draw_vbuf_ib_again)
    RR_SET(clear_color) RR_SET(clear_depth_stencil)
#undef RR_SET
    s_rrp.attached = 1;
    if (!s_rrp.final_registered) { s_rrp.final_registered = 1; atexit(rr_final); }
    return &s_rrp.be;
}

/* ---- spans ------------------------------------------------------------------------- */
void rsx_replay_span(int kind, const void* ptr, u64 len)
{
    if (!s_rrp.active || !ptr || !len) return;
    if (s_rrp.owner != (const void*)&rr_tls_tag) return;
    if (RR_MUTANT == 3 && kind == RSX_REPLAY_SPAN_MAP) return;
    if (RR_MUTANT == 4 && kind == RSX_REPLAY_SPAN_HASH) return;
    if (RR_MUTANT == 8 || RR_MUTANT == 11) return;
    for (u32 i = s_rrp.nspans; i-- > 0 && i + 4 >= s_rrp.nspans;)
        if (s_rrp.spans[i].p == (const u8*)ptr && s_rrp.spans[i].len == len) return;
    if (s_rrp.nspans >= RR_MAX_SPANS) { s_rrp.span_over = 1; return; }
    s_rrp.spans[s_rrp.nspans].p = (const u8*)ptr; s_rrp.spans[s_rrp.nspans].len = len; s_rrp.spans[s_rrp.nspans].h = 0;
    s_rrp.nspans++;
}

/* ---- key, records ------------------------------------------------------------------- */
void rsx_replay_begin(const rsx_replay_key_in* in)
{
    static u32 buf[2 * RR_REG_CAP];
    if (!s_rrp.attached || !in) return;
    if (memcmp(s_rrp.real, &s_rrp.real_copy, sizeof s_rrp.real_copy)) rsx_replay_wrap(s_rrp.real);
    s_rrp.active = 1; s_rrp.owner = &rr_tls_tag;
    s_rrp.nspans = 0; s_rrp.span_over = 0;
    s_rrp.vol = 0; s_rrp.ndraws = 0; s_rrp.nclear = 0; s_rrp.ncreate = 0; s_rrp.chain = 0; s_rrp.clear_id = 0; s_rrp.xgen = in->xgen; s_rrp.ngen = in->ngen > 8u ? 8u : in->ngen; memcpy(s_rrp.gen, in->gen, sizeof s_rrp.gen);
    u32 n = 0;
    for (u32 i = 0; i < in->nregs && i < RR_REG_CAP; i++) {
        if (!in->mask[i]) continue;
        if (RR_MUTANT == 1 && i == (0x0334u >> 2)) continue;                 /* stencil reference */
        if (RR_MUTANT == 6 && ((i >= (0x1A00u >> 2) && i < (0x1C00u >> 2)) || (i >= (0x1840u >> 2) && i < (0x1880u >> 2)))) continue;   /* texture units */
        if (RR_MUTANT == 9 && i >= (0x1680u >> 2) && i < (0x16C0u >> 2)) continue;   /* vertex array offsets */
        buf[n++] = i; buf[n++] = in->regs[i];
    }
    XXH128_hash_t h = XXH3_128bits_withSeed(buf, (size_t)n * 4u, 0x5252ull);
    if (RR_MUTANT != 2) h = XXH3_128bits_withSeed(in->vp, (size_t)in->vp_words * 4u, h.low64 ^ (h.high64 * 3u));
    if (RR_MUTANT != 5) h = XXH3_128bits_withSeed(in->a, in->a_bytes, h.low64 ^ (h.high64 * 3u));
    h = XXH3_128bits_withSeed(in->b, in->b_bytes, h.low64 ^ (h.high64 * 3u));
    s_rrp.k0 = h.low64; s_rrp.k1 = h.high64;
}

static u32 rr_diff(const rr_out* a, const rr_out* b, u32* first, int count)
{
    u32 n = 0;
    *first = RR_NFIELDS;
    for (u32 i = 0; i < RR_NFIELDS; i++) {
        if ((RR_MUTANT == 10 || RR_MUTANT == 11) && (!strcmp(rr_fields[i].name, "vtx_id") || !strcmp(rr_fields[i].name, "idx_id"))) continue;
        if (memcmp((const u8*)a + rr_fields[i].off, (const u8*)b + rr_fields[i].off, rr_fields[i].size)) {
            if (*first == RR_NFIELDS) *first = i;
            if (count) s_rrp.field_mm[i]++;
            n++;
        }
    }
    return n;
}

static rr_rec* rr_make(const rr_out* o)
{
    rr_rec* r = (rr_rec*)malloc(sizeof(rr_rec) + (s_rrp.nspans ? s_rrp.nspans - 1u : 0u) * sizeof(rr_span));
    if (!r) return NULL;
    r->k0 = s_rrp.k0; r->k1 = s_rrp.k1; r->out = *o; r->xgen = s_rrp.xgen; r->nspans = s_rrp.nspans;
    r->ngen = s_rrp.ngen; memcpy(r->gen, s_rrp.gen, sizeof r->gen);
    memcpy(r->spans, s_rrp.spans, s_rrp.nspans * sizeof(rr_span));
    return r;
}

static u64 rr_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000ull + (u64)ts.tv_nsec / 1000000ull;
}

static void rr_print(const char* why)
{
    char fm[1024]; int w = 0;
    fm[0] = 0;
    for (u32 i = 0; i < RR_NFIELDS; i++)
        if (s_rrp.field_mm[i] && w < (int)sizeof fm - 40) w += snprintf(fm + w, sizeof fm - (size_t)w, " %s=%llu", rr_fields[i].name, (unsigned long long)s_rrp.field_mm[i]);
    fprintf(stderr, "[rsx-replay] %s draws=%llu keyhit=%llu (valid=%llu equal=%llu MISMATCH=%llu | span-changed=%llu gen-changed=%llu) key-miss=%llu evict=%llu "
            "unvalidatable=%llu with-clear=%llu volatile=%llu dropped=%llu warm=%llu moved[events,surfaces,depths,textures,icons]=%llu,%llu,%llu,%llu,%llu event-only-moved: equal=%llu ev-mismatch=%llu fields:%s\n", why,
            (unsigned long long)s_rrp.draws, (unsigned long long)s_rrp.keyhit, (unsigned long long)s_rrp.valid, (unsigned long long)s_rrp.equal,
            (unsigned long long)s_rrp.mismatch, (unsigned long long)s_rrp.span_changed, (unsigned long long)s_rrp.gen_changed, (unsigned long long)s_rrp.miss,
            (unsigned long long)s_rrp.evict, (unsigned long long)s_rrp.unvalidatable, (unsigned long long)s_rrp.clears, (unsigned long long)s_rrp.volatiles, (unsigned long long)s_rrp.dropped,
            (unsigned long long)s_rrp.warm, (unsigned long long)s_rrp.gen_idx[0], (unsigned long long)s_rrp.gen_idx[1],
            (unsigned long long)s_rrp.gen_idx[2], (unsigned long long)s_rrp.gen_idx[3], (unsigned long long)s_rrp.gen_idx[4],
            (unsigned long long)s_rrp.ev_equal, (unsigned long long)s_rrp.ev_mismatch, fm[0] ? fm : " none");
}

void rsx_replay_volatile(void) { if (s_rrp.active) s_rrp.vol = 1; }

void rsx_replay_end(void)
{
    if (!s_rrp.active) return;
    s_rrp.active = 0;
    rr_out o;
    if (s_rrp.ndraws) o = s_rrp.cur; else { memset(&o, 0, sizeof o); o.dropped = 1; s_rrp.dropped++; }
    o.ndraws = s_rrp.ndraws; o.chain = s_rrp.chain; o.nclear = s_rrp.nclear; o.clear_id = s_rrp.clear_id;
    if (s_rrp.ncreate) s_rrp.warm++;
    s_rrp.draws++;
    /* a clear inside a draw is a first-use event (a depth target's first clear): not repeated by a replay, so a draw
     * with one is neither filed nor compared */
    int big = s_rrp.span_over;
    if (s_rrp.nclear) { s_rrp.clears++; big = 2; }
    else if (s_rrp.vol) { s_rrp.volatiles++; big = 2; }
    for (u32 i = 0; i < s_rrp.nspans; i++) {
        if (s_rrp.spans[i].len > RR_BIG) { big = 1; continue; }
        s_rrp.spans[i].h = rr_hash(s_rrp.spans[i].p, s_rrp.spans[i].len);
    }
    const u32 slot = (u32)(s_rrp.k0 & (RR_TABLE - 1));
    rr_rec* r = s_rrp.table[slot];
    if (big) {
        if (big == 1) s_rrp.unvalidatable++;
        free(r); s_rrp.table[slot] = NULL;
    } else if (r && r->k0 == s_rrp.k0 && r->k1 == s_rrp.k1) {
        s_rrp.keyhit++;
        int valid = r->xgen == s_rrp.xgen;
        if (valid && (r->ngen != s_rrp.ngen || memcmp(r->gen, s_rrp.gen, sizeof r->gen))) {
            valid = 0; s_rrp.gen_changed++;
            for (u32 i = 0; i < 8; i++) if (r->gen[i] != s_rrp.gen[i]) s_rrp.gen_idx[i]++;   /* every moved version is counted */
        }
        else if (!valid) s_rrp.gen_changed++;
        for (u32 i = 0; valid && i < r->nspans; i++)
            if (rr_hash(r->spans[i].p, r->spans[i].len) != r->spans[i].h) valid = 0;
        if (RR_MUTANT == 7) valid = r->xgen == s_rrp.xgen;                  /* no span check at all */
        /* Information, not a verdict: the version vector moved only by events (clears, write-backs, presents) and the
         * spans still hold. Would a replay across them have been exact? ev-mismatch > 0 says an event can change a
         * draw's output while registers and spans do not (a texture the engine marked changed after a write-back). */
        if (!valid && r->xgen == s_rrp.xgen && r->ngen == s_rrp.ngen && r->gen[0] != s_rrp.gen[0]) {
            int only = 1, ok = 1;
            for (u32 i = 1; i < 8; i++) if (r->gen[i] != s_rrp.gen[i]) only = 0;
            for (u32 i = 0; only && ok && i < r->nspans; i++)
                if (rr_hash(r->spans[i].p, r->spans[i].len) != r->spans[i].h) ok = 0;
            if (only && ok) {
                u32 f;
                if (rr_diff(&r->out, &o, &f, 0)) {
                    s_rrp.ev_mismatch++;
                    if (s_rrp.ev_logged < 4) { s_rrp.ev_logged++;
                        fprintf(stderr, "[rsx-replay] ev-mismatch #%llu draw %llu key %016llx first field %s (an event moved; registers and spans did not)\n",
                                (unsigned long long)s_rrp.ev_mismatch, (unsigned long long)s_rrp.draws, (unsigned long long)s_rrp.k0, rr_fields[f].name); }
                } else s_rrp.ev_equal++;
            }
        }
        if (!valid) {
            if (r->xgen == s_rrp.xgen && r->ngen == s_rrp.ngen && !memcmp(r->gen, s_rrp.gen, sizeof r->gen)) s_rrp.span_changed++;
            rr_rec* n = rr_make(&o); free(r); s_rrp.table[slot] = n;
        } else {
            s_rrp.valid++;
            u32 first;
            if (!rr_diff(&r->out, &o, &first, 1)) {
                s_rrp.equal++;
                /* keep the record; take over spans this draw read that it lacks */
                u32 add = 0;
                for (u32 i = 0; i < s_rrp.nspans; i++) {
                    u32 j = 0;
                    for (; j < r->nspans; j++) if (r->spans[j].p == s_rrp.spans[i].p && r->spans[j].len == s_rrp.spans[i].len) break;
                    if (j == r->nspans) s_rrp.spans[add++] = s_rrp.spans[i];
                }
                if (add && r->nspans + add <= RR_MAX_SPANS) {
                    rr_rec* g = (rr_rec*)realloc(r, sizeof(rr_rec) + (r->nspans + add - 1u) * sizeof(rr_span));
                    if (g) { memcpy(g->spans + g->nspans, s_rrp.spans, add * sizeof(rr_span)); g->nspans += add; s_rrp.table[slot] = g; }
                }
            } else {
                s_rrp.mismatch++;
                if (s_rrp.logged < RR_LOG_MAX) {
                    s_rrp.logged++;
                    char d[512]; int w = 0;
                    (void)first;
                    for (u32 i = 0; i < RR_NFIELDS && w < (int)sizeof d - 80; i++) {
                        const u8* a = (const u8*)&r->out + rr_fields[i].off;
                        const u8* b = (const u8*)&o + rr_fields[i].off;
                        if (!memcmp(a, b, rr_fields[i].size)) continue;
                        const u32 esz = (rr_fields[i].size >= 8 && rr_fields[i].size % 8 == 0) ? 8u : (rr_fields[i].size >= 4 ? 4u : rr_fields[i].size);
                        u32 k = 0;
                        while (memcmp(a + k * esz, b + k * esz, esz) == 0) k++;
                        u64 va = 0, vb = 0;
                        memcpy(&va, a + k * esz, esz); memcpy(&vb, b + k * esz, esz);
                        w += snprintf(d + w, sizeof d - (size_t)w, " %s[%u] %llx->%llx", rr_fields[i].name, k,
                                      (unsigned long long)va, (unsigned long long)vb);
                    }
                    fprintf(stderr, "[rsx-replay] MISMATCH #%llu (%s) draw %llu key %016llx kind %u spans %u:%s\n",
                            (unsigned long long)s_rrp.mismatch, rr_mismatch_hint, (unsigned long long)s_rrp.draws,
                            (unsigned long long)s_rrp.k0, s_rrp.kind, r->nspans, d);
                }
                rr_rec* n = rr_make(&o); free(r); s_rrp.table[slot] = n;
            }
        }
    } else {
        if (r) s_rrp.evict++;
        s_rrp.miss++;
        free(r);
        s_rrp.table[slot] = rr_make(&o);
    }
    if ((s_rrp.draws & 255u) == 0) {
        const u64 now = rr_ms();
        if (!s_rrp.last_print_ms) s_rrp.last_print_ms = now;
        else if (now - s_rrp.last_print_ms >= 10000ull) { s_rrp.last_print_ms = now; rr_print("10s"); }
    }
}

#undef RR_REAL
