/*
 * H.264 motion compensation for 9 and 10 bits per sample, ARM NEON
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>

#include "libavutil/attributes.h"
#include "libavcodec/h264chroma.h"
#include "libavcodec/h264qpel.h"
#include "h264_10bit.h"

/* Everything below is for at most 10 bits:
 * - The sum of a chroma sample is at most 64 * 1023 + 32 and fits into 16 bits without a sign.
 * - The sum of the 6 tap filter is between -10 * 1023 and 42 * 1023. That is less than 65536 values: 16 bits do if
 *   the range is moved. */
#define BIAS  16384              /* 512 << 5 */
#define PAD   (10 * 1023)
#define AHEAD 4                  /* lines to load in advance, small processors do not recognise these patterns */

static av_always_inline void ahead(const uint16_t *p, ptrdiff_t stride, int w)
{
    __builtin_prefetch(p + AHEAD * stride);
    if (w > 8)
        __builtin_prefetch(p + AHEAD * stride + w - 1);
}

static av_always_inline void first(const uint16_t *p, ptrdiff_t stride, int w)
{
    for (int y = 0; y < AHEAD; y++) {
        __builtin_prefetch(p + y * stride);
        if (w > 8)
            __builtin_prefetch(p + y * stride + w - 1);
    }
}

static av_always_inline int16x8_t six_tap(uint16x8_t a, uint16x8_t b, uint16x8_t c,
                                          uint16x8_t d, uint16x8_t e, uint16x8_t f)
{
    uint16x8_t sum = vaddq_u16(a, f);
    sum = vmlaq_n_u16(sum, vaddq_u16(c, d), 20);
    sum = vmlsq_n_u16(sum, vaddq_u16(b, e), 5);
    return vreinterpretq_s16_u16(sum);
}

static av_always_inline uint16x8_t round_5(int16x8_t sum, int16x8_t max)
{
    sum = vsubq_s16(sum, vdupq_n_s16(BIAS));
    sum = vaddq_s16(vrshrq_n_s16(sum, 5), vdupq_n_s16(BIAS >> 5));
    return vreinterpretq_u16_s16(vminq_s16(vmaxq_s16(sum, vdupq_n_s16(0)), max));
}

static av_always_inline void h_lowpass(uint16_t *dst, const uint16_t *src, ptrdiff_t stride, int w, int16x8_t max)
{
    for (int y = 0; y < w; y++) {
        uint16x8_t p = vld1q_u16(src - 2);
        ahead(src, stride, w);
        for (int x = 0; x < w; x += 8) {
            uint16x8_t n = vld1q_u16(src + x + 6);
            vst1q_u16(dst + x, round_5(six_tap(p, vextq_u16(p, n, 1), vextq_u16(p, n, 2), vextq_u16(p, n, 3),
                                               vextq_u16(p, n, 4), vextq_u16(p, n, 5)), max));
            p = n;
        }
        dst += 16;
        src += stride;
    }
}

static av_always_inline void v_lowpass(uint16_t *dst, const uint16_t *src, ptrdiff_t stride, int w, int16x8_t max)
{
    for (int x = 0; x < w; x += 8) {
        const uint16_t *s = src + x - 2 * stride;
        uint16_t *out = dst + x;
        uint16x8_t a = vld1q_u16(s), b = vld1q_u16(s + stride), c = vld1q_u16(s + 2 * stride);
        uint16x8_t d = vld1q_u16(s + 3 * stride), e = vld1q_u16(s + 4 * stride);
        s += 5 * stride;
        for (int y = 0; y < w; y++) {
            uint16x8_t f = vld1q_u16(s);
            if (!x)
                ahead(s, stride, w);
            vst1q_u16(out, round_5(six_tap(a, b, c, d, e, f), max));
            a = b; b = c; c = d; d = e; e = f;
            out += 16;
            s += stride;
        }
    }
}

