/* PS1 Geometry Transformation Engine (COP2) — exact integer implementation */
#include <stdint.h>
#include "emotion.h"

/* UNR Newton-Raphson seed table shared with EE assembly fast paths (gte-rtpt.S). */
const uint8_t gte_unr_table[0x101] = {
    0xFF, 0xFD, 0xFB, 0xF9, 0xF7, 0xF5, 0xF3, 0xF1, 0xEF, 0xEE, 0xEC, 0xEA, 0xE8, 0xE6, 0xE4, 0xE3,
    0xE1, 0xDF, 0xDD, 0xDC, 0xDA, 0xD8, 0xD6, 0xD5, 0xD3, 0xD1, 0xD0, 0xCE, 0xCD, 0xCB, 0xC9, 0xC8,
    0xC6, 0xC5, 0xC3, 0xC1, 0xC0, 0xBE, 0xBD, 0xBB, 0xBA, 0xB8, 0xB7, 0xB5, 0xB4, 0xB2, 0xB1, 0xB0,
    0xAE, 0xAD, 0xAB, 0xAA, 0xA9, 0xA7, 0xA6, 0xA4, 0xA3, 0xA2, 0xA0, 0x9F, 0x9E, 0x9C, 0x9B, 0x9A,
    0x99, 0x97, 0x96, 0x95, 0x94, 0x92, 0x91, 0x90, 0x8F, 0x8D, 0x8C, 0x8B, 0x8A, 0x89, 0x87, 0x86,
    0x85, 0x84, 0x83, 0x82, 0x81, 0x7F, 0x7E, 0x7D, 0x7C, 0x7B, 0x7A, 0x79, 0x78, 0x77, 0x75, 0x74,
    0x73, 0x72, 0x71, 0x70, 0x6F, 0x6E, 0x6D, 0x6C, 0x6B, 0x6A, 0x69, 0x68, 0x67, 0x66, 0x65, 0x64,
    0x63, 0x62, 0x61, 0x60, 0x5F, 0x5E, 0x5D, 0x5D, 0x5C, 0x5B, 0x5A, 0x59, 0x58, 0x57, 0x56, 0x55,
    0x54, 0x53, 0x53, 0x52, 0x51, 0x50, 0x4F, 0x4E, 0x4D, 0x4D, 0x4C, 0x4B, 0x4A, 0x49, 0x48, 0x48,
    0x47, 0x46, 0x45, 0x44, 0x43, 0x43, 0x42, 0x41, 0x40, 0x3F, 0x3F, 0x3E, 0x3D, 0x3C, 0x3C, 0x3B,
    0x3A, 0x39, 0x39, 0x38, 0x37, 0x36, 0x36, 0x35, 0x34, 0x33, 0x33, 0x32, 0x31, 0x31, 0x30, 0x2F,
    0x2E, 0x2E, 0x2D, 0x2C, 0x2C, 0x2B, 0x2A, 0x2A, 0x29, 0x28, 0x28, 0x27, 0x26, 0x26, 0x25, 0x24,
    0x24, 0x23, 0x22, 0x22, 0x21, 0x20, 0x20, 0x1F, 0x1E, 0x1E, 0x1D, 0x1D, 0x1C, 0x1B, 0x1B, 0x1A,
    0x19, 0x19, 0x18, 0x18, 0x17, 0x16, 0x16, 0x15, 0x15, 0x14, 0x14, 0x13, 0x12, 0x12, 0x11, 0x11,
    0x10, 0x0F, 0x0F, 0x0E, 0x0E, 0x0D, 0x0D, 0x0C, 0x0C, 0x0B, 0x0A, 0x0A, 0x09, 0x09, 0x08, 0x08,
    0x07, 0x07, 0x06, 0x06, 0x05, 0x05, 0x04, 0x04, 0x03, 0x03, 0x02, 0x02, 0x01, 0x01, 0x00, 0x00,
    0x00
};

enum {
    GTE_VXY0 = 0,  GTE_VZ0  = 1,  GTE_VXY1 = 2,  GTE_VZ1  = 3,
    GTE_VXY2 = 4,  GTE_VZ2  = 5,  GTE_RGBC = 6,  GTE_OTZ  = 7,
    GTE_IR0  = 8,  GTE_IR1  = 9,  GTE_IR2  = 10, GTE_IR3  = 11,
    GTE_SXY0 = 12, GTE_SXY1 = 13, GTE_SXY2 = 14, GTE_SXYP = 15,
    GTE_SZ0  = 16, GTE_SZ1  = 17, GTE_SZ2  = 18, GTE_SZ3  = 19,
    GTE_RGB0 = 20, GTE_RGB1 = 21, GTE_RGB2 = 22, GTE_RES1 = 23,
    GTE_MAC0 = 24, GTE_MAC1 = 25, GTE_MAC2 = 26, GTE_MAC3 = 27,
    GTE_IRGB = 28, GTE_ORGB = 29, GTE_LZCS = 30, GTE_LZCR = 31,
};

