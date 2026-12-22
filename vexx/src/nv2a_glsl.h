/*
 * NV2A shader programs as GLSL ES 3.00 source.
 *
 *   glsl_vertex()    a vertex program (the 128-bit instructions described at
 *                    the top of xboxrecomp/src/kernel/nv2a_vsh_interp.c, which
 *                    is the reference for what each one does)
 *   glsl_fragment()  the register combiners (reference: nv2a_combiner.c; the
 *                    Direct3D 11 back end has the same translation in HLSL)
 *
 * Everything the program words decide is folded into the text. What changes
 * from draw to draw -- constants, colours, texture scales -- is a uniform.
 * No GL calls in here, so the text can be tested on its own.
 */
#ifndef VEXX_NV2A_GLSL_H
#define VEXX_NV2A_GLSL_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../xboxrecomp/src/kernel/nv2a_backend.h"

/* Raise it when the text changes: built programs are kept on disk. */
#define GLSL_REVISION 1

typedef struct { char s[49152]; size_t n; } GlslText;

static void gl_em(GlslText *t, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (t->n >= sizeof t->s - 1) return;
    va_start(ap, fmt);
    n = vsnprintf(t->s + t->n, sizeof t->s - t->n, fmt, ap);
    va_end(ap);
    if (n > 0) t->n += (size_t)n;
    if (t->n > sizeof t->s - 1) t->n = sizeof t->s - 1;
}

/* What the two shaders of a program agree on, and what the vertex shader has
 * to know besides the program words. */
typedef struct {
    uint32_t tc_mask;        /* texture coordinate sets the combiners read */
    uint32_t use_d1, use_fog;
    uint32_t fog_mode;       /* NV2A mode, 0 = fog off */
    uint32_t color_attrs;    /* bit a: attribute a is a D3DCOLOR (B,G,R,A bytes) */
    uint32_t packed_attrs;   /* bit a: attribute a is an 11:11:10 packed normal */
    uint32_t used_attrs;     /* out: attributes the program reads */
} GlslLink;

/* The constants a program reads, packed: u_c[i] is c[index[i]]. A program that
 * indexes with a0 needs them all, in place. */
typedef struct {
    int     relative;
    int     n;
    uint8_t index[192];
} GlslConsts;

static uint32_t vp_field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* Instructions from `start` to the one marked final, or 0 if there is none. */
static uint32_t vp_length(const uint32_t (*prog)[4], uint32_t start, uint32_t slots)
{
    uint32_t s;
    for (s = start; s < slots; s++)
        if (prog[s][3] & 1u) return s - start + 1;
    return 0;
}

static int vp_const_slot(GlslConsts *k, uint32_t index)
{
    int i;
    if (index >= 192) index = 0;
    if (k->relative) return (int)index;
    for (i = 0; i < k->n; i++)
        if (k->index[i] == index) return i;
    k->index[k->n] = (uint8_t)index;
    return k->n++;
}

static void vp_source(GlslText *t, const uint32_t *ins, int which, GlslConsts *k, uint32_t *used)
{
    static const char xyzw[] = "xyzw";
    uint32_t neg, swz, mux, reg;
    char sw[8];
    int i;

    if (which == 0) {
        neg = vp_field(ins, 1, 8, 1);  swz = vp_field(ins, 1, 0, 8);
        mux = vp_field(ins, 2, 26, 2); reg = vp_field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = vp_field(ins, 2, 25, 1); swz = vp_field(ins, 2, 17, 8);
        mux = vp_field(ins, 2, 11, 2); reg = vp_field(ins, 2, 13, 4);
    } else {
        neg = vp_field(ins, 2, 10, 1); swz = vp_field(ins, 2, 2, 8);
        mux = vp_field(ins, 3, 28, 2);
        reg = (vp_field(ins, 2, 0, 2) << 2) | vp_field(ins, 3, 30, 2);
    }
    sw[0] = '\0';
    if (swz != 0x1B) {                           /* not .xyzw */
        sw[0] = '.';
        for (i = 0; i < 4; i++) sw[1 + i] = xyzw[(swz >> (6 - 2 * i)) & 3];
        sw[5] = '\0';
    }
    if (neg) gl_em(t, "-");
    if (mux == 1) {
        gl_em(t, "r%u%s", reg <= 12 ? reg : 0u, sw);
    } else if (mux == 2) {
        uint32_t a = vp_field(ins, 1, 9, 4);
        *used |= 1u << a;
        gl_em(t, "v%u%s", a, sw);
    } else {
        uint32_t c = vp_field(ins, 1, 13, 8);
        if (vp_field(ins, 3, 1, 1))
            gl_em(t, "u_c[clamp(ar + %u, 0, 191)]%s", c, sw);
        else
            gl_em(t, "u_c[%d]%s", vp_const_slot(k, c), sw);
    }
}

