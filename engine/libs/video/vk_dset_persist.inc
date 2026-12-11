/*
 * (rsx-dset) Persistent descriptor sets: a draw's descriptor set kept across batches (frames).
 *
 * Included once by rsx_vulkan_backend.c, right before vk_eng_batch_set (it needs s_e2, s_epipe, s_eobj, vk_eng_image_infos and
 * vk_eng_write_set above it). PS3RECOMP_VK_DSET_PERSIST=0: off, vk_eng_batch_set exactly as it was. PS3RECOMP_VK_DSET_PERSIST_VERIFY=1: every hit
 * is also checked against what the draw would write now (vk_eng_image_infos): a difference is logged, counted and the set is not used.
 * PS3RECOMP_VK_DSET_PERSIST_N=<n> (64..16384, default 4096): sets kept per frame slot.
 *
 * Why. A draw's set is its two constant buffers' ranges, the sixteen views and the sixteen samplers; with the constant offsets dynamic, runs of
 * draws share one. vk_eng_batch_set already dedupes inside a batch, but every batch started from an empty table and a reset pool, so a frame
 * that draws the same ~1,500 materials as the one before it allocated and wrote ~1,400 sets again: image infos, 34 descriptors through
 * vkUpdateDescriptorSets (NVK: write_sampled_image_view_desc x16), ~4-5% of the RSX thread at the city spot. A set the GPU read last frame can
 * be bound again as it is: descriptors are read by the GPU, never changed by it.
 *
 * Contract, the whole of it:
 *  - A set is made once from the draw's key and never written again until it is recycled.
 *  - The key is what the contents are a function of: the buffer (the slot's uniform arena, so the cache is per frame slot), the two ranges, the
 *    pipeline's cube / volume masks (which units are declared typed), the tex mask and the engine handle of each unit in it, the sampler state
 *    of each unit that has a sampler, the live anisotropy level, and the three stand-in views (s_vk.dummy, the cube and the volume ones).
 *    Everything is by value: no pipeline or view handle that could be recycled by the driver names a thing here.
 *  - The views are the engine objects' (vk_eng_sample_view(h) is o->im.view, fixed when the object is made). An object's identity is its
 *    life counter s_eobj_life[h], bumped when the handle is handed out and when it is released: a set whose units all still have the life they
 *    had when it was written names the same live views. One whose unit does not is never used again (and is recycled later).
 *  - Samplers come from the append-only sampler table (never destroyed before shutdown), so a sampler state names one VkSampler for good.
 *  - A replaced uniform arena (vk_batch_arena) drops the slot's sets: they name the old buffer, and a new buffer may get the old handle value.
 *  - Frames in flight: a set is rewritten (recycled) only when the batch that last bound it has completed. The slot's epoch counts completed
 *    batches (vk_batch_completed); an entry remembers the epoch of its last use; epoch < the slot's epoch = idle. The cache is per slot and a slot has
 *    one batch in flight, so no other command buffer can hold a set of this slot's pool. An entry used in the open batch is never taken: a cache
 *    that is full of them (more distinct sets in one batch than it holds) hands out nothing and the draw takes the per-batch pool as before.
 *  - Sets of the persistent pool are never freed one by one; the pool goes with the backend.
 *  - What the argument rests on, outside this file: (1) an object's view (o->im.view), kind, faces and depth are set once, when the object is made, and
 *    the life counter moves when the slot is handed out and when it is released, so one life is one object; (2) no draw runs between vk_eng_alloc handing
 *    a slot out and the object being filled in (creation never draws), so no key can be published for a half-made object; (3) a slot's batch is
 *    submitted, and its fence waited for, before that slot records again (vk_fif_advance, vk_submit_and_wait_at), and vk_batch_completed runs right after
 *    that wait -- the epoch is for the open batch within a slot, and for the sets of the batches before it; (4) vk_eng_init empties every object slot
 *    without releasing it, which is why it moves every life too; (5) the backend runs on one thread at a time: the engine's thread, or with PS3RECOMP_VK_BT=1 (vk_threaded_be.h, now on Horizon and Linux too) the
 *    recording worker, which then makes every vk_pset_* call; the engine's thread only calls the backend directly after a drain (vk_tq_sync), so the cache, its
 *    descriptor pool (allocated from and reset by that one thread) and the vkUpdateDescriptorSets of its sets keep their external synchronisation.
 */
#define VK_PSET_DEFAULT 4096u

