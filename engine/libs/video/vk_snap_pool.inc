/* PS3RECOMP_VK_SNAP_POOL=1: depth-snapshot images wait here, complete and idle, for the next snapshot of the same shape.
 * Included by rsx_vulkan_backend.c after vk_destroy_image_real. */

#define VK_SNAP_POOL_MAX_PER_KEY 4u
#define VK_SNAP_POOL_MAX_TOTAL 16u
#define VK_SNAP_REPORT_INTERVAL_NS 10000000000ull
#define VK_SNAP_NO_ENTRY 0xFFFFFFFFu
#define VK_SNAP_POOLED_LEVELS 1u
#define VK_SNAP_IDLE_DROP_FRAMES 120u

enum { VK_SNAP_GATE_UNREAD = -1, VK_SNAP_GATE_OFF = 0, VK_SNAP_GATE_ON = 1 };

typedef struct {
    vk_image image;
    VkImageViewType view_type;
    u64 returned_order;
    u32 key_taken_frame;
} vk_snap_entry;

typedef struct {
    int on;
    u32 q, xn, xd;
} vk_snap_scale;

static struct {
    int gate;
    int announced;
    vk_snap_entry free_list[VK_SNAP_POOL_MAX_TOTAL];
    u32 free_count;
    u64 order_counter;
    u64 taken, hit, miss, miss_allocated, returned, destroyed_over_cap;
    u64 dropped_idle, flushed_scale_change;
    vk_snap_scale scale_seen;
    u64 next_report_ns;
} s_snap = { .gate = VK_SNAP_GATE_UNREAD };

static __attribute__((noinline)) void vk_snap_gate_resolve(void)
{
    const char* value = getenv("PS3RECOMP_VK_SNAP_POOL");
    const int requested = value && value[0] == '1';
    if (requested && s_tq.running)
        fprintf(stderr, "[snap-pool] PS3RECOMP_VK_SNAP_POOL=1 ignored: PS3RECOMP_VK_THREADED=1 records on a worker "
                        "thread, where the return-after-completion rule is not shown\n");
    s_snap.gate = (requested && !s_tq.running) ? VK_SNAP_GATE_ON : VK_SNAP_GATE_OFF;
}

static inline int vk_snap_gate_is_on(void)
{
    if (__builtin_expect(s_snap.gate == VK_SNAP_GATE_UNREAD, 0)) vk_snap_gate_resolve();
    return s_snap.gate == VK_SNAP_GATE_ON;
}

static int vk_snap_key_matches(const vk_snap_entry* entry, VkFormat fmt, u32 w, u32 h, VkImageUsageFlags usage,
                               VkImageAspectFlags aspect, VkImageViewType view_type)
{
    const vk_image* im = &entry->image;
    return im->fmt == fmt && im->w == w && im->h == h && im->usage == usage && im->aspect == aspect &&
           entry->view_type == view_type;
}

static u32 vk_snap_count_with_key(const vk_image* im, VkImageViewType view_type)
{
    u32 count = 0;
    for (u32 i = 0; i < s_snap.free_count; i++)
        if (vk_snap_key_matches(&s_snap.free_list[i], im->fmt, im->w, im->h, im->usage, im->aspect, view_type)) count++;
    return count;
}

static u32 vk_snap_count_distinct_keys(void)
{
    u32 keys = 0;
    for (u32 i = 0; i < s_snap.free_count; i++) {
        const vk_image* im = &s_snap.free_list[i].image;
        u32 first = i;
        for (u32 j = 0; j < i; j++)
            if (vk_snap_key_matches(&s_snap.free_list[j], im->fmt, im->w, im->h, im->usage, im->aspect,
                                    s_snap.free_list[i].view_type)) { first = j; break; }
        if (first == i) keys++;
    }
    return keys;
}

static u32 vk_snap_count_pending(void)
{
    u32 pending = 0;
    for (u32 i = 0; i < s_batch.n_dead_img; i++) pending += s_batch.dead_img[i].snap ? 1u : 0u;
    const u32 parked = s_fif_cur ^ 1u;
    for (u32 i = 0; i < s_fif_bs[parked].n_dead_img; i++) pending += s_fif_bs[parked].dead_img[i].snap ? 1u : 0u;
    return pending;
}

static vk_snap_scale vk_snap_scale_now(void)
{
    return (vk_snap_scale){ .on = s_res.on, .q = s_res.q, .xn = s_res.xn, .xd = s_res.xd };
}