static const char *vp_mask(uint32_t m)
{
    static const char *const k[16] = { "", ".w", ".z", ".zw", ".y", ".yw", ".yz", ".yzw",
        ".x", ".xw", ".xz", ".xzw", ".xy", ".xyw", ".xyz", "" };
    return k[m & 15];
}

static void vp_write(GlslText *t, const char *dst, uint32_t mask, const char *src)
{
    const char *m = vp_mask(mask);
    if (mask) gl_em(t, "%s%s = %s%s;\n", dst, m, src, m);
}

/* Attribute `a` as the program sees it (fetch_attr in nv2a_pb_exec.c). */
static void vp_inputs(GlslText *t, const GlslLink *lk, uint32_t used)
{
    uint32_t a;
    for (a = 0; a < 16; a++) {
        if (!((used >> a) & 1)) continue;
        if ((lk->packed_attrs >> a) & 1)
            gl_em(t, "layout(location=%u) in highp uint a%u;\n", a, a);
        else
            gl_em(t, "layout(location=%u) in highp vec4 a%u;\n", a, a);
    }
}

static void vp_input_values(GlslText *t, const GlslLink *lk, uint32_t used)
{
    uint32_t a;
    for (a = 0; a < 16; a++) {
        if (!((used >> a) & 1)) continue;
        if ((lk->packed_attrs >> a) & 1)
            gl_em(t, "vec4 v%u = vec4(float(int(a%u << 21) >> 21) / 1023.0, "
                     "float(int(a%u << 10) >> 21) / 1023.0, float(int(a%u) >> 22) / 511.0, 1.0);\n",
                  a, a, a, a);
        else
            gl_em(t, "vec4 v%u = a%u%s;\n", a, a, ((lk->color_attrs >> a) & 1) ? ".bgra" : "");
    }
}

static void vp_varyings(GlslText *t, const GlslLink *lk, const char *dir)
{
    int i;
    gl_em(t, "%s mediump vec4 v_d0;\n", dir);
    if (lk->use_d1)  gl_em(t, "%s mediump vec4 v_d1;\n", dir);
    if (lk->use_fog) gl_em(t, "%s mediump float v_fog;\n", dir);
    for (i = 0; i < 4; i++)
        if ((lk->tc_mask >> i) & 1) gl_em(t, "%s highp vec4 v_tc%d;\n", dir, i);
}

/* From surface pixels to clip space. u_vp: 2/width, 2/height, 1/depth range,
 * and the 16:9 squeeze of flat pictures (1 = none). The surface keeps its row
 * 0 at GL's row 0, so y is not turned over. Clipping is the GPU's: in front
 * of the eye and of the near plane, as the executor does it. Beyond the far
 * plane a vertex is held at the far depth, as there. */
static void vp_position(GlslText *t, int per_vertex)
{
    gl_em(t,
        "float w = p.w;\n"
        "if (w == 0.0 || w > 1.0e18) w = 1.0;\n"
        "if (u_vp.w != 1.0 && %sp.x * u_vp.x > 0.004 && p.x * u_vp.x < 1.996)\n"
        "    p.x = (1.0 + (p.x * u_vp.x - 1.0) * u_vp.w) / u_vp.x;\n"
        "float z = p.z * u_vp.z;\n"
        "if (w > 0.0) z = min(z, 1.0);\n"
        "gl_Position = vec4((p.xy * u_vp.xy - 1.0) * w, (2.0 * z - 1.0) * w, w);\n",
        per_vertex ? "w == 1.0 && " : "");
}