enum {
    GTE_RT11RT12 = 0,  GTE_RT13RT21 = 1,  GTE_RT22RT23 = 2,  GTE_RT31RT32 = 3,
    GTE_RT33     = 4,  GTE_TRX      = 5,  GTE_TRY      = 6,  GTE_TRZ      = 7,
    GTE_L11L12   = 8,  GTE_L13L21   = 9,  GTE_L22L23   = 10, GTE_L31L32   = 11,
    GTE_L33      = 12, GTE_RBK      = 13, GTE_GBK      = 14, GTE_BBK      = 15,
    GTE_LR1LR2   = 16, GTE_LR3LG1   = 17, GTE_LG2LG3   = 18, GTE_LB1LB2   = 19,
    GTE_LB3      = 20, GTE_RFC      = 21, GTE_GFC      = 22, GTE_BFC      = 23,
    GTE_OFX      = 24, GTE_OFY      = 25, GTE_H        = 26, GTE_DQA      = 27,
    GTE_DQB      = 28, GTE_ZSF3     = 29, GTE_ZSF4     = 30, GTE_FLAG     = 31,
};

#define DR(n) (c->cp2_data[(n)])
#define CR(n) (c->cp2_ctrl[(n)])

static uint32_t gte_flags;
int gte_widescreen = 0;

void GTE_SetWidescreen(int enable)
{
    gte_widescreen = enable ? 1 : 0;
}

static inline void set_flag(unsigned bit) { gte_flags |= 1u << bit; }
static inline void commit_flags(R3000CPU *c)
{
    uint32_t f = gte_flags;
    if (f & 0x7F87E000u)
        f |= 0x80000000u;
    CR(GTE_FLAG) = f;
}

static inline int16_t lo16(uint32_t w) { return (int16_t)(w & 0xFFFFu); }
static inline int16_t hi16(uint32_t w) { return (int16_t)(w >> 16); }
static inline int64_t sext44(int64_t v) { return (v << 20) >> 20; }
static inline int64_t mul16(int16_t a, int16_t b) { return (int64_t)((int32_t)a * (int32_t)b); }
static inline int64_t shift_mac(int64_t v, int sf) { return sf ? (v >> 12) : v; }

static inline int64_t check_mac44(int64_t v, unsigned ch)
{
    if (v >  0x7FFFFFFFFFFLL) set_flag(31u - ch);
    if (v < -0x80000000000LL) set_flag(28u - ch);
    return v;
}

static inline int64_t check_mac32(int64_t v)
{
    if (v >  0x7FFFFFFFLL) set_flag(16u);
    if (v < -0x80000000LL) set_flag(15u);
    return v;
}

static inline int32_t clamp_ir(int32_t v, unsigned ch, int lm)
{
    int32_t lo = lm ? 0 : -0x8000;
    int32_t res;
#ifdef _EE
    __asm__("pmaxw %0, %1, %2\n\t"
            "pminw %0, %0, %3\n\t"
            "sll   %0, %0, 0"
            : "=&r"(res) : "r"(v), "r"(lo), "r"(0x7FFF));
#else
    res = v < lo ? lo : v > 0x7FFF ? 0x7FFF : v;
#endif
    gte_flags |= (uint32_t)(v != res) << (25u - ch);
    return res;
}

static inline int32_t clamp_ir0(int64_t v)
{
    if (v < 0)      { set_flag(12u); return 0; }
    if (v > 0x1000) { set_flag(12u); return 0x1000; }
    return (int32_t)v;
}

static inline int32_t clamp_sxy(int64_t v, unsigned bit)
{
    if (v < -0x400) { set_flag(bit); return -0x400; }
    if (v >  0x3FF) { set_flag(bit); return  0x3FF; }
    return (int32_t)v;
}

static inline uint32_t clamp_sz(int64_t v)
{
    if (v < 0)      { set_flag(18u); return 0u; }
    if (v > 0xFFFF) { set_flag(18u); return 0xFFFFu; }
    return (uint32_t)v;
}

static inline uint8_t clamp_rgb(unsigned ch, int32_t v)
{
    if (v < 0)    { set_flag(21u - ch); return 0u; }
    if (v > 0xFF) { set_flag(21u - ch); return 0xFFu; }
    return (uint8_t)v;
}

static inline void push_rgb(R3000CPU *c)
{
    DR(GTE_RGB0) = DR(GTE_RGB1);
    DR(GTE_RGB1) = DR(GTE_RGB2);
    uint8_t r = clamp_rgb(0u, (int32_t)DR(GTE_MAC1) >> 4);
    uint8_t g = clamp_rgb(1u, (int32_t)DR(GTE_MAC2) >> 4);
    uint8_t b = clamp_rgb(2u, (int32_t)DR(GTE_MAC3) >> 4);
    uint8_t code = (uint8_t)(DR(GTE_RGBC) >> 24);
    DR(GTE_RGB2) = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)code << 24);
}