/* The work below is out of line on purpose: vk_eng_batch_set is inlined into the draw body (a hot function, 13 KB), and the lookup and write paths are
 * not worth more of its code than the calls (rsx_vulkan_backend.c is a PGO module and vk_eng_batch_set no longer matches the profile). */

typedef struct {
    VkBuffer            ubuf;
    u32                 vs, ps, cube_mask, vol_mask, tex_mask, aniso;
    u32                 tex[RSX_MAX_TEXTURES];                /* the engine handle of each unit in tex_mask, else 0 */
    rsx_be_sampler_desc samp[RSX_MAX_TEXTURES];               /* the state of each unit that has a sampler, else zero */
    VkImageView         stand_in[3];                          /* s_vk.dummy.view, the cube and the volume stand-ins */
} vk_pset_key;

typedef struct {
    vk_pset_key     key;
    u64             hash;
    u32             life[RSX_MAX_TEXTURES];                   /* s_eobj_life of each unit's handle when the set was written */
    VkDescriptorSet set;
    u32             epoch;                                    /* the slot's epoch at the last use */
    u16             next;                                     /* hash chain: entry index + 1 */
    u8              valid, ref, idle;                         /* in the table; used since the clock hand last passed; known idle (dropped) */
    VkDescriptorImageInfo* chk;                               /* VERIFY: the infos written (views, then samplers) */
} vk_pset_ent;

typedef struct {
    VkDescriptorPool pool;
    vk_pset_ent*     ent;
    u16*             head;
    u32              cap, hmask, n_alloc, hand, epoch, full_epoch;
    int              dead;                                    /* no pool / table could be made: this slot goes without */
    unsigned long long hit, miss, recycle, none, stale, vcmp, vdiff;
} vk_pset_slot;
static vk_pset_slot s_pset[VK_FIF_MAX];
static int s_pset_on = -1, s_pset_verify;
static u32 s_pset_cap = VK_PSET_DEFAULT;                       /* s_eobj_life (see above) is defined with s_eobj_sg */