static void vp_fog(GlslText *t, const GlslLink *lk)
{
    if (!lk->use_fog) return;
    if (!lk->fog_mode) { gl_em(t, "v_fog = 1.0;\n"); return; }
    /* fog_factor() in nv2a_pb_exec.c */
    switch (lk->fog_mode) {
    case 0x800: case 0x802:
        gl_em(t, "float f = u_fog.x + exp2(fd * u_fog.y * 16.0) - 1.5;\n"); break;
    case 0x801: case 0x803:
        gl_em(t, "float f = u_fog.x + exp2(-fd * fd * u_fog.y * u_fog.y * 32.0) - 1.5;\n"); break;
    default:
        gl_em(t, "float f = u_fog.x + fd * u_fog.y - 1.0;\n"); break;
    }
    if (lk->fog_mode == 0x802 || lk->fog_mode == 0x803 || lk->fog_mode == 0x804)
        gl_em(t, "f = abs(f);\n");
    gl_em(t, "if (fd > 1.0e18) f = %s;\n",
          lk->fog_mode >= 0x801 && lk->fog_mode <= 0x803 ? "0.0" : "1.0");
    gl_em(t, "v_fog = clamp(f, 0.0, 1.0);\n");
}

/* 0: the program has no end or writes constants (transform it on the CPU). */
static int glsl_vertex(GlslText *t, const uint32_t (*prog)[4], uint32_t start, uint32_t slots,
                       GlslLink *lk, GlslConsts *k)
{
    static GlslText body;
    uint32_t n = vp_length(prog, start, slots), s, used = 0, i;

    if (!n) return 0;
    memset(k, 0, sizeof *k);
    for (s = start; s < start + n; s++) {
        const uint32_t *ins = prog[s];
        if (vp_field(ins, 3, 1, 1)) k->relative = 1;
        if (vp_field(ins, 3, 12, 4) && !vp_field(ins, 3, 11, 1)) return 0;
    }
    if (k->relative) k->n = 192;

    body.n = 0;
    for (s = start; s < start + n; s++) {
        const uint32_t *ins = prog[s];
        uint32_t mac = vp_field(ins, 1, 21, 4), ilu = vp_field(ins, 1, 25, 3);
        uint32_t mm = vp_field(ins, 3, 24, 4), im = vp_field(ins, 3, 16, 4);
        uint32_t td = vp_field(ins, 3, 20, 4), om = vp_field(ins, 3, 12, 4);
        uint32_t oa = vp_field(ins, 3, 3, 8), from_ilu = vp_field(ins, 3, 2, 1);
        int two = (mac >= 2 && mac <= 12 && mac != 3) ? 1 : 0;
        char dst[8];

        gl_em(&body, "{\n");
        if (mac) {
            gl_em(&body, "vec4 a = "); vp_source(&body, ins, 0, k, &used); gl_em(&body, ";\n");
            if (two) { gl_em(&body, "vec4 b = "); vp_source(&body, ins, 1, k, &used); gl_em(&body, ";\n"); }
        }
        if (mac == 3 || mac == 4 || ilu) {
            gl_em(&body, "vec4 c = "); vp_source(&body, ins, 2, k, &used); gl_em(&body, ";\n");
        }
        switch (mac) {
        case 0:  break;
        case 1:  gl_em(&body, "vec4 m = a;\n"); break;
        case 2:  gl_em(&body, "vec4 m = a * b;\n"); break;
        case 3:  gl_em(&body, "vec4 m = a + c;\n"); break;
        case 4:  gl_em(&body, "vec4 m = a * b + c;\n"); break;
        case 5:  gl_em(&body, "vec4 m = vec4(dot(a.xyz, b.xyz));\n"); break;
        case 6:  gl_em(&body, "vec4 m = vec4(dot(a.xyz, b.xyz) + b.w);\n"); break;
        case 7:  gl_em(&body, "vec4 m = vec4(dot(a, b));\n"); break;
        case 8:  gl_em(&body, "vec4 m = vec4(1.0, a.y * b.y, a.z, b.w);\n"); break;
        case 9:  gl_em(&body, "vec4 m = min(a, b);\n"); break;
        case 10: gl_em(&body, "vec4 m = max(a, b);\n"); break;
        case 11: gl_em(&body, "vec4 m = vec4(lessThan(a, b));\n"); break;
        case 12: gl_em(&body, "vec4 m = vec4(greaterThanEqual(a, b));\n"); break;
        case 13: gl_em(&body, "vec4 m = a; int na = int(floor(a.x + 0.001));\n"); break;
        default: gl_em(&body, "vec4 m = a;\n"); break;
        }
        switch (ilu) {
        case 0: break;
        case 1: gl_em(&body, "vec4 n = c;\n"); break;
        case 2: gl_em(&body, "vec4 n = vec4(c.x == 0.0 ? 1.0e38 : 1.0 / c.x);\n"); break;
        case 3: gl_em(&body, "vec4 n = vec4(rcc(c.x));\n"); break;
        case 4: gl_em(&body, "vec4 n = vec4(c.x == 0.0 ? 1.0e19 : inversesqrt(abs(c.x)));\n"); break;
        case 5: gl_em(&body, "vec4 n = vec4(exp2(floor(c.x)), fract(c.x), exp2(c.x), 1.0);\n"); break;
        case 6: gl_em(&body, "vec4 n = lg(abs(c.x));\n"); break;
        default: gl_em(&body, "vec4 n = lit(c);\n"); break;
        }
        if (mac && mac != 13 && td <= 12) {
            snprintf(dst, sizeof dst, "r%u", td);
            vp_write(&body, dst, mm, "m");
        }
        if (ilu) {
            uint32_t it = mac ? 1u : td;         /* paired, the ILU can only write R1 */
            if (it <= 12) {
                snprintf(dst, sizeof dst, "r%u", it);
                vp_write(&body, dst, im, "n");
            }
        }
        if (om && (from_ilu ? ilu : mac)) {
            if (oa == 0) vp_write(&body, "r12", om, from_ilu ? "n" : "m");
            else if (oa < 13) {
                snprintf(dst, sizeof dst, "o%u", oa);
                vp_write(&body, dst, om, from_ilu ? "n" : "m");
            }
        }
        if (mac == 13) gl_em(&body, "ar = na;\n");
        gl_em(&body, "}\n");
    }
    lk->used_attrs = used;

    t->n = 0;
    gl_em(t, "#version 300 es\nprecision highp float;\nprecision highp int;\n"
             "invariant gl_Position;\n"
             "uniform vec4 u_c[%d];\nuniform vec4 u_vp;\nuniform vec2 u_fog;\nuniform vec2 u_aa;\n",
          k->n ? k->n : 1);
    vp_inputs(t, lk, used);
    vp_varyings(t, lk, "out");
    gl_em(t,
        "float rcc(float x) {\n"
        "    float f = x == 0.0 ? 1.884467e19 : 1.0 / x, a = clamp(abs(f), 5.42101e-20, 1.884467e19);\n"
        "    return f < 0.0 ? -a : a; }\n"
        "vec4 lg(float x) {\n"
        "    if (x == 0.0) return vec4(-1.0e38, 1.0, -1.0e38, 1.0);\n"
        "    float l = log2(x), e = floor(l);\n"
        "    return vec4(e, x / exp2(e), l, 1.0); }\n"
        "vec4 lit(vec4 c) {\n"
        "    float p = clamp(c.w, -127.9961, 127.9961), h = max(c.y, 0.0);\n"
        "    float s = h > 0.0 ? pow(h, p) : (p == 0.0 ? 1.0 : 0.0);\n"
        "    return vec4(1.0, max(c.x, 0.0), c.x > 0.0 ? s : 0.0, 1.0); }\n"
        "void main() {\n");
    for (i = 0; i < 12; i++) gl_em(t, "vec4 r%u = vec4(0.0);\n", i);
    gl_em(t, "vec4 r12 = vec4(0.0, 0.0, 0.0, 1.0);\n");
    for (i = 1; i < 13; i++)
        gl_em(t, "vec4 o%u = vec4(0.0, 0.0, 0.0, %s);\n", i,
              (i == 3 || i == 4 || i >= 9) ? "1.0" : "0.0");
    gl_em(t, "int ar = 0;\n");
    vp_input_values(t, lk, used);
    gl_em(t, "%s", body.s);
    gl_em(t, "v_d0 = min(max(o3, 0.0), 1.0);\n");
    if (lk->use_d1) gl_em(t, "v_d1 = min(max(o4, 0.0), 1.0);\n");
    for (i = 0; i < 4; i++)
        if ((lk->tc_mask >> i) & 1) gl_em(t, "v_tc%u = o%u;\n", i, 9 + i);
    if (lk->use_fog) gl_em(t, "float fd = o5.x;\n");
    vp_fog(t, lk);
    /* The program's viewport is in logical pixels, the surface may be anti-aliased. */
    gl_em(t, "vec4 p = r12; p.xy *= u_aa;\n");
    vp_position(t, 1);
    gl_em(t, "}\n");
    return body.n < sizeof body.s - 1 && t->n < sizeof t->s - 1;
}