static inline __attribute__((always_inline)) void write_mac_ir(
    R3000CPU *c, int64_t m1, int64_t m2, int64_t m3, int sf, int lm)
{
    check_mac44(m1, 1u);
    check_mac44(m2, 2u);
    check_mac44(m3, 3u);
    int32_t s1 = (int32_t)shift_mac(m1, sf);
    int32_t s2 = (int32_t)shift_mac(m2, sf);
    int32_t s3 = (int32_t)shift_mac(m3, sf);
    DR(GTE_MAC1) = (uint32_t)s1;
    DR(GTE_MAC2) = (uint32_t)s2;
    DR(GTE_MAC3) = (uint32_t)s3;
    DR(GTE_IR1)  = (uint32_t)clamp_ir(s1, 1u, lm);
    DR(GTE_IR2)  = (uint32_t)clamp_ir(s2, 2u, lm);
    DR(GTE_IR3)  = (uint32_t)clamp_ir(s3, 3u, lm);
}

static inline int64_t accumulate_row(int32_t tr, int64_t x, int64_t y, int64_t z, unsigned ch)
{
    int64_t base = (int64_t)tr * 4096;
    if (tr < -0x7FF00000 || tr >= 0x7FF00000) {
        int64_t s1 = check_mac44(base + x, ch);
        int64_t s2 = check_mac44(sext44(s1) + y, ch);
        check_mac44(sext44(s2) + z, ch);
    }
    return base + x + y + z;
}

static uint32_t unr_divide(uint16_t h, uint16_t sz)
{
    if ((uint32_t)h >= (uint32_t)sz * 2u) {
        set_flag(17u);
        return 0x1FFFFu;
    }
    unsigned lz = 0;
    uint16_t d = sz;
    while (lz < 16u && !(d & 0x8000u)) {
        ++lz;
        d <<= 1;
    }
    uint64_t num = (uint64_t)h << lz;
    uint32_t du = d;
    uint32_t u = (uint32_t)gte_unr_table[(du - 0x7FC0u) >> 7] + 0x101u;
    du = (0x2000080u - du * u) >> 8;
    du = (0x0000080u + du * u) >> 8;
    uint64_t q = (num * du + 0x8000u) >> 16;
    return q > 0x1FFFFu ? 0x1FFFFu : (uint32_t)q;
}

static inline void load_vec(const R3000CPU *c, int v, int16_t out[3])
{
    if (v < 3) {
        uint32_t xy = DR(GTE_VXY0 + v * 2);
        out[0] = lo16(xy);
        out[1] = hi16(xy);
        out[2] = (int16_t)DR(GTE_VZ0 + v * 2);
    } else {
        out[0] = (int16_t)DR(GTE_IR1);
        out[1] = (int16_t)DR(GTE_IR2);
        out[2] = (int16_t)DR(GTE_IR3);
    }
}

