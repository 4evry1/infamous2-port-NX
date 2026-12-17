/* Eight c-bit values occupy c whole bytes. Each lane needs at most
 * three bytes of that stream. The kernel's BS guard covers a full load. */
static int g_index_unpack;
static _Alignas(16) uint8_t idx_list_ctl[256][16], idx_pair_ctl[16][16];
typedef struct {
    uint8_t select[2][16];
    int32_t shift[2][4];
} IndexBits;
static _Alignas(16) IndexBits idx_bits[16];

static void edge_index_controls(void)
{
    for (unsigned m = 0; m < 256; m++) {
        unsigned ones = 0, zeros = 8;
        for (unsigned j = 0; j < 8; j++) {
            unsigned k = (m & (128u >> j)) ? ones++ : zeros++;
            idx_list_ctl[m][2*j] = 2*k;
            idx_list_ctl[m][2*j+1] = 2*k+1;
        }
    }
    for (unsigned m = 0; m < 16; m++) {
        for (unsigned j = 0; j < 8; j++) {
            unsigned k = k_idx_pair[m][j];
            idx_pair_ctl[m][2*j] = 2*k;
            idx_pair_ctl[m][2*j+1] = 2*k+1;
        }
    }
    for (unsigned c = 1; c < 16; c++) {
        for (unsigned j = 0; j < 8; j++) {
            unsigned b = (j*c)/8;
            uint8_t *p = idx_bits[c].select[j/4] + 4*(j%4);
            p[0] = b+2; p[1] = b+1; p[2] = b; p[3] = 0xff;
            idx_bits[c].shift[j/4][j%4] = 24 - c - ((j*c)&7);
        }
    }
}

static inline void edge_unpack_indices(uint16_t *out, const uint8_t *src, unsigned c, unsigned nv)
{
    const IndexBits *ctl = &idx_bits[c];
    const uint16_t mask = (1u << c) - 1;
#if defined(__aarch64__)
    const uint8x16_t s0 = vld1q_u8(ctl->select[0]), s1 = vld1q_u8(ctl->select[1]);
    const int32x4_t h0 = vnegq_s32(vld1q_s32(ctl->shift[0])), h1 = vnegq_s32(vld1q_s32(ctl->shift[1]));
#endif
    for (unsigned i = 0; i < nv; i += 8, src += c) {
#if defined(__aarch64__)
        uint8x16_t v = vld1q_u8(src);
        uint32x4_t a = vshlq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(v, s0)), h0);
        uint32x4_t b = vshlq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(v, s1)), h1);
        uint16x8_t pair = vuzp1q_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b));
        vst1q_u16(out+i, vandq_u16(pair, vdupq_n_u16(mask)));
#else
        for (unsigned j = 0; j < 8; j++) {
            const uint8_t *p = ctl->select[j/4] + 4*(j%4);
            uint32_t v = (src[p[2]] << 16) | (src[p[1]] << 8) | src[p[0]];
            out[i+j] = (v >> ctl->shift[j/4][j%4]) & mask;
        }
#endif
    }
}

static inline void edge_join_indices(uint16_t *out, const uint16_t *a, const uint16_t *b, const uint8_t *ctl)
{
#if defined(__aarch64__)
    uint8x16x2_t t;
    t.val[0] = vld1q_u8((const uint8_t *)a);
    t.val[1] = vld1q_u8((const uint8_t *)b);
    vst1q_u8((uint8_t *)out, vqtbl2q_u8(t, vld1q_u8(ctl)));
#else
    uint8_t tmp[16];
    for (unsigned j = 0; j < 16; j++) {
        unsigned k = ctl[j];
        tmp[j] = ((const uint8_t *)(k < 16 ? a : b))[k & 15];
    }
    memcpy(out, tmp, sizeof tmp);
#endif
}
