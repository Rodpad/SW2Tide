// Row kernels for gfx.c: the same sums as blend() and lerpPx(), eight pixels at a time.
// At 4K the one-pixel versions were a large part of a frame. Every pixel written is opaque.
#pragma once
#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint32_t pxBlend1(uint32_t d, uint32_t s, uint32_t a)  // (s*a + d*(255-a)) >> 8, a 1..254
{
    uint32_t rb = ((s & 0x00ff00ffu) * a + (d & 0x00ff00ffu) * (255 - a)) >> 8;
    uint32_t g = ((s & 0x0000ff00u) * a + (d & 0x0000ff00u) * (255 - a)) >> 8;
    return 0xff000000u | (rb & 0x00ff00ffu) | (g & 0x0000ff00u);
}

// row = row mixed with one colour.
static inline void pxBlendColor(uint32_t *row, int n, uint32_t color, int a)
{
    if (a <= 0) return;
    int i = 0;
    if (a >= 255) {
        uint32x4_t c = vdupq_n_u32(color);
        for (; i + 4 <= n; i += 4) vst1q_u32(row + i, c);
        for (; i < n; i++) row[i] = color;
        return;
    }
    const uint8x16_t src = vreinterpretq_u8_u32(vdupq_n_u32(color)), op = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
    const uint16x8_t add = vmull_u8(vget_low_u8(src), vdup_n_u8((uint8_t)a));
    const uint8x16_t k = vdupq_n_u8((uint8_t)(255 - a));
    for (; i + 4 <= n; i += 4) {
        uint8x16_t d = vreinterpretq_u8_u32(vld1q_u32(row + i));
        uint8x8_t lo = vshrn_n_u16(vmlal_u8(add, vget_low_u8(d), vget_low_u8(k)), 8);
        uint8x16_t r = vshrn_high_n_u16(lo, vmlal_high_u8(add, d, k), 8);
        vst1q_u32(row + i, vreinterpretq_u32_u8(vorrq_u8(r, op)));
    }
    for (; i < n; i++) row[i] = pxBlend1(row[i], color, (uint32_t)a);
}

// row = row mixed with another row.
static inline void pxBlendRow(uint32_t *row, const uint32_t *src, int n, int a)
{
    if (a <= 0) return;
    if (a >= 255) {
        memcpy(row, src, (size_t)n * 4);
        return;
    }
    int i = 0;
    const uint8x16_t ka = vdupq_n_u8((uint8_t)a), k = vdupq_n_u8((uint8_t)(255 - a));
    const uint8x16_t op = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
    for (; i + 4 <= n; i += 4) {
        uint8x16_t d = vreinterpretq_u8_u32(vld1q_u32(row + i)), s = vreinterpretq_u8_u32(vld1q_u32(src + i));
        uint8x8_t lo = vshrn_n_u16(vmlal_u8(vmull_u8(vget_low_u8(s), vget_low_u8(ka)), vget_low_u8(d), vget_low_u8(k)), 8);
        uint8x16_t r = vshrn_high_n_u16(lo, vmlal_high_u8(vmull_high_u8(s, ka), d, k), 8);
        vst1q_u32(row + i, vreinterpretq_u32_u8(vorrq_u8(r, op)));
    }
    for (; i < n; i++) row[i] = pxBlend1(row[i], src[i], (uint32_t)a);
}

// One row of a glyph: colour through an 8-bit mask.
static inline void pxMask(uint32_t *row, const uint8_t *m, int n, uint32_t color)
{
    int i = 0;
    const uint8x8x4_t c = {{vdup_n_u8(color & 255), vdup_n_u8((color >> 8) & 255), vdup_n_u8((color >> 16) & 255), vdup_n_u8(255)}};
    for (; i + 8 <= n; i += 8) {
        uint8x8_t a = vld1_u8(m + i);
        uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(a), 0);
        if (!bits) continue;
        if (bits == ~0ull) {
            uint32x4_t v = vdupq_n_u32(color);
            vst1q_u32(row + i, v), vst1q_u32(row + i + 4, v);
            continue;
        }
        uint8x8x4_t d = vld4_u8((const uint8_t *)(row + i));
        uint8x8_t k = vmvn_u8(a), full = vceq_u8(a, vdup_n_u8(255)), none = vceq_u8(a, vdup_n_u8(0));
        for (int ch = 0; ch < 3; ch++) {
            uint8x8_t r = vshrn_n_u16(vmlal_u8(vmull_u8(c.val[ch], a), d.val[ch], k), 8);
            d.val[ch] = vbsl_u8(full, c.val[ch], vbsl_u8(none, d.val[ch], r));
        }
        d.val[3] = vbsl_u8(none, d.val[3], vdup_n_u8(255));
        vst4_u8((uint8_t *)(row + i), d);
    }
    for (; i < n; i++)
        if (m[i]) row[i] = m[i] == 255 ? color : pxBlend1(row[i], color, m[i]);
}