static inline __attribute__((always_inline)) void exec_mvmva(
    R3000CPU *c, int sf, int lm, int mx, int v, int cv)
{
    int16_t vec[3];
    load_vec(c, v, vec);
    int16_t vx = vec[0], vy = vec[1], vz = vec[2];

    uint32_t w0, w1, w2, w3, w4;
    if (mx < 3) {
        const uint32_t *m = c->cp2_ctrl + 8 * mx;
        w0 = m[0]; w1 = m[1]; w2 = m[2]; w3 = m[3]; w4 = m[4];
    } else {
        /* Hardware selector 3 exposes the undocumented RGBC/RT13/RT22 matrix. */
        uint32_t red  = (DR(GTE_RGBC) & 0xFFu) << 4;
        uint32_t rt13 = (uint16_t)CR(GTE_RT13RT21);
        uint32_t rt22 = (uint16_t)CR(GTE_RT22RT23);
        w0 = (red << 16) | (uint16_t)-(int32_t)red;
        w1 = (rt13 << 16) | (uint16_t)DR(GTE_IR0);
        w2 = (rt13 << 16) | rt13;
        w3 = (rt22 << 16) | rt22;
        w4 = rt22;
    }

    int64_t x1 = mul16(lo16(w0), vx), y1 = mul16(hi16(w0), vy), z1 = mul16(lo16(w1), vz);
    int64_t x2 = mul16(hi16(w1), vx), y2 = mul16(lo16(w2), vy), z2 = mul16(hi16(w2), vz);
    int64_t x3 = mul16(lo16(w3), vx), y3 = mul16(hi16(w3), vy), z3 = mul16(lo16(w4), vz);

    if (cv == 2) {
        /* Hardware cv=2 bug: MAC holds terms 2+3; FC + term 1 only affects flags. */
        int64_t m1 = y1 + z1, m2 = y2 + z2, m3 = y3 + z3;
        check_mac44(m1, 1u);
        check_mac44(m2, 2u);
        check_mac44(m3, 3u);
        DR(GTE_MAC1) = (uint32_t)(int32_t)shift_mac(m1, sf);
        DR(GTE_MAC2) = (uint32_t)(int32_t)shift_mac(m2, sf);
        DR(GTE_MAC3) = (uint32_t)(int32_t)shift_mac(m3, sf);

        int64_t b1 = (int64_t)(int32_t)CR(GTE_RFC) * 4096 + x1;
        int64_t b2 = (int64_t)(int32_t)CR(GTE_GFC) * 4096 + x2;
        int64_t b3 = (int64_t)(int32_t)CR(GTE_BFC) * 4096 + x3;
        check_mac44(b1, 1u);
        check_mac44(b2, 2u);
        check_mac44(b3, 3u);
        (void)clamp_ir((int32_t)shift_mac(b1, sf), 1u, 0);
        (void)clamp_ir((int32_t)shift_mac(b2, sf), 2u, 0);
        (void)clamp_ir((int32_t)shift_mac(b3, sf), 3u, 0);

        DR(GTE_IR1) = (uint32_t)clamp_ir((int32_t)DR(GTE_MAC1), 1u, lm);
        DR(GTE_IR2) = (uint32_t)clamp_ir((int32_t)DR(GTE_MAC2), 2u, lm);
        DR(GTE_IR3) = (uint32_t)clamp_ir((int32_t)DR(GTE_MAC3), 3u, lm);
        return;
    }

    int32_t tx = 0, ty = 0, tz = 0;
    if (cv < 3) {
        const uint32_t *tr = c->cp2_ctrl + GTE_TRX + 8 * cv;
        tx = (int32_t)tr[0];
        ty = (int32_t)tr[1];
        tz = (int32_t)tr[2];
    }
    int64_t m1 = accumulate_row(tx, x1, y1, z1, 1u);
    int64_t m2 = accumulate_row(ty, x2, y2, z2, 2u);
    int64_t m3 = accumulate_row(tz, x3, y3, z3, 3u);
    write_mac_ir(c, m1, m2, m3, sf, lm);
}

static __attribute__((noinline)) void light_normal(R3000CPU *c, int sf, int lm, int v)
{
    exec_mvmva(c, sf, lm, 1, v, 3);
}

static __attribute__((noinline)) void color_ir(R3000CPU *c, int sf, int lm)
{
    exec_mvmva(c, sf, lm, 2, 3, 1);
}

static inline __attribute__((always_inline)) void depth_cue_acc(
    R3000CPU *c, int64_t a1, int64_t a2, int64_t a3, int sf, int lm)
{
    int64_t d1 = ((int64_t)(int32_t)CR(GTE_RFC) << 12) - a1;
    int64_t d2 = ((int64_t)(int32_t)CR(GTE_GFC) << 12) - a2;
    int64_t d3 = ((int64_t)(int32_t)CR(GTE_BFC) << 12) - a3;
    check_mac44(d1, 1u);
    check_mac44(d2, 2u);
    check_mac44(d3, 3u);

    int32_t t1 = clamp_ir((int32_t)shift_mac(d1, sf), 1u, 0);
    int32_t t2 = clamp_ir((int32_t)shift_mac(d2, sf), 2u, 0);
    int32_t t3 = clamp_ir((int32_t)shift_mac(d3, sf), 3u, 0);

    int32_t ir0 = (int16_t)DR(GTE_IR0);
    write_mac_ir(c, (int64_t)(t1 * ir0) + a1,
                    (int64_t)(t2 * ir0) + a2,
                    (int64_t)(t3 * ir0) + a3, sf, lm);
}