static int vk_snap_scale_differs(const vk_snap_scale* a, const vk_snap_scale* b)
{
    return a->on != b->on || a->q != b->q || a->xn != b->xn || a->xd != b->xd;
}

static void vk_snap_print_counters(void)
{
    fprintf(stderr, "[snap-pool] taken %llu (hit %llu, miss %llu), returned %llu, destroyed over cap %llu, "
                    "free %u in %u keys, pending %u\n",
            (unsigned long long)s_snap.taken, (unsigned long long)s_snap.hit, (unsigned long long)s_snap.miss,
            (unsigned long long)s_snap.returned, (unsigned long long)s_snap.destroyed_over_cap,
            s_snap.free_count, vk_snap_count_distinct_keys(), vk_snap_count_pending());
    fprintf(stderr, "[snap-pool] misses that allocated device memory %llu (the generic image pool served the other %llu)\n",
            (unsigned long long)s_snap.miss_allocated,
            (unsigned long long)(s_snap.miss - s_snap.miss_allocated));
    fprintf(stderr, "[snap-pool] freed while idle %llu (key not taken for %u frames), freed on a render scale change %llu\n",
            (unsigned long long)s_snap.dropped_idle, VK_SNAP_IDLE_DROP_FRAMES,
            (unsigned long long)s_snap.flushed_scale_change);
}

static void vk_snap_report_if_due(void)
{
    const u64 now = ps3_ft_now();
    if (now < s_snap.next_report_ns) return;
    s_snap.next_report_ns = now + VK_SNAP_REPORT_INTERVAL_NS;
    vk_snap_print_counters();
}

static void vk_snap_announce_first_use(void)
{
    if (s_snap.announced) return;
    s_snap.announced = 1;
    s_snap.scale_seen = vk_snap_scale_now();
    s_snap.next_report_ns = ps3_ft_now() + VK_SNAP_REPORT_INTERVAL_NS;
    fprintf(stderr, "[snap-pool] PS3RECOMP_VK_SNAP_POOL=1: depth-snapshot images reused\n");
}

static u32 vk_snap_find_most_recent_with_key(VkFormat fmt, u32 w, u32 h, VkImageUsageFlags usage,
                                             VkImageAspectFlags aspect, VkImageViewType view_type)
{
    u32 found = VK_SNAP_NO_ENTRY;
    for (u32 i = 0; i < s_snap.free_count; i++) {
        if (!vk_snap_key_matches(&s_snap.free_list[i], fmt, w, h, usage, aspect, view_type)) continue;
        if (found == VK_SNAP_NO_ENTRY || s_snap.free_list[i].returned_order > s_snap.free_list[found].returned_order)
            found = i;
    }
    return found;
}

static void vk_snap_note_key_taken(VkFormat fmt, u32 w, u32 h, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                                   VkImageViewType view_type)
{
    for (u32 i = 0; i < s_snap.free_count; i++)
        if (vk_snap_key_matches(&s_snap.free_list[i], fmt, w, h, usage, aspect, view_type))
            s_snap.free_list[i].key_taken_frame = s_vk.presented;
}

static void vk_snap_remove_free_entry(u32 index)
{
    s_snap.free_count--;
    memmove(&s_snap.free_list[index], &s_snap.free_list[index + 1u],
            (s_snap.free_count - index) * sizeof s_snap.free_list[0]);
}

static u32 vk_snap_find_oldest(void)
{
    u32 oldest = 0;
    for (u32 i = 1; i < s_snap.free_count; i++)
        if (s_snap.free_list[i].returned_order < s_snap.free_list[oldest].returned_order) oldest = i;
    return oldest;
}

static int vk_snap_image_can_be_pooled(const vk_image* im)
{
    return im->w && im->img && im->view && im->mem && !im->sub && im->levels == VK_SNAP_POOLED_LEVELS;
}

static void vk_snap_destroy_as_before(vk_image* im)
{
    im->snap = 0;
    vk_destroy_image_now(im);
}

static void vk_snap_destroy_over_cap(vk_image* im)
{
    s_snap.destroyed_over_cap++;
    vk_snap_destroy_as_before(im);
}