static int vk_pset_enabled(void)
{
    if (__builtin_expect(s_pset_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_VK_DSET_PERSIST");
        const char* v = getenv("PS3RECOMP_VK_DSET_PERSIST_VERIFY");
        const char* n = getenv("PS3RECOMP_VK_DSET_PERSIST_N");
        s_pset_verify = v && *v && *v != '0';
        if (n && *n) { const long x = atol(n); s_pset_cap = (u32)(x < 64 ? 64 : x > 16384 ? 16384 : x); }
        s_pset_on = !(e && *e == '0');
    }
    return s_pset_on;
}

static inline u32 vk_pset_life(u32 h) { return h < VK_ENG_MAX_OBJ ? s_eobj_life[h] : 0u; }

static __attribute__((noinline)) void vk_pset_key_make(vk_pset_key* k, VkBuffer ubuf, u32 vs, u32 ps, int aniso, u32 sampler_mask)
{
    memset(k, 0, sizeof *k);
    k->ubuf = ubuf; k->vs = vs; k->ps = ps; k->aniso = (u32)aniso;
    if (s_e2.pipeline && s_e2.pipeline <= VK_ENG_MAX_PIPE) {
        k->cube_mask = s_epipe[s_e2.pipeline - 1].cube_mask;
        k->vol_mask = s_epipe[s_e2.pipeline - 1].vol_mask;
    }
    const u32 all = (1u << RSX_MAX_TEXTURES) - 1u;
    k->tex_mask = s_e2.tex_mask & all;
    for (u32 pending = k->tex_mask; pending; pending &= pending - 1u) {
        const u32 u = (u32)__builtin_ctz(pending);
        k->tex[u] = s_e2.tex[u];
    }
    for (u32 pending = sampler_mask & all; pending; pending &= pending - 1u) {
        const u32 u = (u32)__builtin_ctz(pending);
        k->samp[u] = s_e2.samp[u];
    }
    k->stand_in[0] = s_vk.dummy.view; k->stand_in[1] = s_dummy_cube.view; k->stand_in[2] = s_dummy_vol.view;
}

static u64 vk_pset_hash(const vk_pset_key* k)
{
    u64 h = 0x9E3779B97F4A7C15ull ^ (u64)(uintptr_t)k->ubuf;
    h = (h ^ ((u64)k->vs << 32 | k->ps)) * 0x100000001B3ull;
    h = (h ^ ((u64)k->tex_mask << 32 | k->aniso)) * 0x100000001B3ull;
    h = (h ^ ((u64)k->cube_mask << 32 | k->vol_mask)) * 0x100000001B3ull;
    for (u32 pending = k->tex_mask; pending; pending &= pending - 1u)
        h = (h ^ k->tex[__builtin_ctz(pending)]) * 0x100000001B3ull;
    return h ^ (h >> 29);
}

static __attribute__((noinline)) void vk_pset_unlink(vk_pset_slot* s, vk_pset_ent* e)
{
    const u32 idx = (u32)(e - s->ent) + 1u;
    u16* link = &s->head[(u32)e->hash & s->hmask];
    while (*link && *link != idx) link = &s->ent[*link - 1u].next;
    if (*link == idx) *link = e->next;
    e->next = 0;
    e->valid = 0;
}

/* The entry for `k` when its set still names what the draw would write now: every unit's object has the life it had, else the entry is dropped from
 * the table (its set stays untouched for the draws already recorded and is recycled after the batch). */
static __attribute__((noinline)) vk_pset_ent* vk_pset_find(vk_pset_slot* s, const vk_pset_key* k, u64 h)
{
    if (!s->ent) return NULL;
    for (u32 i = s->head[(u32)h & s->hmask]; i;) {
        vk_pset_ent* e = &s->ent[i - 1u];
        if (e->hash == h && !memcmp(&e->key, k, sizeof *k)) {
            for (u32 pending = k->tex_mask; pending; pending &= pending - 1u) {
                const u32 u = (u32)__builtin_ctz(pending);
                if (e->life[u] != vk_pset_life(k->tex[u])) { vk_pset_unlink(s, e); s->stale++; return NULL; }
            }
            return e;
        }
        i = e->next;
    }
    return NULL;
}

static __attribute__((noinline)) int vk_pset_slot_init(vk_pset_slot* s)
{
    u32 hsize = 1;
    while (hsize < s_pset_cap * 2u) hsize <<= 1;
    s->ent = (vk_pset_ent*)calloc(s_pset_cap, sizeof *s->ent);
    s->head = (u16*)calloc(hsize, sizeof *s->head);
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2u * s_pset_cap },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES * s_pset_cap },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES * s_pset_cap },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = s_pset_cap, .poolSizeCount = 3, .pPoolSizes = ps };
    if (!s->ent || !s->head || pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s->pool) != VK_SUCCESS) {
        VK_LOG("descriptor sets: the persistent cache could not be made (%u sets): per-batch sets only\n", s_pset_cap);
        free(s->ent); free(s->head); s->ent = NULL; s->head = NULL; s->pool = VK_NULL_HANDLE; s->dead = 1;
        return -1;
    }
    s->cap = s_pset_cap; s->hmask = hsize - 1u; s->n_alloc = s->hand = 0; s->full_epoch = 0;
    { static int said; if (!said++) VK_LOG("descriptor sets: persistent cache, %u sets per frame slot (PS3RECOMP_VK_DSET_PERSIST=0 off)%s\n",
                                           s->cap, s_pset_verify ? ", VERIFY" : ""); }
    return 0;
}

/* An entry to write a new set into: a never-used one (its set made now), else the clock hand's first idle one. NULL: none (the caller takes the
 * per-batch pool). The entry is out of the table and not valid until vk_pset_publish. */
static __attribute__((noinline)) vk_pset_ent* vk_pset_acquire(vk_pset_slot* s)
{
    if (s->dead) return NULL;
    if (!s->ent && vk_pset_slot_init(s)) return NULL;
    if (s->n_alloc < s->cap) {
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                            .descriptorPool = s->pool, .descriptorSetCount = 1,
                                            .pSetLayouts = &s_g.set_layout };
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) { s->none++; return NULL; }
        vk_pset_ent* e = &s->ent[s->n_alloc++];
        e->set = set; e->valid = 0; e->next = 0; e->ref = 0; e->idle = 0; e->epoch = s->epoch;
        return e;
    }
    if (s->full_epoch == s->epoch + 1u) { s->none++; return NULL; }    /* nothing was idle at the last look in this batch */
    for (u32 step = 0; step < 2u * s->cap; step++) {
        vk_pset_ent* e = &s->ent[s->hand];
        s->hand = s->hand + 1u == s->cap ? 0u : s->hand + 1u;
        if (!(e->idle || e->epoch < s->epoch)) continue;               /* bound in the open batch: untouchable */
        if (e->valid && e->ref) { e->ref = 0; continue; }              /* used since the hand last passed: a second chance */
        if (e->valid) vk_pset_unlink(s, e);
        e->valid = 0; e->idle = 0; e->epoch = s->epoch;
        s->recycle++;
        return e;
    }
    s->full_epoch = s->epoch + 1u;
    s->none++;
    return NULL;
}