static void project_vertex(R3000CPU *c, int v, int sf, int lm, int sz_reg, int sxy_reg)
{
    uint32_t xy = DR(GTE_VXY0 + v * 2);
    int16_t vx = lo16(xy), vy = hi16(xy), vz = lo16(DR(GTE_VZ0 + v * 2));

    int64_t m1 = accumulate_row((int32_t)CR(GTE_TRX),
        mul16(lo16(CR(GTE_RT11RT12)), vx), mul16(hi16(CR(GTE_RT11RT12)), vy),
        mul16(lo16(CR(GTE_RT13RT21)), vz), 1u);
    int64_t m2 = accumulate_row((int32_t)CR(GTE_TRY),
        mul16(hi16(CR(GTE_RT13RT21)), vx), mul16(lo16(CR(GTE_RT22RT23)), vy),
        mul16(hi16(CR(GTE_RT22RT23)), vz), 2u);
    int64_t m3 = accumulate_row((int32_t)CR(GTE_TRZ),
        mul16(lo16(CR(GTE_RT31RT32)), vx), mul16(hi16(CR(GTE_RT31RT32)), vy),
        mul16(lo16(CR(GTE_RT33)),     vz), 3u);

    int32_t mac1 = (int32_t)shift_mac(m1, sf);
    int32_t mac2 = (int32_t)shift_mac(m2, sf);
    int32_t ir1  = clamp_ir(mac1, 1u, lm);
    int32_t ir2  = clamp_ir(mac2, 2u, lm);

    int64_t z_flag = m3 >> 12;
    if (z_flag < -0x8000 || z_flag > 0x7FFF)
        set_flag(22u);
    uint32_t sz = clamp_sz(sext44(m3) >> 12);
    DR(sz_reg) = sz;

    uint32_t q = unr_divide((uint16_t)CR(GTE_H), (uint16_t)sz);
    int64_t sx_term = (int64_t)(int32_t)q * (int16_t)ir1;
    if (__builtin_expect(gte_widescreen, 0))
        sx_term = (sx_term * 3) >> 2;
    int64_t sx_mac = sx_term + (int32_t)CR(GTE_OFX);
    int64_t sy_mac = (int64_t)(int32_t)q * (int16_t)ir2 + (int32_t)CR(GTE_OFY);
    check_mac32(sx_mac);
    check_mac32(sy_mac);

    int32_t sx = clamp_sxy(sx_mac >> 16, 14u);
    int32_t sy = clamp_sxy(sy_mac >> 16, 13u);
    DR(sxy_reg) = (uint32_t)(uint16_t)sx | ((uint32_t)(uint16_t)sy << 16);

    if (sz_reg == GTE_SZ3) {
        int32_t mac3 = (int32_t)shift_mac(m3, sf);
        int32_t lo = lm ? 0 : -0x8000;
        DR(GTE_MAC1) = (uint32_t)mac1;
        DR(GTE_MAC2) = (uint32_t)mac2;
        DR(GTE_MAC3) = (uint32_t)mac3;
        DR(GTE_IR1)  = (uint32_t)ir1;
        DR(GTE_IR2)  = (uint32_t)ir2;
        DR(GTE_IR3)  = (uint32_t)(mac3 < lo ? lo : mac3 > 0x7FFF ? 0x7FFF : mac3);

        int64_t dq = (int64_t)(int16_t)CR(GTE_DQA) * (int32_t)q + (int32_t)CR(GTE_DQB);
        check_mac32(dq);
        DR(GTE_MAC0) = (uint32_t)(int32_t)dq;
        DR(GTE_IR0)  = (uint32_t)clamp_ir0(dq >> 12);
    }
}

static void cmd_rtps(R3000CPU *c, int sf, int lm)
{
    DR(GTE_SZ0)  = DR(GTE_SZ1);
    DR(GTE_SZ1)  = DR(GTE_SZ2);
    DR(GTE_SZ2)  = DR(GTE_SZ3);
    DR(GTE_SXY0) = DR(GTE_SXY1);
    DR(GTE_SXY1) = DR(GTE_SXY2);
    project_vertex(c, 0, sf, lm, GTE_SZ3, GTE_SXY2);
}

static void cmd_rtpt(R3000CPU *c, int sf, int lm)
{
    DR(GTE_SZ0) = DR(GTE_SZ3);
    for (int v = 0; v < 3; ++v)
        project_vertex(c, v, sf, lm, GTE_SZ1 + v, GTE_SXY0 + v);
}

static void cmd_nclip(R3000CPU *c)
{
    int16_t x0 = lo16(DR(GTE_SXY0)), y0 = hi16(DR(GTE_SXY0));
    int16_t x1 = lo16(DR(GTE_SXY1)), y1 = hi16(DR(GTE_SXY1));
    int16_t x2 = lo16(DR(GTE_SXY2)), y2 = hi16(DR(GTE_SXY2));
    int64_t area = (int64_t)x0 * (y1 - y2) +
                   (int64_t)x1 * (y2 - y0) +
                   (int64_t)x2 * (y0 - y1);
    check_mac32(area);
    DR(GTE_MAC0) = (uint32_t)(int32_t)area;
}

static void cmd_avsz3(R3000CPU *c)
{
    int64_t v = (int64_t)(int16_t)CR(GTE_ZSF3) * ((int64_t)DR(GTE_SZ1) + DR(GTE_SZ2) + DR(GTE_SZ3));
    check_mac32(v);
    DR(GTE_MAC0) = (uint32_t)(int32_t)v;
    DR(GTE_OTZ)  = clamp_sz(v >> 12);
}

static void cmd_avsz4(R3000CPU *c)
{
    int64_t v = (int64_t)(int16_t)CR(GTE_ZSF4) *
                ((int64_t)DR(GTE_SZ0) + DR(GTE_SZ1) + DR(GTE_SZ2) + DR(GTE_SZ3));
    check_mac32(v);
    DR(GTE_MAC0) = (uint32_t)(int32_t)v;
    DR(GTE_OTZ)  = clamp_sz(v >> 12);
}