static av_always_inline uint16x4_t round_10(int16x4_t a, int16x4_t b, int16x4_t c, int16x4_t d, int16x4_t e, int16x4_t f)
{
    int32x4_t sum = vaddq_s32(vaddl_s16(a, f), vdupq_n_s32(32 * PAD));
    sum = vmlal_n_s16(sum, c, 20);
    sum = vmlal_n_s16(sum, d, 20);
    sum = vmlsl_n_s16(sum, b, 5);
    sum = vmlsl_n_s16(sum, e, 5);
    return vqrshrun_n_s32(sum, 10);
}

static av_always_inline void hv_lowpass(uint16_t *dst, const uint16_t *src, ptrdiff_t stride, int w, int16x8_t max)
{
    int16_t tmp[21 * 16] __attribute__((aligned(16)));
    int16_t *t = tmp;
    src -= 2 * stride;
    for (int y = 0; y < w + 5; y++) {
        uint16x8_t p = vld1q_u16(src - 2);
        ahead(src, stride, w);
        for (int x = 0; x < w; x += 8) {
            uint16x8_t n = vld1q_u16(src + x + 6);
            vst1q_s16(t + x, vsubq_s16(six_tap(p, vextq_u16(p, n, 1), vextq_u16(p, n, 2), vextq_u16(p, n, 3),
                                               vextq_u16(p, n, 4), vextq_u16(p, n, 5)), vdupq_n_s16(PAD)));
            p = n;
        }
        t += 16;
        src += stride;
    }
    for (int x = 0; x < w; x += 8) {
        const int16_t *s = tmp + x;
        uint16_t *out = dst + x;
        int16x8_t a = vld1q_s16(s), b = vld1q_s16(s + 16), c = vld1q_s16(s + 32), d = vld1q_s16(s + 48), e = vld1q_s16(s + 64);
        s += 80;
        for (int y = 0; y < w; y++) {
            int16x8_t f = vld1q_s16(s);
            uint16x8_t r = vcombine_u16(round_10(vget_low_s16(a), vget_low_s16(b), vget_low_s16(c),
                                                 vget_low_s16(d), vget_low_s16(e), vget_low_s16(f)),
                                        round_10(vget_high_s16(a), vget_high_s16(b), vget_high_s16(c),
                                                 vget_high_s16(d), vget_high_s16(e), vget_high_s16(f)));
            vst1q_u16(out, vminq_u16(r, vreinterpretq_u16_s16(max)));
            a = b; b = c; c = d; d = e; e = f;
            out += 16;
            s += 16;
        }
    }
}

/* average of one or two sources, if avg also with the destination */
static av_always_inline void store(uint16_t *dst, ptrdiff_t stride, const uint16_t *a, ptrdiff_t a_stride,
                                   const uint16_t *b, ptrdiff_t b_stride, int w, int avg)
{
    for (int y = 0; y < w; y++) {
        if (a_stride != 16)
            ahead(a, a_stride, w);
        for (int x = 0; x < w; x += 8) {
            uint16x8_t v = vld1q_u16(a + x);
            if (b)
                v = vrhaddq_u16(v, vld1q_u16(b + x));
            if (avg)
                v = vrhaddq_u16(vld1q_u16(dst + x), v);
            vst1q_u16(dst + x, v);
        }
        dst += stride;
        a   += a_stride;
        if (b)
            b += b_stride;
    }
}

static av_always_inline void qpel(uint8_t *_dst, const uint8_t *_src, ptrdiff_t stride, int w, int x, int y, int avg, int depth)
{
    uint16_t p[16 * 16] __attribute__((aligned(16))), q[16 * 16] __attribute__((aligned(16)));
    uint16_t *dst = (uint16_t *)_dst;
    const uint16_t *src = (const uint16_t *)_src;
    const int16x8_t max = vdupq_n_s16((1 << depth) - 1);
    stride >>= 1;
    first(src, stride, w);
    if (!x && !y) {
        store(dst, stride, src, stride, NULL, 0, w, avg);
    } else if (!y) {
        h_lowpass(p, src, stride, w, max);
        store(dst, stride, p, 16, x == 2 ? NULL : src + (x == 3), stride, w, avg);
    } else if (!x) {
        v_lowpass(p, src, stride, w, max);
        store(dst, stride, p, 16, y == 2 ? NULL : src + (y == 3) * stride, stride, w, avg);
    } else if (x == 2 || y == 2) {
        hv_lowpass(p, src, stride, w, max);
        if (y != 2)
            h_lowpass(q, src + (y == 3) * stride, stride, w, max);
        else if (x != 2)
            v_lowpass(q, src + (x == 3), stride, w, max);
        store(dst, stride, p, 16, x == y ? NULL : q, 16, w, avg);
    } else {
        h_lowpass(p, src + (y == 3) * stride, stride, w, max);
        v_lowpass(q, src + (x == 3), stride, w, max);
        store(dst, stride, p, 16, q, 16, w, avg);
    }
}