// dst = under mixed towards over by f/256 (f 0..256), as lerpPx; under may be dst.
static inline void pxLerpRow(uint32_t *dst, const uint32_t *under, const uint32_t *over, int n, int f)
{
    int i = 0;
    const uint8x16_t op = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
    const uint16_t kf = (uint16_t)f, ku = (uint16_t)(256 - f);
    for (; i + 4 <= n; i += 4) {
        uint8x16_t u = vreinterpretq_u8_u32(vld1q_u32(under + i)), o = vreinterpretq_u8_u32(vld1q_u32(over + i));
        uint16x8_t lo = vmlaq_n_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(u)), ku), vmovl_u8(vget_low_u8(o)), kf);
        uint16x8_t hi = vmlaq_n_u16(vmulq_n_u16(vmovl_high_u8(u), ku), vmovl_high_u8(o), kf);
        vst1q_u32(dst + i, vreinterpretq_u32_u8(vorrq_u8(vshrn_high_n_u16(vshrn_n_u16(lo, 8), hi, 8), op)));
    }
    for (; i < n; i++) {
        uint32_t a = under[i], b = over[i], F = (uint32_t)f;
        uint32_t rb = (((a & 0x00ff00ffu) * (256 - F) + (b & 0x00ff00ffu) * F) >> 8) & 0x00ff00ffu;
        uint32_t g = (((a & 0x0000ff00u) * (256 - F) + (b & 0x0000ff00u) * F) >> 8) & 0x0000ff00u;
        dst[i] = 0xff000000u | rb | g;
    }
}

// dst[i] = src[map[i]]
static inline void pxGather(uint32_t *dst, const uint32_t *src, const int *map, int n)
{
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t a = src[map[i]], b = src[map[i + 1]], c = src[map[i + 2]], d = src[map[i + 3]];
        dst[i] = a, dst[i + 1] = b, dst[i + 2] = c, dst[i + 3] = d;
    }
    for (; i < n; i++) dst[i] = src[map[i]];
}

// dst = a colour mixed towards over by f/256.
static inline void pxLerpFrom(uint32_t *dst, uint32_t under, const uint32_t *over, int n, int f)
{
    int i = 0;
    const uint8x16_t op = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
    const uint16x8_t u = vmulq_n_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(under))), (uint16_t)(256 - f));
    const uint16_t kf = (uint16_t)f;
    for (; i + 4 <= n; i += 4) {
        uint8x16_t o = vreinterpretq_u8_u32(vld1q_u32(over + i));
        uint16x8_t lo = vmlaq_n_u16(u, vmovl_u8(vget_low_u8(o)), kf), hi = vmlaq_n_u16(u, vmovl_high_u8(o), kf);
        vst1q_u32(dst + i, vreinterpretq_u32_u8(vorrq_u8(vshrn_high_n_u16(vshrn_n_u16(lo, 8), hi, 8), op)));
    }
    for (; i < n; i++) {
        uint32_t a = under;
        pxLerpRow(dst + i, &a, over + i, 1, f);
    }
}

static inline int pxAll(const uint32_t *row, int n, uint32_t color)
{
    int i = 0;
    const uint32x4_t c = vdupq_n_u32(color);
    for (; i + 16 <= n; i += 16) {
        uint32x4_t d = vorrq_u32(vorrq_u32(veorq_u32(vld1q_u32(row + i), c), veorq_u32(vld1q_u32(row + i + 4), c)),
                                 vorrq_u32(veorq_u32(vld1q_u32(row + i + 8), c), veorq_u32(vld1q_u32(row + i + 12), c)));
        if (vmaxvq_u32(d)) return 0;
    }
    for (; i < n; i++)
        if (row[i] != color) return 0;
    return 1;
}

// Moves every pixel by the difference between two colours (each channel stopping at 0 and 255), so
// what was `from` is exactly `to`: for a picture kept over a background that has since drifted.
static inline void pxShift(uint32_t *px, int n, uint32_t from, uint32_t to)
{
    const uint8x16_t f = vreinterpretq_u8_u32(vdupq_n_u32(from & 0x00ffffffu)), t = vreinterpretq_u8_u32(vdupq_n_u32(to & 0x00ffffffu));
    const uint8x16_t up = vqsubq_u8(t, f), down = vqsubq_u8(f, t);
    int i = 0;
    for (; i + 4 <= n; i += 4)
        vst1q_u32(px + i, vreinterpretq_u32_u8(vqsubq_u8(vqaddq_u8(vreinterpretq_u8_u32(vld1q_u32(px + i)), up), down)));
    for (; i < n; i++) {
        uint32x2_t v = vdup_n_u32(px[i]);
        v = vreinterpret_u32_u8(vqsub_u8(vqadd_u8(vreinterpret_u8_u32(v), vget_low_u8(up)), vget_low_u8(down)));
        px[i] = vget_lane_u32(v, 0);
    }
}