/* The set `e` holds was just written from (ii, si) for key `k`: it is the answer for that key from now on. */
static __attribute__((noinline)) void vk_pset_publish(vk_pset_slot* s, vk_pset_ent* e, const vk_pset_key* k, u64 h,
                            const VkDescriptorImageInfo* ii, const VkDescriptorImageInfo* si)
{
    e->key = *k; e->hash = h;
    memset(e->life, 0, sizeof e->life);
    for (u32 pending = k->tex_mask; pending; pending &= pending - 1u) {
        const u32 u = (u32)__builtin_ctz(pending);
        e->life[u] = vk_pset_life(k->tex[u]);
    }
    if (s_pset_verify) {
        if (!e->chk) e->chk = (VkDescriptorImageInfo*)malloc(2u * RSX_MAX_TEXTURES * sizeof *e->chk);
        if (e->chk) { memcpy(e->chk, ii, RSX_MAX_TEXTURES * sizeof *ii); memcpy(e->chk + RSX_MAX_TEXTURES, si, RSX_MAX_TEXTURES * sizeof *si); }
    }
    e->epoch = s->epoch; e->ref = 1; e->idle = 0; e->valid = 1;
    u16* b = &s->head[(u32)h & s->hmask];
    e->next = *b; *b = (u16)((u32)(e - s->ent) + 1u);
    s->miss++;
}

/* VERIFY: the set an entry holds against what the draw would write now. 1 = the same. A difference is logged, counted, and the entry dropped. */
static __attribute__((noinline)) int vk_pset_verify_hit(vk_pset_slot* s, vk_pset_ent* e)
{
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    vk_eng_image_infos(ii, si);
    s->vcmp++;
    int same = e->chk != NULL;
    for (u32 u = 0; same && u < RSX_MAX_TEXTURES; u++)
        same = e->chk[u].imageView == ii[u].imageView && e->chk[u].imageLayout == ii[u].imageLayout &&
               e->chk[RSX_MAX_TEXTURES + u].sampler == si[u].sampler;
    if (same) return 1;
    s->vdiff++;
    { static u32 n; if (n++ < 16u)
          fprintf(stderr, "[state-verify] persistent descriptor set: the cached contents differ from what the draw writes now (slot %u)\n",
                  (u32)(s - s_pset)); }
    vk_pset_unlink(s, e);
    return 0;
}

/* The slot's batch has completed (vk_batch_completed): what it bound is idle. */
static void vk_pset_completed(void) { s_pset[s_fif_cur].epoch++; }

/* Every entry of the slot out of the table (the uniform arena they name was replaced, or the objects are all new): their sets stay allocated for reuse. */
static __attribute__((noinline)) void vk_pset_drop(vk_pset_slot* s)
{
    if (!s->ent) return;
    memset(s->head, 0, (size_t)(s->hmask + 1u) * sizeof *s->head);
    for (u32 i = 0; i < s->n_alloc; i++) { s->ent[i].valid = 0; s->ent[i].next = 0; s->ent[i].idle = 1; s->ent[i].ref = 0; }
    s->full_epoch = 0;
}
static void vk_pset_drop_slot(u32 slot) { vk_pset_drop(&s_pset[slot]); }

static void vk_pset_shutdown(void)
{
    for (u32 i = 0; i < VK_FIF_MAX; i++) {
        vk_pset_slot* s = &s_pset[i];
        if (s->pool) pvkDestroyDescriptorPool(s_vk.device, s->pool, NULL);
        for (u32 k = 0; s->ent && k < s->n_alloc; k++) free(s->ent[k].chk);
        free(s->ent); free(s->head);
        memset(s, 0, sizeof *s);
    }
}

static void vk_pset_stats(void)
{
    if (s_pset_on <= 0) return;
    for (u32 i = 0; i < VK_FIF_MAX; i++) {
        const vk_pset_slot* s = &s_pset[i];
        if (!s->hit && !s->miss) continue;
        fprintf(stderr, "[RSX vulkan]   persistent descriptor sets, slot %u: %llu hits, %llu written (%llu recycled, %llu without a free entry, %llu"
                " dropped as stale), %u of %u sets made\n", i, s->hit, s->miss, s->recycle, s->none, s->stale, s->n_alloc, s->cap);
        if (s_pset_verify)
            fprintf(stderr, "[RSX vulkan]   persistent descriptor sets VERIFY, slot %u: %llu hits compared, %llu differ\n", i, s->vcmp, s->vdiff);
    }
}