static __attribute__((noinline)) int vk_snap_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                                                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!vk_snap_gate_is_on()) return vk_create_image(im, fmt, w, h, usage, aspect);
    vk_snap_announce_first_use();
    s_snap.taken++;
    int status = 0;
    vk_snap_note_key_taken(fmt, w, h, usage, aspect, VK_IMAGE_VIEW_TYPE_2D);
    const u32 index = vk_snap_find_most_recent_with_key(fmt, w, h, usage, aspect, VK_IMAGE_VIEW_TYPE_2D);
    if (index != VK_SNAP_NO_ENTRY) {
        *im = s_snap.free_list[index].image;
        vk_snap_remove_free_entry(index);
        s_snap.hit++;
    } else {
        const unsigned long long allocations_before = s_alloc_n;
        s_snap.miss++;
        status = vk_create_image(im, fmt, w, h, usage, aspect);
        if (s_alloc_n != allocations_before) s_snap.miss_allocated++;
    }
    if (status == 0) im->snap = 1;
    vk_snap_report_if_due();
    return status;
}

static __attribute__((noinline)) void vk_snap_release_idle(vk_image* im)
{
    if (s_snap.gate != VK_SNAP_GATE_ON || !im->snap) { vk_destroy_image_now(im); return; }
    if (!vk_snap_image_can_be_pooled(im)) { vk_snap_destroy_as_before(im); return; }
    if (vk_snap_count_with_key(im, VK_IMAGE_VIEW_TYPE_2D) >= VK_SNAP_POOL_MAX_PER_KEY) {
        vk_snap_destroy_over_cap(im);
        vk_snap_report_if_due();
        return;
    }
    if (s_snap.free_count == VK_SNAP_POOL_MAX_TOTAL) {
        const u32 oldest = vk_snap_find_oldest();
        vk_image evicted = s_snap.free_list[oldest].image;
        vk_snap_remove_free_entry(oldest);
        vk_snap_destroy_over_cap(&evicted);
    }
    vk_snap_entry* entry = &s_snap.free_list[s_snap.free_count++];
    entry->image = *im;
    entry->view_type = VK_IMAGE_VIEW_TYPE_2D;
    entry->returned_order = ++s_snap.order_counter;
    entry->key_taken_frame = s_vk.presented;
    memset(im, 0, sizeof *im);
    s_snap.returned++;
    vk_snap_report_if_due();
}

static void vk_snap_free_entry_at(u32 index)
{
    vk_image freed = s_snap.free_list[index].image;
    vk_snap_remove_free_entry(index);
    vk_destroy_image_real(&freed);
}

static u64 vk_snap_free_all_entries(void)
{
    const u64 freed = s_snap.free_count;
    while (s_snap.free_count) vk_snap_free_entry_at(s_snap.free_count - 1u);
    return freed;
}

static int vk_snap_key_is_idle(const vk_snap_entry* entry)
{
    return (u32)(s_vk.presented - entry->key_taken_frame) >= VK_SNAP_IDLE_DROP_FRAMES;
}

static u64 vk_snap_free_idle_entries(void)
{
    u64 freed = 0;
    for (u32 i = 0; i < s_snap.free_count;) {
        if (!vk_snap_key_is_idle(&s_snap.free_list[i])) { i++; continue; }
        vk_snap_free_entry_at(i);
        freed++;
    }
    return freed;
}

/* once per present: a shape nobody asked for in 120 frames, or any shape after the render scale changed, is freed */
static __attribute__((noinline)) void vk_snap_pool_frame(void)
{
    if (s_snap.gate != VK_SNAP_GATE_ON || !s_snap.announced) return;
    const vk_snap_scale scale = vk_snap_scale_now();
    const int scale_changed = vk_snap_scale_differs(&scale, &s_snap.scale_seen);
    s_snap.scale_seen = scale;
    if (!s_snap.free_count) return;
    const u64 freed_on_scale_change = scale_changed ? vk_snap_free_all_entries() : 0;
    const u64 freed_idle = vk_snap_free_idle_entries();
    s_snap.flushed_scale_change += freed_on_scale_change;
    s_snap.dropped_idle += freed_idle;
    if (freed_on_scale_change || freed_idle) vk_snap_report_if_due();
}

static __attribute__((noinline)) void vk_snap_pool_destroy(void)
{
    if (s_snap.gate != VK_SNAP_GATE_ON) return;
    for (u32 i = 0; i < s_snap.free_count; i++) vk_destroy_image_real(&s_snap.free_list[i].image);
    s_snap.free_count = 0;
    vk_snap_print_counters();
}