static void cmd_op(R3000CPU *c, int sf, int lm)
{
    int16_t d1 = lo16(CR(GTE_RT11RT12));
    int16_t d2 = lo16(CR(GTE_RT22RT23));
    int16_t d3 = lo16(CR(GTE_RT33));
    int16_t i1 = (int16_t)DR(GTE_IR1);
    int16_t i2 = (int16_t)DR(GTE_IR2);
    int16_t i3 = (int16_t)DR(GTE_IR3);
    write_mac_ir(c, mul16(i3, d2) - mul16(i2, d3),
                    mul16(i1, d3) - mul16(i3, d1),
                    mul16(i2, d1) - mul16(i1, d2), sf, lm);
}

static void cmd_sqr(R3000CPU *c, int sf, int lm)
{
    int16_t i1 = (int16_t)DR(GTE_IR1);
    int16_t i2 = (int16_t)DR(GTE_IR2);
    int16_t i3 = (int16_t)DR(GTE_IR3);
    write_mac_ir(c, mul16(i1, i1), mul16(i2, i2), mul16(i3, i3), sf, lm);
}

static inline void mul_rgbc_ir(const R3000CPU *c, int64_t out[3])
{
    uint32_t rgbc = DR(GTE_RGBC);
    out[0] = ((int64_t)(rgbc & 0xFFu)         * (int16_t)DR(GTE_IR1)) << 4;
    out[1] = ((int64_t)((rgbc >> 8) & 0xFFu)  * (int16_t)DR(GTE_IR2)) << 4;
    out[2] = ((int64_t)((rgbc >> 16) & 0xFFu) * (int16_t)DR(GTE_IR3)) << 4;
}

static void ncs_vertex(R3000CPU *c, int v, int sf, int lm)
{
    light_normal(c, sf, lm, v);
    color_ir(c, sf, lm);
    push_rgb(c);
}

static void nccs_vertex(R3000CPU *c, int v, int sf, int lm)
{
    light_normal(c, sf, lm, v);
    color_ir(c, sf, lm);
    int64_t m[3];
    mul_rgbc_ir(c, m);
    write_mac_ir(c, m[0], m[1], m[2], sf, lm);
    push_rgb(c);
}

static void ncds_vertex(R3000CPU *c, int v, int sf, int lm)
{
    light_normal(c, sf, lm, v);
    color_ir(c, sf, lm);
    int64_t m[3];
    mul_rgbc_ir(c, m);
    depth_cue_acc(c, m[0], m[1], m[2], sf, lm);
    push_rgb(c);
}

static void cmd_cc(R3000CPU *c, int sf, int lm)
{
    color_ir(c, sf, lm);
    int64_t m[3];
    mul_rgbc_ir(c, m);
    write_mac_ir(c, m[0], m[1], m[2], sf, lm);
    push_rgb(c);
}

static void cmd_cdp(R3000CPU *c, int sf, int lm)
{
    color_ir(c, sf, lm);
    int64_t m[3];
    mul_rgbc_ir(c, m);
    depth_cue_acc(c, m[0], m[1], m[2], sf, lm);
    push_rgb(c);
}

static void depth_cue_rgb_word(R3000CPU *c, uint32_t rgb, int sf, int lm)
{
    int64_t m1 = (int64_t)(rgb & 0xFFu) << 16;
    int64_t m2 = (int64_t)((rgb >> 8) & 0xFFu) << 16;
    int64_t m3 = (int64_t)((rgb >> 16) & 0xFFu) << 16;
    check_mac44(m1, 1u);
    check_mac44(m2, 2u);
    check_mac44(m3, 3u);
    depth_cue_acc(c, m1, m2, m3, sf, lm);
    push_rgb(c);
}

static void cmd_dpcs(R3000CPU *c, int sf, int lm)
{
    depth_cue_rgb_word(c, DR(GTE_RGBC), sf, lm);
}

static void cmd_dpct(R3000CPU *c, int sf, int lm)
{
    for (int i = 0; i < 3; ++i)
        depth_cue_rgb_word(c, DR(GTE_RGB0), sf, lm);
}

static void cmd_intpl(R3000CPU *c, int sf, int lm)
{
    int64_t m1 = (int64_t)(int16_t)DR(GTE_IR1) << 12;
    int64_t m2 = (int64_t)(int16_t)DR(GTE_IR2) << 12;
    int64_t m3 = (int64_t)(int16_t)DR(GTE_IR3) << 12;
    depth_cue_acc(c, m1, m2, m3, sf, lm);
    push_rgb(c);
}

static void cmd_dcpl(R3000CPU *c, int sf, int lm)
{
    int64_t m[3];
    mul_rgbc_ir(c, m);
    depth_cue_acc(c, m[0], m[1], m[2], sf, lm);
    push_rgb(c);
}

static void cmd_gpf(R3000CPU *c, int sf, int lm)
{
    int16_t ir0 = (int16_t)DR(GTE_IR0);
    write_mac_ir(c, mul16((int16_t)DR(GTE_IR1), ir0),
                    mul16((int16_t)DR(GTE_IR2), ir0),
                    mul16((int16_t)DR(GTE_IR3), ir0), sf, lm);
    push_rgb(c);
}