#define QPEL_MC(op, avg, w, depth, x, y)                                                                             \
static void op ## _h264_qpel ## w ## _mc ## x ## y ## _ ## depth(uint8_t *dst, const uint8_t *src, ptrdiff_t stride) \
{                                                                                                                    \
    qpel(dst, src, stride, w, x, y, avg, depth);                                                                     \
}
#define QPEL_ROW(op, avg, w, depth, y)                                      \
    QPEL_MC(op, avg, w, depth, 0, y) QPEL_MC(op, avg, w, depth, 1, y)       \
    QPEL_MC(op, avg, w, depth, 2, y) QPEL_MC(op, avg, w, depth, 3, y)
#define QPEL_ALL(op, avg, w, depth)                                         \
    QPEL_ROW(op, avg, w, depth, 0) QPEL_ROW(op, avg, w, depth, 1)           \
    QPEL_ROW(op, avg, w, depth, 2) QPEL_ROW(op, avg, w, depth, 3)
#define QPEL_DEPTH(depth)                                                   \
    QPEL_ALL(put, 0, 16, depth) QPEL_ALL(put, 0, 8, depth)                  \
    QPEL_ALL(avg, 1, 16, depth) QPEL_ALL(avg, 1, 8, depth)
QPEL_DEPTH(9)
QPEL_DEPTH(10)

#define SET_ROW(op, i, w, depth, y)                                                          \
    c->op ## _h264_qpel_pixels_tab[i][4 * y + 0] = op ## _h264_qpel ## w ## _mc0 ## y ## _ ## depth; \
    c->op ## _h264_qpel_pixels_tab[i][4 * y + 1] = op ## _h264_qpel ## w ## _mc1 ## y ## _ ## depth; \
    c->op ## _h264_qpel_pixels_tab[i][4 * y + 2] = op ## _h264_qpel ## w ## _mc2 ## y ## _ ## depth; \
    c->op ## _h264_qpel_pixels_tab[i][4 * y + 3] = op ## _h264_qpel ## w ## _mc3 ## y ## _ ## depth;
#define SET_ALL(op, i, w, depth)                                            \
    SET_ROW(op, i, w, depth, 0) SET_ROW(op, i, w, depth, 1)                 \
    SET_ROW(op, i, w, depth, 2) SET_ROW(op, i, w, depth, 3)

av_cold void ff_h264qpel_init_10bit_neon(H264QpelContext *c, int bit_depth)
{
    if (bit_depth == 9) {
        SET_ALL(put, 0, 16, 9)
        SET_ALL(put, 1, 8, 9)
        SET_ALL(avg, 0, 16, 9)
        SET_ALL(avg, 1, 8, 9)
    } else if (bit_depth == 10) {
        SET_ALL(put, 0, 16, 10)
        SET_ALL(put, 1, 8, 10)
        SET_ALL(avg, 0, 16, 10)
        SET_ALL(avg, 1, 8, 10)
    }
}

