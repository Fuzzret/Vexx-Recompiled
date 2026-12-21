/*
 * Texel conversion shared by the Direct3D 11 (Windows) and OpenGL ES
 * (Linux, R36S) back ends: the change hash, the linear twin of a swizzled
 * NV2A colour format, and one texel of a linear format -> 0xAARRGGBB.
 *
 * Header-only and static: include it once per back end, after defining
 *   static int s_smoke_bright, s_smoke_opacity;   (percent, [effects] in the ini)
 * which the G8B8 smoke conversion reads.
 */
#ifndef VEXX_NV2A_TEXEL_H
#define VEXX_NV2A_TEXEL_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "../../xboxrecomp/src/d3d/d3d8_swizzle.h"   /* d3d8_expand_channel */

/* Equality hash for "did these guest bytes change since last frame".
 *
 * Every texture a frame samples is hashed once per frame, so this runs over
 * megabytes per frame. The previous loop fed one accumulator, so each 8-byte
 * step waited on the previous multiply (about 1.5 GB/s). Four independent
 * lanes over 32-byte blocks let the multiplies overlap: several times faster
 * on x86-64, and it matters more on an in-order ARM core. Only ever compared
 * with itself, so the value changing between builds is harmless. */
static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    const uint64_t k = 1099511628211ull;
    uint64_t a = 1469598103934665603ull, b = a ^ 0x9E3779B97F4A7C15ull,
             c = a ^ 0xC2B2AE3D27D4EB4Full, d = a ^ 0x165667B19E3779F9ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        memcpy(&w2, p + i + 16, 8);
        memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * k; a ^= a >> 29;
        b = (b ^ w1) * k; b ^= b >> 29;
        c = (c ^ w2) * k; c ^= c >> 29;
        d = (d ^ w3) * k; d ^= d >> 29;
    }
    a = (a ^ (b * 31) ^ (c * 131) ^ (d * 1031)) * k;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        a = (a ^ w) * k;
        a ^= a >> 29;
    }
    for (; i < n; i++)
        a = (a ^ p[i]) * k;
    return a ^ n;
}

static uint64_t hash64(const uint32_t *p, size_t n)
{
    return hash_bytes((const uint8_t *)p, n * 4);
}

#ifndef VEXX_G8B8_LITERAL
#define VEXX_G8B8_LITERAL 0
#endif

/* The linear format a swizzled one stores texels as (pb_exec's linear_twin). */
static uint32_t lin_twin(uint32_t f)
{
    switch (f) {
    case 0x00: return 0x13; case 0x02: return 0x10; case 0x03: return 0x1C;
    case 0x04: return 0x1D; case 0x05: return 0x11; case 0x06: return 0x12;
    case 0x07: return 0x1E; case 0x19: return 0x1F;
    case 0x28: return 0x17; case 0x29: return 0x16;   /* G8B8, R8B8 */
    default:   return f;
    }
}

/* Bits per texel of a linear format this path converts, else 0. */
static uint32_t lin_bits(uint32_t lf)
{
    switch (lf) {
    case 0x12: case 0x1E: case 0x3F: case 0x40: case 0x41: return 32;
    case 0x10: case 0x1C: case 0x11: case 0x1D: case 0x24: case 0x25:
    case 0x16: case 0x17: return 16;
    case 0x13: case 0x1F: return 8;
    default: return 0;
    }
}

/* Same channel expansion as the toolkit's sampler, so both paths agree. */
static inline uint32_t x5(uint32_t v) { return d3d8_expand_channel(v, 5); }
static inline uint32_t x6(uint32_t v) { return d3d8_expand_channel(v, 6); }
static inline uint32_t x4(uint32_t v) { return d3d8_expand_channel(v, 4); }

static inline uint32_t yuv_px(int y, int u, int v)
{
    int c = y - 16, d = u - 128, e = v - 128;
    int r = (298 * c + 409 * e + 128) >> 8;
    int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int b = (298 * c + 516 * d + 128) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/* Texel i of a row/image `p` in linear format lf -> 0xAARRGGBB. */
static inline uint32_t texel(uint32_t lf, const uint8_t *p, uint32_t i)
{
    uint32_t t;
    switch (lf) {
    case 0x12: return ((const uint32_t *)p)[i];
    case 0x1E: return ((const uint32_t *)p)[i] | 0xFF000000u;
    case 0x3F: t = ((const uint32_t *)p)[i];
               return (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
    case 0x40: t = ((const uint32_t *)p)[i];
               return ((t & 0xFF) << 24) | (((t >> 8) & 0xFF) << 16)
                    | (((t >> 16) & 0xFF) << 8) | (t >> 24);
    case 0x41: t = ((const uint32_t *)p)[i];
               return ((t & 0xFF) << 24) | (t >> 8);
    case 0x10: t = ((const uint16_t *)p)[i];
               return ((t & 0x8000) ? 0xFF000000u : 0) | (x5((t >> 10) & 31) << 16)
                    | (x5((t >> 5) & 31) << 8) | x5(t & 31);
    case 0x1C: t = ((const uint16_t *)p)[i];
               return 0xFF000000u | (x5((t >> 10) & 31) << 16)
                    | (x5((t >> 5) & 31) << 8) | x5(t & 31);
    case 0x11: t = ((const uint16_t *)p)[i];
               return 0xFF000000u | (x5((t >> 11) & 31) << 16)
                    | (x6((t >> 5) & 63) << 8) | x5(t & 31);
    case 0x1D: t = ((const uint16_t *)p)[i];
               return (x4((t >> 12) & 15) << 24) | (x4((t >> 8) & 15) << 16)
                    | (x4((t >> 4) & 15) << 8) | x4(t & 15);
    /* Two-channel formats. G8B8 is the title's smoke and particles: a soft
     * mask, drawn untextured it was a white square. Taken literally (xemu's
     * R=1, A=G) it came out far too bright and opaque, because the combiners
     * that dim it are not modelled; so it is grey, with alpha from G*B,
     * scaled by [effects] smoke_brightness / smoke_opacity. A back end that
     * runs the combiners defines VEXX_G8B8_LITERAL and gets the hardware's
     * reading instead, B G B G as R G B A (xemu's swizzle for this format);
     * the grey one would dim the smoke a second time.
     * R8B8 gives R and B, with G and alpha from R. */
    case 0x17: {                         /* G8B8: grey smoke, alpha from both */
        uint32_t g, b, c, a;
        t = ((const uint16_t *)p)[i];
        g = t >> 8; b = t & 0xFF;
        if (VEXX_G8B8_LITERAL)
            return (g << 24) | (b << 16) | (g << 8) | b;
        c = (g + b) / 2 * (uint32_t)s_smoke_bright / 100;
        a = g * b / 255 * (uint32_t)s_smoke_opacity / 100;
        return (a << 24) | (c << 16) | (c << 8) | c;
    }
    case 0x16: t = ((const uint16_t *)p)[i];
               return ((t >> 8) << 24) | ((t >> 8) << 16) | ((t >> 8) << 8) | (t & 0xFF);
    case 0x13: t = p[i]; return 0xFF000000u | (t << 16) | (t << 8) | t;
    case 0x1F: return ((uint32_t)p[i] << 24) | 0x00FFFFFFu;
    case 0x24: case 0x25: {
        uint32_t yo = (lf == 0x24) ? 0u : 1u;
        const uint8_t *g = p + (size_t)(i & ~1u) * 2;
        return yuv_px(g[(i & 1u) ? 2 + yo : yo], g[1 - yo], g[3 - yo]);
    }
    default: return 0xFFFF00FFu;
    }
}

#endif /* VEXX_NV2A_TEXEL_H */