static void cmd_gpl(R3000CPU *c, int sf, int lm)
{
    int16_t ir0 = (int16_t)DR(GTE_IR0);
    int64_t b1 = (int64_t)(int32_t)DR(GTE_MAC1);
    int64_t b2 = (int64_t)(int32_t)DR(GTE_MAC2);
    int64_t b3 = (int64_t)(int32_t)DR(GTE_MAC3);
    if (sf) {
        b1 <<= 12;
        b2 <<= 12;
        b3 <<= 12;
    }
    write_mac_ir(c, mul16((int16_t)DR(GTE_IR1), ir0) + b1,
                    mul16((int16_t)DR(GTE_IR2), ir0) + b2,
                    mul16((int16_t)DR(GTE_IR3), ir0) + b3, sf, lm);
    push_rgb(c);
}

/* ---- COP2 Data / Control register access ---- */

static uint32_t count_leading_sign_bits(uint32_t val)
{
    uint32_t x = ((int32_t)val < 0) ? ~val : val;
    return x ? (uint32_t)__builtin_clz(x) : 32u;
}

uint32_t GTE_ReadData(R3000CPU *c, int reg)
{
    reg &= 31;
    if (reg == GTE_SXYP)
        return DR(GTE_SXY2);
    if (reg == GTE_IRGB || reg == GTE_ORGB) {
        int32_t r = (int32_t)DR(GTE_IR1) >> 7;
        int32_t g = (int32_t)DR(GTE_IR2) >> 7;
        int32_t b = (int32_t)DR(GTE_IR3) >> 7;
        r = r < 0 ? 0 : r > 0x1F ? 0x1F : r;
        g = g < 0 ? 0 : g > 0x1F ? 0x1F : g;
        b = b < 0 ? 0 : b > 0x1F ? 0x1F : b;
        return (uint32_t)r | ((uint32_t)g << 5) | ((uint32_t)b << 10);
    }
    return DR(reg);
}

void GTE_WriteData(R3000CPU *c, int reg, uint32_t val)
{
    reg &= 31;
    switch (reg) {
    case GTE_VZ0: case GTE_VZ1: case GTE_VZ2:
    case GTE_IR0: case GTE_IR1: case GTE_IR2: case GTE_IR3:
        DR(reg) = (uint32_t)(int32_t)(int16_t)(val & 0xFFFFu);
        break;
    case GTE_OTZ: case GTE_SZ0: case GTE_SZ1: case GTE_SZ2: case GTE_SZ3:
        DR(reg) = val & 0xFFFFu;
        break;
    case GTE_SXYP:
        DR(GTE_SXY0) = DR(GTE_SXY1);
        DR(GTE_SXY1) = DR(GTE_SXY2);
        DR(GTE_SXY2) = val;
        DR(GTE_SXYP) = val;
        break;
    case GTE_IRGB:
        DR(GTE_IR1) = (uint32_t)(int32_t)(int16_t)(((val >>  0) & 0x1Fu) << 7);
        DR(GTE_IR2) = (uint32_t)(int32_t)(int16_t)(((val >>  5) & 0x1Fu) << 7);
        DR(GTE_IR3) = (uint32_t)(int32_t)(int16_t)(((val >> 10) & 0x1Fu) << 7);
        break;
    case GTE_ORGB:
    case GTE_LZCR:
        break;
    case GTE_LZCS:
        DR(GTE_LZCS) = val;
        DR(GTE_LZCR) = count_leading_sign_bits(val);
        break;
    default:
        DR(reg) = val;
        break;
    }
}

uint32_t GTE_ReadCtrl(R3000CPU *c, int reg)
{
    return CR(reg & 31);
}

void GTE_WriteCtrl(R3000CPU *c, int reg, uint32_t val)
{
    reg &= 31;
    switch (reg) {
    case GTE_RT33: case GTE_L33:  case GTE_LB3:
    case GTE_H:    case GTE_DQA:  case GTE_ZSF3: case GTE_ZSF4:
        CR(reg) = (uint32_t)(int32_t)(int16_t)(val & 0xFFFFu);
        break;
    case GTE_FLAG: {
        uint32_t f = val & 0x7FFFF000u;
        if (f & 0x7F87E000u)
            f |= 0x80000000u;
        CR(GTE_FLAG) = f;
        break;
    }
    default:
        CR(reg) = val;
        break;
    }
}

/* ---- Generic COP2 dispatcher and JIT direct-call entrypoints ---- */

static __attribute__((noinline)) void cmd_mvmva(R3000CPU *c, int sf, int lm, int mx, int v, int cv);