/* Vertices the executor transformed (Nv2aVertex): fixed-function batches and
 * the ones it draws itself. a0 = x, y, z, 1/w; a1, a2 the colours (B,G,R,A). */
static void glsl_vertex_plain(GlslText *t, const GlslLink *lk)
{
    int i;
    t->n = 0;
    gl_em(t, "#version 300 es\nprecision highp float;\n"
             "invariant gl_Position;\nuniform vec4 u_vp;\n"
             "layout(location=0) in vec4 a0;\nlayout(location=1) in vec4 a1;\n"
             "layout(location=2) in vec4 a2;\nlayout(location=3) in float a3;\n");
    for (i = 0; i < 4; i++) gl_em(t, "layout(location=%d) in vec4 a%d;\n", 4 + i, 4 + i);
    vp_varyings(t, lk, "out");
    gl_em(t, "void main() {\nv_d0 = a1.bgra;\n");
    if (lk->use_d1)  gl_em(t, "v_d1 = a2.bgra;\n");
    if (lk->use_fog) gl_em(t, "v_fog = a3;\n");
    for (i = 0; i < 4; i++)
        if ((lk->tc_mask >> i) & 1) gl_em(t, "v_tc%d = a%d;\n", i, 4 + i);
    gl_em(t, "vec4 p = vec4(a0.xyz, a0.w > 1.0e-20 ? 1.0 / a0.w : 1.0);\n"
             "p.z = max(p.z, 0.0);\n");      /* clipped by the executor already */
    vp_position(t, 0);
    gl_em(t, "}\n");
}