static av_always_inline void chroma(uint8_t *_dst, const uint8_t *_src, ptrdiff_t stride, int h, int x, int y, int avg)
{
    uint16_t *dst = (uint16_t *)_dst;
    const uint16_t *src = (const uint16_t *)_src;
    const uint16_t A = (8 - x) * (8 - y), B = x * (8 - y), C = (8 - x) * y, D = x * y;
    stride >>= 1;
    first(src, stride, 8);
    if (D) {
        uint16x8_t s0 = vld1q_u16(src), s1 = vld1q_u16(src + 1);
        do {
            uint16x8_t t0 = vld1q_u16(src + stride), t1 = vld1q_u16(src + stride + 1), r;
            ahead(src, stride, 8);
            r = vmulq_n_u16(s0, A);
            r = vmlaq_n_u16(r, s1, B);
            r = vmlaq_n_u16(r, t0, C);
            r = vmlaq_n_u16(r, t1, D);
            r = vrshrq_n_u16(r, 6);
            if (avg)
                r = vrhaddq_u16(vld1q_u16(dst), r);
            vst1q_u16(dst, r);
            s0 = t0; s1 = t1;
            src += stride;
            dst += stride;
        } while (--h);
    } else if (B + C) {
        const uint16_t E = B + C;
        const ptrdiff_t step = C ? stride : 1;
        do {
            uint16x8_t r = vmulq_n_u16(vld1q_u16(src), A);
            ahead(src, stride, 8);
            r = vmlaq_n_u16(r, vld1q_u16(src + step), E);
            r = vrshrq_n_u16(r, 6);
            if (avg)
                r = vrhaddq_u16(vld1q_u16(dst), r);
            vst1q_u16(dst, r);
            src += stride;
            dst += stride;
        } while (--h);
    } else {
        do {
            uint16x8_t r = vld1q_u16(src);
            ahead(src, stride, 8);
            if (avg)
                r = vrhaddq_u16(vld1q_u16(dst), r);
            vst1q_u16(dst, r);
            src += stride;
            dst += stride;
        } while (--h);
    }
}

static av_always_inline void chroma4(uint8_t *_dst, const uint8_t *_src, ptrdiff_t stride, int h, int x, int y, int avg)
{
    uint16_t *dst = (uint16_t *)_dst;
    const uint16_t *src = (const uint16_t *)_src;
    const uint16_t A = (8 - x) * (8 - y), B = x * (8 - y), C = (8 - x) * y, D = x * y;
    stride >>= 1;
    first(src, stride, 4);
    if (D) {
        uint16x4_t s0 = vld1_u16(src), s1 = vld1_u16(src + 1);
        do {
            uint16x4_t t0 = vld1_u16(src + stride), t1 = vld1_u16(src + stride + 1), r;
            r = vmul_n_u16(s0, A);
            r = vmla_n_u16(r, s1, B);
            r = vmla_n_u16(r, t0, C);
            r = vmla_n_u16(r, t1, D);
            r = vrshr_n_u16(r, 6);
            if (avg)
                r = vrhadd_u16(vld1_u16(dst), r);
            vst1_u16(dst, r);
            s0 = t0; s1 = t1;
            src += stride;
            dst += stride;
        } while (--h);
    } else {
        const uint16_t E = B + C;
        const ptrdiff_t step = C ? stride : B ? 1 : 0;
        do {
            uint16x4_t r = vmul_n_u16(vld1_u16(src), A);
            r = vmla_n_u16(r, vld1_u16(src + step), E);
            r = vrshr_n_u16(r, 6);
            if (avg)
                r = vrhadd_u16(vld1_u16(dst), r);
            vst1_u16(dst, r);
            src += stride;
            dst += stride;
        } while (--h);
    }
}

#define CHROMA_MC(op, avg)                                                                                         \
static void op ## _h264_chroma_mc8_10(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y)     \
{                                                                                                                  \
    chroma(dst, src, stride, h, x, y, avg);                                                                        \
}                                                                                                                  \
static void op ## _h264_chroma_mc4_10(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y)     \
{                                                                                                                  \
    chroma4(dst, src, stride, h, x, y, avg);                                                                       \
}
CHROMA_MC(put, 0)
CHROMA_MC(avg, 1)

av_cold void ff_h264chroma_init_10bit_neon(H264ChromaContext *c)
{
    c->put_h264_chroma_pixels_tab[0] = put_h264_chroma_mc8_10;
    c->put_h264_chroma_pixels_tab[1] = put_h264_chroma_mc4_10;
    c->avg_h264_chroma_pixels_tab[0] = avg_h264_chroma_mc8_10;
    c->avg_h264_chroma_pixels_tab[1] = avg_h264_chroma_mc4_10;
}