void GTE_Execute(uint32_t opcode, R3000CPU *c)
{
    int sf = (int)((opcode >> 19) & 1u);
    int lm = (int)((opcode >> 10) & 1u);
    gte_flags = 0;

    switch (opcode & 0x3Fu) {
    case 0x01: cmd_rtps(c, sf, lm); break;
    case 0x06: cmd_nclip(c); break;
    case 0x0C: cmd_op(c, sf, lm); break;
    case 0x10: cmd_dpcs(c, sf, lm); break;
    case 0x11: cmd_intpl(c, sf, lm); break;
    case 0x12: cmd_mvmva(c, sf, lm, (int)((opcode >> 17) & 3u),
                          (int)((opcode >> 15) & 3u), (int)((opcode >> 13) & 3u)); break;
    case 0x13: ncds_vertex(c, 0, sf, lm); break;
    case 0x14: cmd_cdp(c, sf, lm); break;
    case 0x16: ncds_vertex(c, 0, sf, lm); ncds_vertex(c, 1, sf, lm); ncds_vertex(c, 2, sf, lm); break;
    case 0x1B: nccs_vertex(c, 0, sf, lm); break;
    case 0x1C: cmd_cc(c, sf, lm); break;
    case 0x1E: ncs_vertex(c, 0, sf, lm); break;
    case 0x20: ncs_vertex(c, 0, sf, lm); ncs_vertex(c, 1, sf, lm); ncs_vertex(c, 2, sf, lm); break;
    case 0x28: cmd_sqr(c, sf, lm); break;
    case 0x29: cmd_dcpl(c, sf, lm); break;
    case 0x2A: cmd_dpct(c, sf, lm); break;
    case 0x2D: cmd_avsz3(c); break;
    case 0x2E: cmd_avsz4(c); break;
    case 0x30: cmd_rtpt(c, sf, lm); break;
    case 0x3D: cmd_gpf(c, sf, lm); break;
    case 0x3E: cmd_gpl(c, sf, lm); break;
    case 0x3F: nccs_vertex(c, 0, sf, lm); nccs_vertex(c, 1, sf, lm); nccs_vertex(c, 2, sf, lm); break;
    default: break;
    }
    commit_flags(c);
}

#define GTE_WRAP_SL(NAME, BODY) \
    void NAME(R3000CPU *c, int sf, int lm) { gte_flags = 0; BODY; commit_flags(c); }
#define GTE_WRAP_0(NAME, BODY) \
    void NAME(R3000CPU *c) { gte_flags = 0; BODY; commit_flags(c); }

GTE_WRAP_SL(GTE_Inline_RTPS,  cmd_rtps(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_RTPT,  cmd_rtpt(c, sf, lm))
GTE_WRAP_0 (GTE_Inline_NCLIP, cmd_nclip(c))
GTE_WRAP_SL(GTE_Inline_OP,    cmd_op(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_DPCS,  cmd_dpcs(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_INTPL, cmd_intpl(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_NCDS,  ncds_vertex(c, 0, sf, lm))
GTE_WRAP_SL(GTE_Inline_CDP,   cmd_cdp(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_NCDT,  do { ncds_vertex(c, 0, sf, lm); ncds_vertex(c, 1, sf, lm); ncds_vertex(c, 2, sf, lm); } while (0))
GTE_WRAP_SL(GTE_Inline_NCCS,  nccs_vertex(c, 0, sf, lm))
GTE_WRAP_SL(GTE_Inline_CC,    cmd_cc(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_NCS,   ncs_vertex(c, 0, sf, lm))
GTE_WRAP_SL(GTE_Inline_NCT,   do { ncs_vertex(c, 0, sf, lm); ncs_vertex(c, 1, sf, lm); ncs_vertex(c, 2, sf, lm); } while (0))
GTE_WRAP_SL(GTE_Inline_SQR,   cmd_sqr(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_DCPL,  cmd_dcpl(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_DPCT,  cmd_dpct(c, sf, lm))
GTE_WRAP_0 (GTE_Inline_AVSZ3, cmd_avsz3(c))
GTE_WRAP_0 (GTE_Inline_AVSZ4, cmd_avsz4(c))
GTE_WRAP_SL(GTE_Inline_GPF,   cmd_gpf(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_GPL,   cmd_gpl(c, sf, lm))
GTE_WRAP_SL(GTE_Inline_NCCT,  do { nccs_vertex(c, 0, sf, lm); nccs_vertex(c, 1, sf, lm); nccs_vertex(c, 2, sf, lm); } while (0))

static __attribute__((noinline)) void cmd_mvmva(R3000CPU *c, int sf, int lm, int mx, int v, int cv)
{
    exec_mvmva(c, sf, lm, mx, v, cv);
}

void GTE_Inline_MVMVA(R3000CPU *c, uint32_t packed)
{
    gte_flags = 0;
    cmd_mvmva(c, (int)(packed & 1u), (int)((packed >> 1) & 1u),
              (int)((packed >> 2) & 3u), (int)((packed >> 4) & 3u),
              (int)((packed >> 6) & 3u));
    commit_flags(c);
}