/* ---- register combiners ------------------------------------------------- */

/* `bound`: per stage st, bit st = it has a texture, 4+st = a depth buffer
 * (shadow map), 8+st = its blue and green are a bump map's signed du, dv,
 * stored with the sign bit flipped, 12+st and 16+st = border addressing across
 * and down (OpenGL ES has none: the shader does it). Bits 20-22: the shadow
 * maps' compare function. */
#define FS_SHADOW(st)   (0x10u << (st))
#define FS_BUMP(st)     (0x100u << (st))
#define FS_BORDER_U(st) (0x1000u << (st))
#define FS_BORDER_V(st) (0x10000u << (st))
#define FS_SHADOW_FUNC(bound) (((bound) >> 20) & 7)     /* Nv2aBatch.shadow_func */

static const char *fs_map(uint32_t m)                 /* map_in() */
{
    static const char *const k3[8] = { "max(%s, 0.0)", "(1.0 - clamp(%s, 0.0, 1.0))",
        "(2.0 * max(%s, 0.0) - 1.0)", "(1.0 - 2.0 * max(%s, 0.0))", "(max(%s, 0.0) - 0.5)",
        "(0.5 - max(%s, 0.0))", "%s", "(-%s)" };
    return k3[m & 7];
}

static void fs_rgb(GlslText *t, const char *name, uint32_t byte)
{
    char src[24];
    uint32_t r = byte & 0xF, m = (byte >> 5) & 7;
    gl_em(t, "vec3 %s = ", name);
    /* The two inputs nearly every stage has: 0, and 1 (0 inverted). */
    if (r == 0 && m < 2) { gl_em(t, "vec3(%s);\n", m ? "1.0" : "0.0"); return; }
    snprintf(src, sizeof src, "R%u.%s", r, (byte & 0x10) ? "aaa" : "rgb");
    gl_em(t, fs_map(m), src);
    gl_em(t, ";\n");
}

static void fs_alpha(GlslText *t, const char *name, uint32_t byte)
{
    char src[24];
    uint32_t r = byte & 0xF, m = (byte >> 5) & 7;
    gl_em(t, "float %s = ", name);
    if (r == 0 && m < 2) { gl_em(t, "%s;\n", m ? "1.0" : "0.0"); return; }
    snprintf(src, sizeof src, "R%u.%s", r, (byte & 0x10) ? "a" : "b");
    gl_em(t, fs_map(m), src);
    gl_em(t, ";\n");
}

static const char *fs_scale(uint32_t m)               /* map_out() */
{
    switch (m & 0x38) {
    case 0x08: return "(%s - 0.5)";
    case 0x10: return "(%s * 2.0)";
    case 0x18: return "((%s - 0.5) * 2.0)";
    case 0x20: return "(%s * 4.0)";
    case 0x30: return "(%s * 0.5)";
    default:   return "%s";
    }
}


/* Outside a shadow map: r / q against the border's depth. */
static const char *fs_shadow_test(uint32_t bound, int st)
{
    static const char *const op[8] = { NULL, ">", "==", ">=", "<", "!=", "<=", NULL };
    static char b[40];
    uint32_t f = FS_SHADOW_FUNC(bound);
    if (!op[f]) return f ? "true" : "false";
    snprintf(b, sizeof b, "uv.z %s u_bord[%d]", op[f], st);
    return b;
}

/* The texture a stage samples, at `uv` (normalised already). */
static void fs_sample(GlslText *t, uint32_t bound, int st)
{
    if (bound & (FS_BORDER_U(st) | FS_BORDER_V(st))) {
        gl_em(t, "bool out_ = false;\n");
        if (bound & FS_BORDER_U(st)) gl_em(t, "out_ = out_ || uv.x < 0.0 || uv.x > 1.0;\n");
        if (bound & FS_BORDER_V(st)) gl_em(t, "out_ = out_ || uv.y < 0.0 || uv.y > 1.0;\n");
        gl_em(t, "R%d = texture(u_t%d, uv);\nif (out_) R%d = vec4(1.0);\n", 8 + st, st, 8 + st);
    } else {
        gl_em(t, "R%d = texture(u_t%d, uv);\n", 8 + st, st);
    }
}

/* Which coordinates and colours the combiners read, for the vertex shader. */
static void glsl_link_from_rc(const Nv2aCombiner *rc, uint32_t bound, GlslLink *lk)
{
    uint32_t n = rc->control & 0xFF, s, regs = 0;
    int st, i;
    if (n > 8) n = 8;
    lk->tc_mask = 0;
    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        if (mode == 4 || mode == 5 || (mode && mode <= 7 && (bound & (1u << st)))) lk->tc_mask |= 1u << st;
    }
#define FS_NOTE(w) for (i = 0; i < 4; i++) regs |= 1u << (((w) >> (i * 8)) & 0xF)
    for (s = 0; s < n; s++) { FS_NOTE(rc->color_icw[s]); FS_NOTE(rc->alpha_icw[s]); }
    if (rc->final0 || rc->final1) {
        FS_NOTE(rc->final0);
        for (i = 1; i < 4; i++) regs |= 1u << ((rc->final1 >> (i * 8)) & 0xF);
        if (regs & (1u << 14)) regs |= 1u << 5;           /* v1 + r0 */
    }
#undef FS_NOTE
    lk->use_d1 = (regs >> 5) & 1;
    lk->use_fog = (regs >> 3) & 1;
}

static void fs_alpha_test(GlslText *t, uint32_t alpha_func)
{
    switch (alpha_func) {                     /* 0: off */
    case 0x200: gl_em(t, "discard;\n"); break;
    case 0x201: gl_em(t, "if (o_col.a >= u_aref - 0.00196) discard;\n"); break;
    case 0x202: gl_em(t, "if (abs(o_col.a - u_aref) >= 0.00196) discard;\n"); break;
    case 0x203: gl_em(t, "if (o_col.a > u_aref + 0.00196) discard;\n"); break;
    case 0x204: gl_em(t, "if (o_col.a <= u_aref + 0.00196) discard;\n"); break;
    case 0x205: gl_em(t, "if (abs(o_col.a - u_aref) < 0.00196) discard;\n"); break;
    case 0x206: gl_em(t, "if (o_col.a < u_aref - 0.00196) discard;\n"); break;
    default: break;
    }
}

static int glsl_fragment(GlslText *t, const Nv2aCombiner *rc, uint32_t bound, uint32_t clip_mode,
                         const uint32_t *bump_input, uint32_t alpha_func, const GlslLink *lk)
{
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
    int st, j;

    if (n > 8) n = 8;
    t->n = 0;
    gl_em(t, "#version 300 es\nprecision mediump float;\nprecision mediump int;\n"
             "uniform vec4 u_c0[8], u_c1[8], u_fc0, u_fc1, u_fogc;\nuniform float u_aref;\n"
             "uniform highp vec4 u_uvs[4], u_bmat[4];\nuniform highp vec4 u_bord;\n");
    for (st = 0; st < 4; st++)
        if (bound & (1u << st))
            gl_em(t, "uniform %s u_t%d;\n",
                  (bound & FS_SHADOW(st)) ? "highp sampler2DShadow" : "sampler2D", st);
    vp_varyings(t, lk, "in");
    gl_em(t, "out vec4 o_col;\nvoid main() {\nvec4 R0 = vec4(0.0), R1 = R0, R2 = R0, R3, R4 = v_d0, "
             "R5 = %s, R6 = R0, R7 = R0, R8, R9, R10, R11, R12 = R0, R13 = R0, R14 = R0, R15 = R0;\n",
          lk->use_d1 ? "v_d1" : "R0");
    gl_em(t, "R3 = vec4(u_fogc.rgb, %s);\n", lk->use_fog ? "v_fog" : "1.0");

    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        int has = (bound >> st) & 1;
        if (mode == 0) {
            gl_em(t, "R%d = vec4(0.0, 0.0, 0.0, 1.0);\n", 8 + st);
        } else if (mode <= 3) {
            if (!has) {
                gl_em(t, "R%d = vec4(1.0);\n", 8 + st);
            } else if (bound & FS_SHADOW(st)) {
                gl_em(t, "{ highp float q = v_tc%d.w != 0.0 ? v_tc%d.w : 1.0;\n"
                         "highp vec3 uv = vec3(v_tc%d.xy / q * u_uvs[%d].xy, "
                         "clamp(v_tc%d.z / q / 16777215.0, 0.0, 1.0));\n"
                         "float l = texture(u_t%d, uv);\n", st, st, st, st, st, st);
                if (bound & (FS_BORDER_U(st) | FS_BORDER_V(st)))
                    gl_em(t, "if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) "
                             "l = %s ? 1.0 : 0.0;\n", fs_shadow_test(bound, st));
                gl_em(t, "R%d = vec4(l);\n}\n", 8 + st);
            } else {
                if (mode == 3)
                    gl_em(t, "{ highp vec2 uv = v_tc%d.xy * u_uvs[%d].xy;\n", st, st);
                else
                    gl_em(t, "{ highp float q = v_tc%d.w != 0.0 ? v_tc%d.w : 1.0;\n"
                             "highp vec2 uv = v_tc%d.xy / q * u_uvs[%d].xy;\n", st, st, st, st);
                fs_sample(t, bound, st);
                gl_em(t, "}\n");
            }
        } else if (mode == 4) {
            gl_em(t, "R%d = clamp(v_tc%d, 0.0, 1.0);\n", 8 + st, st);
        } else if (mode == 5) {
            for (j = 0; j < 4; j++)
                gl_em(t, "if (v_tc%d[%d] %s 0.0) discard;\n", st, j,
                      ((clip_mode >> (st * 4 + j)) & 1) ? ">=" : "<");
            gl_em(t, "R%d = vec4(0.0);\n", 8 + st);
        } else if ((mode == 6 || mode == 7) && st > 0 && bump_input[st] < (uint32_t)st) {
            uint32_t in = bump_input[st];
            if (has) {
                if (bound & FS_BUMP(in))
                    gl_em(t, "{ highp vec2 uv = (v_tc%d.xy + vec2(u_bmat[%d].x * du%u.x + u_bmat[%d].w * du%u.y, "
                             "u_bmat[%d].y * du%u.x + u_bmat[%d].z * du%u.y)) * u_uvs[%d].xy;\n",
                          st, st, in, st, in, st, in, st, in, st);
                else
                    gl_em(t, "{ highp vec2 uv = v_tc%d.xy * u_uvs[%d].xy;\n", st, st);
                fs_sample(t, bound, st);
                gl_em(t, "}\n");
            } else {
                gl_em(t, "R%d = vec4(1.0);\n", 8 + st);
            }
            if (mode == 7)
                gl_em(t, "R%d.rgb *= clamp(R%u.r * u_uvs[%d].z + u_uvs[%d].w, 0.0, 1.0);\n",
                      8 + st, 8 + in, st, st);
        } else {
            gl_em(t, "R%d = vec4(0.0);\n", 8 + st);
        }
        if (bound & FS_BUMP(st))
            gl_em(t, "highp vec2 du%d = (R%d.bg * 255.0 - 128.0) / 127.0;\n"
                     "R%d.gb = fract(R%d.gb * (255.0 / 256.0) + 0.5) * (256.0 / 255.0);\n",
                  st, 8 + st, 8 + st, 8 + st);
    }
    gl_em(t, "R12.a = %s;\n", (rc->stage_program & 0x1F) ? "R8.a" : "1.0");

    for (s = 0; s < n; s++) {
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12;
        uint32_t dab = (ocw >> 4) & 0xF, dcd = ocw & 0xF, dms = (ocw >> 8) & 0xF;
        uint32_t aab = (aocw >> 4) & 0xF, acd = aocw & 0xF, ams = (aocw >> 8) & 0xF;

        gl_em(t, "{\nR1 = u_c0[%u]; R2 = u_c1[%u];\n", (flags & 0x010) ? s : 0, (flags & 0x100) ? s : 0);
        if ((fl & 4) || (afl & 4))
            gl_em(t, (flags & 1) ? "bool mux = R12.a >= 0.5;\n"
                                 : "bool mux = (int(R12.a * 255.0) & 1) != 0;\n");
        if (dab | dcd | dms) {
            fs_rgb(t, "A", icw >> 24); fs_rgb(t, "B", icw >> 16);
            fs_rgb(t, "C", icw >> 8);  fs_rgb(t, "D", icw);
            gl_em(t, "vec3 pab = %s;\n", (fl & 2) ? "vec3(dot(A, B))" : "A * B");
            gl_em(t, "vec3 pcd = %s;\n", (fl & 1) ? "vec3(dot(C, D))" : "C * D");
        }
        if (aab | acd | ams) {
            fs_alpha(t, "aA", aicw >> 24); fs_alpha(t, "aB", aicw >> 16);
            fs_alpha(t, "aC", aicw >> 8);  fs_alpha(t, "aD", aicw);
            gl_em(t, "float sab = aA * aB, scd = aC * aD;\n");
        }
        /* All read before any is written. */
#define FS_CLAMPED(type, name, sc, expr) \
        do { gl_em(t, type " " name " = clamp("); gl_em(t, fs_scale(sc), expr); gl_em(t, ", -1.0, 1.0);\n"); } while (0)
        if (dab) FS_CLAMPED("vec3", "vab", fl, "pab");
        if (dcd) FS_CLAMPED("vec3", "vcd", fl, "pcd");
        if (dms) FS_CLAMPED("vec3", "vms", fl, (fl & 4) ? "(mux ? pcd : pab)" : "(pab + pcd)");
        if (aab) FS_CLAMPED("float", "wab", afl, "sab");
        if (acd) FS_CLAMPED("float", "wcd", afl, "scd");
        if (ams) FS_CLAMPED("float", "wms", afl, (afl & 4) ? "(mux ? scd : sab)" : "(sab + scd)");
#undef FS_CLAMPED
        if (dab) { gl_em(t, "R%u.rgb = vab;\n", dab); if (fl & 0x80) gl_em(t, "R%u.a = vab.b;\n", dab); }
        if (dcd) { gl_em(t, "R%u.rgb = vcd;\n", dcd); if (fl & 0x40) gl_em(t, "R%u.a = vcd.b;\n", dcd); }
        if (dms) gl_em(t, "R%u.rgb = vms;\n", dms);
        if (aab) gl_em(t, "R%u.a = wab;\n", aab);
        if (acd) gl_em(t, "R%u.a = wcd;\n", acd);
        if (ams) gl_em(t, "R%u.a = wms;\n", ams);
        gl_em(t, "}\n");
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF;
        gl_em(t, "R1 = u_fc0; R2 = u_fc1;\n{ vec3 a = %s, b = %s;\nR14 = vec4(%s, 0.0); }\n",
              (ff & 0x40) ? "1.0 - R5.rgb" : "R5.rgb", (ff & 0x20) ? "1.0 - R12.rgb" : "R12.rgb",
              (ff & 0x80) ? "clamp(a + b, 0.0, 1.0)" : "a + b");
        fs_rgb(t, "E", f1 >> 24); fs_rgb(t, "F", f1 >> 16);
        gl_em(t, "R15 = vec4(E * F, 0.0);\n");
        fs_rgb(t, "A", f0 >> 24); fs_rgb(t, "B", f0 >> 16); fs_rgb(t, "C", f0 >> 8); fs_rgb(t, "D", f0);
        fs_alpha(t, "G", f1 >> 8);
        gl_em(t, "o_col = vec4(D + mix(C, B, A), G);\n");
    } else {
        gl_em(t, "o_col = R12;\n");
    }
    gl_em(t, "o_col = clamp(o_col, 0.0, 1.0);\n");
    fs_alpha_test(t, alpha_func);
    gl_em(t, "}\n");
    return t->n < sizeof t->s - 1;
}

#endif /* VEXX_NV2A_GLSL_H */
